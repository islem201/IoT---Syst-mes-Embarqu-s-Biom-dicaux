/*
 * ============================================================================
 *  Carte 2 - Pilulier Connecte : DFRobot_BloodOxygen_S (MAX30102) + Edge Impulse
 *  Carte     : DFRobot FireBeetle ESP32
 *  Cablage   : SDA = D/T (GPIO 21) | SCL = C/R (GPIO 22) | VCC = 3.3V | GND
 *  Broker    : 172.18.32.42:1883 (arborescence esp32/sante/max30102/*)
 *  Modele IA : ei-max30102-arduino-1.0.1-impulse-#1
 *              Entrees : [heart_rate, spo2, sys_bp, dia_bp]
 *              Classes : hypertension | hypoxie | normal | tachycardie
 * ============================================================================
 */

#include <WiFi.h>
#include <PubSubClient.h>
#include <Wire.h>
#include <math.h>
#include <string.h>
#include <strings.h>
#include <stdio.h>

#include "DFRobot_BloodOxygen_S.h"
#include <MAX30102_inferencing.h>

// ---------------------------------------------------------------------------
//  1. Verifications de coherence avec le modele Edge Impulse
// ---------------------------------------------------------------------------
#if EI_CLASSIFIER_OBJECT_DETECTION == 1
#error "Ce sketch attend un modele de classification tabulaire, pas FOMO."
#endif

#if EI_CLASSIFIER_DSP_INPUT_FRAME_SIZE != 4
#error "Le modele doit attendre exactement 4 features: heart_rate, spo2, sys_bp, dia_bp."
#endif

// ---------------------------------------------------------------------------
//  2. Wi-Fi & MQTT (Raspberry Pi)
// ---------------------------------------------------------------------------
const char* WIFI_SSID   = "iot";
const char* WIFI_PASS   = "iotisis;";

const char* MQTT_BROKER = "172.18.32.42";
const int   MQTT_PORT   = 1883;

const char* MQTT_TOPIC_ONLINE    = "esp32/sante/max30102/online";
const char* MQTT_TOPIC_DOIGT     = "esp32/sante/max30102/doigt";
const char* MQTT_TOPIC_ETAT      = "esp32/sante/max30102/etat";
const char* MQTT_TOPIC_BPM       = "esp32/sante/max30102/bpm";
const char* MQTT_TOPIC_SPO2      = "esp32/sante/max30102/spo2";
const char* MQTT_TOPIC_SYS_BP    = "esp32/sante/max30102/sys_bp";
const char* MQTT_TOPIC_DIA_BP    = "esp32/sante/max30102/dia_bp";
const char* MQTT_TOPIC_CONFIANCE = "esp32/sante/max30102/confiance";
const char* MQTT_TOPIC_JSON      = "esp32/sante/max30102/json";
const char* MQTT_TOPIC_BP_CMD    = "esp32/sante/max30102/tension";

#define MQTT_RETRY_MS       5000
#define WIFI_RETRY_MS       10000

static WiFiClient   wifiClient;
static PubSubClient mqttClient(wifiClient);
static char         mqtt_client_id[48];

static uint32_t last_wifi_retry_ms = 0;
static uint32_t last_mqtt_retry_ms = 0;

// ---------------------------------------------------------------------------
//  3. Configuration I2C & DFRobot_BloodOxygen_S
// ---------------------------------------------------------------------------
#define I2C_SDA_PIN           21      // D/T sur FireBeetle
#define I2C_SCL_PIN           22      // C/R sur FireBeetle
#define I2C_CLOCK_HZ          100000
#define MAX30102_ADDR         0x57

#define INTERVALLE_LECTURE    500     // Poll toutes les 500 ms (plus reactif)
#define CYCLES_ABSENCE_MAX    8       // 8 * 500 ms = 4 s sans mesure -> doigt absent
#define CONFIDENCE_THRESHOLD  0.60f

// Plages de vraisemblance pour rejeter les pics dus a la pression/mouvement
#define BPM_MIN_VALIDE        45
#define BPM_MAX_VALIDE        180
#define SPO2_MIN_VALIDE       75
#define SPO2_MAX_VALIDE       100

// Tension par defaut (modifiable via Serie "bp 150 95" ou MQTT)
#define DEFAULT_SYS_BP        120.0f
#define DEFAULT_DIA_BP        80.0f

DFRobot_BloodOxygen_S_I2C MAX30102(&Wire, MAX30102_ADDR);

static bool     max_connected     = false;
static uint32_t last_sensor_cycle = 0;
static uint8_t  diag_count        = 0;

// Lissage (mediane sur 3 valeurs valides pour eviter les faux pics)
#define FILTER_SIZE 3
static int     bpm_hist[FILTER_SIZE]  = {0};
static int     spo2_hist[FILTER_SIZE] = {0};
static uint8_t bpm_count = 0, bpm_idx = 0;
static uint8_t spo2_count = 0, spo2_idx = 0;

static int      dernier_bpm_lisse   = -1;
static int      dernier_spo2_lisse  = -1;
static uint8_t  cycles_sans_mesure  = 0;
static bool     finger_present      = false;

static char     last_pub_finger[16] = "";
static float    ei_features[EI_CLASSIFIER_DSP_INPUT_FRAME_SIZE] = {0};
static float    current_sys_bp = DEFAULT_SYS_BP;
static float    current_dia_bp = DEFAULT_DIA_BP;

// ---------------------------------------------------------------------------
//  Outils de filtrage
// ---------------------------------------------------------------------------
static int median3(int a, int b, int c) {
  if (a > b) { int t = a; a = b; b = t; }
  if (b > c) { int t = b; b = c; c = t; }
  if (a > b) { int t = a; a = b; b = t; }
  return b;
}

static int addAndFilter(int buf[FILTER_SIZE], uint8_t &count, uint8_t &idx, int val) {
  buf[idx] = val;
  idx = (idx + 1) % FILTER_SIZE;
  if (count < FILTER_SIZE) count++;
  if (count == 1) return val;
  if (count == 2) return (buf[0] + buf[1]) / 2;
  return median3(buf[0], buf[1], buf[2]);
}

static void resetMeasurements() {
  bpm_count = 0;  bpm_idx = 0;
  spo2_count = 0; spo2_idx = 0;
  dernier_bpm_lisse  = -1;
  dernier_spo2_lisse = -1;
  cycles_sans_mesure = 0;
}

// ---------------------------------------------------------------------------
//  Outils I2C & Initialisation
// ---------------------------------------------------------------------------
static bool checkI2CDevice(uint8_t address) {
  Wire.beginTransmission(address);
  return (Wire.endTransmission(true) == 0);
}

static void scanI2CBus() {
  int found = 0;
  Serial.print("[I2C SCAN] Adresses detectees : ");
  for (uint8_t addr = 1; addr < 127; addr++) {
    Wire.beginTransmission(addr);
    if (Wire.endTransmission(true) == 0) {
      Serial.printf("0x%02X ", addr);
      found++;
    }
  }
  if (found == 0) Serial.print("AUCUNE (verifiez 3V3, GND, SDA=D/T(21), SCL=C/R(22))");
  Serial.println();
}

static bool initMAX30102() {
  Wire.begin(I2C_SDA_PIN, I2C_SCL_PIN, I2C_CLOCK_HZ);
  Wire.setTimeOut(50);
  delay(300);

  if (!checkI2CDevice(MAX30102_ADDR)) {
    Serial.println("[ERREUR] MAX30102 introuvable sur 0x57.");
    scanI2CBus();
    return false;
  }

  if (MAX30102.begin()) {
    MAX30102.sensorStartCollect();
    resetMeasurements();
    Serial.println("[OK] DFRobot MAX30102 pret. Posez le doigt doucement (sans appuyer fort) et restez immobile ~4 s.");
    return true;
  }

  Serial.println("[ERREUR] Echec MAX30102.begin().");
  return false;
}

// ---------------------------------------------------------------------------
//  Callback Edge Impulse
// ---------------------------------------------------------------------------
static int ei_get_data(size_t offset, size_t length, float *out_ptr) {
  if (offset + length > EI_CLASSIFIER_DSP_INPUT_FRAME_SIZE) return -1;
  memcpy(out_ptr, ei_features + offset, length * sizeof(float));
  return 0;
}

// ---------------------------------------------------------------------------
//  Publications MQTT
// ---------------------------------------------------------------------------
static void publishFingerState(const char* state) {
  if (!mqttClient.connected()) return;
  if (strcmp(state, last_pub_finger) == 0) return;

  if (mqttClient.publish(MQTT_TOPIC_DOIGT, state, true)) {
    strlcpy(last_pub_finger, state, sizeof(last_pub_finger));
    Serial.printf("[MQTT] -> %s : '%s'\n", MQTT_TOPIC_DOIGT, state);
  }
}

static void publishIdleState() {
  if (!mqttClient.connected()) return;
  mqttClient.publish(MQTT_TOPIC_ETAT, "en_attente", true);
  mqttClient.publish(MQTT_TOPIC_BPM, "0", true);
  mqttClient.publish(MQTT_TOPIC_SPO2, "0", true);
  mqttClient.publish(MQTT_TOPIC_CONFIANCE, "0.0", true);
  mqttClient.publish(MQTT_TOPIC_JSON, "{\"classe\":\"en_attente\",\"bpm\":0,\"spo2\":0,\"sys_bp\":120,\"dia_bp\":80,\"confiance\":0.0}", true);
}

static void publishMax30102Data(const char* label, int bpm, int spo2, float sys_bp, float dia_bp, float confidence) {
  if (!mqttClient.connected()) return;

  char num_buf[16];
  char json[256];
  int  sys_i    = (int)lroundf(sys_bp);
  int  dia_i    = (int)lroundf(dia_bp);
  float conf_pct = confidence * 100.0f;

  mqttClient.publish(MQTT_TOPIC_ETAT, label, true);

  snprintf(num_buf, sizeof(num_buf), "%d", bpm);
  mqttClient.publish(MQTT_TOPIC_BPM, num_buf, true);

  snprintf(num_buf, sizeof(num_buf), "%d", spo2);
  mqttClient.publish(MQTT_TOPIC_SPO2, num_buf, true);

  snprintf(num_buf, sizeof(num_buf), "%d", sys_i);
  mqttClient.publish(MQTT_TOPIC_SYS_BP, num_buf, true);

  snprintf(num_buf, sizeof(num_buf), "%d", dia_i);
  mqttClient.publish(MQTT_TOPIC_DIA_BP, num_buf, true);

  snprintf(num_buf, sizeof(num_buf), "%.1f", conf_pct);
  mqttClient.publish(MQTT_TOPIC_CONFIANCE, num_buf, true);

  snprintf(json, sizeof(json),
           "{\"classe\":\"%s\",\"bpm\":%d,\"spo2\":%d,\"sys_bp\":%d,\"dia_bp\":%d,\"confiance\":%.1f}",
           label, bpm, spo2, sys_i, dia_i, conf_pct);
  mqttClient.publish(MQTT_TOPIC_JSON, json, true);

  Serial.printf("[MQTT] -> %s : '%s' | %s\n", MQTT_TOPIC_ETAT, label, json);
}

// ---------------------------------------------------------------------------
//  Inference Edge Impulse
// ---------------------------------------------------------------------------
static void runInferenceAndPublish(float bpm, float spo2, float sys_bp, float dia_bp, bool is_test) {
  ei_features[0] = bpm;
  ei_features[1] = spo2;
  ei_features[2] = sys_bp;
  ei_features[3] = dia_bp;

  signal_t signal;
  signal.total_length = EI_CLASSIFIER_DSP_INPUT_FRAME_SIZE;
  signal.get_data     = &ei_get_data;

  ei_impulse_result_t result = {0};
  if (run_classifier(&signal, &result, false) != EI_IMPULSE_OK) {
    Serial.println("[ERREUR] Echec run_classifier.");
    return;
  }

  size_t best_idx = 0;
  float  best_val = 0.0f;
  Serial.print(is_test ? "[TEST IA] " : "[IA] ");
  for (size_t ix = 0; ix < EI_CLASSIFIER_LABEL_COUNT; ix++) {
    float v = result.classification[ix].value;
    Serial.printf("%s=%.1f%% ", result.classification[ix].label, v * 100.0f);
    if (v > best_val) { best_val = v; best_idx = ix; }
  }
  Serial.printf("| BPM=%.0f SpO2=%.0f%% BP=%.0f/%.0f\n", bpm, spo2, sys_bp, dia_bp);

  const char* best_label = result.classification[best_idx].label;
  if (best_val >= CONFIDENCE_THRESHOLD) {
    publishMax30102Data(best_label, (int)lroundf(bpm), (int)lroundf(spo2), sys_bp, dia_bp, best_val);
  } else {
    Serial.printf(">> CLASSE incertaine (%s %.1f %%)\n", best_label, best_val * 100.0f);
  }
}

// ---------------------------------------------------------------------------
//  Commandes Tension (MQTT / Serie) & Test
// ---------------------------------------------------------------------------
static void parseAndApplyBP(const char* raw) {
  char buf[48];
  strlcpy(buf, raw, sizeof(buf));
  char* p = buf;
  while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;

  bool updated = false;
  if (strncasecmp(p, "reset", 5) == 0) {
    current_sys_bp = DEFAULT_SYS_BP;
    current_dia_bp = DEFAULT_DIA_BP;
    updated = true;
    Serial.printf("[BP] Reinitialisee -> %.0f / %.0f mmHg\n", current_sys_bp, current_dia_bp);
  } else {
    float s = 0, d = 0;
    if ((sscanf(p, "%f , %f", &s, &d) == 2 || sscanf(p, "%f %f", &s, &d) == 2) &&
        s >= 70 && s <= 250 && d >= 40 && d <= 150 && s > d) {
      current_sys_bp = s;
      current_dia_bp = d;
      updated = true;
      Serial.printf("[BP] Tension mise a jour -> %.0f / %.0f mmHg\n", current_sys_bp, current_dia_bp);
    }
  }

  if (updated && dernier_bpm_lisse > 0 && dernier_spo2_lisse > 0) {
    runInferenceAndPublish((float)dernier_bpm_lisse, (float)dernier_spo2_lisse, current_sys_bp, current_dia_bp, false);
  }
}

static void mqttCallback(char* topic, byte* payload, unsigned int length) {
  if (strcmp(topic, MQTT_TOPIC_BP_CMD) != 0) return;
  char msg[48];
  size_t len = (length < sizeof(msg) - 1) ? length : (sizeof(msg) - 1);
  memcpy(msg, payload, len);
  msg[len] = '\0';
  parseAndApplyBP(msg);
}

static void handleSerialCommands() {
  if (!Serial.available()) return;
  String cmd = Serial.readStringUntil('\n');
  cmd.trim();
  if (cmd.equalsIgnoreCase("r")) {
    max_connected = initMAX30102();
    finger_present = false;
    publishFingerState("absent");
    publishIdleState();
  } else if (strncasecmp(cmd.c_str(), "bp ", 3) == 0) {
    parseAndApplyBP(cmd.c_str() + 3);
  } else if (strncasecmp(cmd.c_str(), "test ", 5) == 0) {
    float tb, ts, tsy, td;
    if (sscanf(cmd.c_str() + 5, "%f %f %f %f", &tb, &ts, &tsy, &td) == 4 ||
        sscanf(cmd.c_str() + 5, "%f,%f,%f,%f", &tb, &ts, &tsy, &td) == 4) {
      runInferenceAndPublish(tb, ts, tsy, td, true);
    }
  }
}

// ---------------------------------------------------------------------------
//  Wi-Fi & MQTT non bloquants
// ---------------------------------------------------------------------------
static void connectWiFi(uint32_t timeout_ms) {
  if (WiFi.status() == WL_CONNECTED) return;
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  Serial.printf("[WiFi] Connexion a '%s'", WIFI_SSID);
  uint32_t start = millis();
  while (WiFi.status() != WL_CONNECTED && (millis() - start) < timeout_ms) {
    delay(250);
    Serial.print(".");
  }
  Serial.println(WiFi.status() == WL_CONNECTED ? "\n[WiFi] Connecte !" : "\n[WiFi] En attente...");
}

static void maintainNetwork() {
  uint32_t now_ms = millis();
  if (WiFi.status() != WL_CONNECTED) {
    if (now_ms - last_wifi_retry_ms >= WIFI_RETRY_MS) {
      last_wifi_retry_ms = now_ms;
      WiFi.begin(WIFI_SSID, WIFI_PASS);
    }
    return;
  }
  if (!mqttClient.connected()) {
    if (now_ms - last_mqtt_retry_ms >= MQTT_RETRY_MS) {
      last_mqtt_retry_ms = now_ms;
      if (mqttClient.connect(mqtt_client_id, MQTT_TOPIC_ONLINE, 0, true, "0")) {
        Serial.println("[MQTT] Connecte !");
        mqttClient.publish(MQTT_TOPIC_ONLINE, "1", true);
        mqttClient.subscribe(MQTT_TOPIC_BP_CMD);
        last_pub_finger[0] = '\0';
        publishFingerState(finger_present ? "present" : "absent");
        if (!finger_present) publishIdleState();
      }
    }
    return;
  }
  mqttClient.loop();
}

// ---------------------------------------------------------------------------
void setup() {
  Serial.begin(115200);
  Serial.setTimeout(50);
  delay(500);

  Serial.println("\n=== Carte 2 : DFRobot_BloodOxygen_S (Edge Impulse) -> MQTT ===");
  max_connected = initMAX30102();

  uint64_t chipid = ESP.getEfuseMac();
  snprintf(mqtt_client_id, sizeof(mqtt_client_id), "FireBeetle_MAX30102_%04X", (uint16_t)(chipid & 0xFFFF));

  connectWiFi(15000);
  mqttClient.setServer(MQTT_BROKER, MQTT_PORT);
  mqttClient.setBufferSize(512);
  mqttClient.setCallback(mqttCallback);
  maintainNetwork();

  last_sensor_cycle = millis();
}

// ---------------------------------------------------------------------------
void loop() {
  maintainNetwork();
  handleSerialCommands();

  if (millis() - last_sensor_cycle < INTERVALLE_LECTURE) return;
  last_sensor_cycle = millis();

  // 1. Controle I2C
  if (!checkI2CDevice(MAX30102_ADDR)) {
    max_connected = false;
    resetMeasurements();
    if (finger_present) {
      finger_present = false;
      publishFingerState("absent");
      publishIdleState();
    }
    if (++diag_count >= 6) {
      diag_count = 0;
      Serial.println("[ATTENTE] MAX30102 introuvable sur 0x57...");
      scanI2CBus();
    }
    return;
  }
  diag_count = 0;
  if (!max_connected) {
    max_connected = initMAX30102();
    if (!max_connected) return;
  }

  // 2. Lecture DFRobot_BloodOxygen_S
  MAX30102.getHeartbeatSPO2();
  int rawSpo2 = MAX30102._sHeartbeatSPO2.SPO2;
  int rawBpm  = MAX30102._sHeartbeatSPO2.Heartbeat;

  bool bpmOk  = (rawBpm  >= BPM_MIN_VALIDE  && rawBpm  <= BPM_MAX_VALIDE);
  bool spo2Ok = (rawSpo2 >= SPO2_MIN_VALIDE && rawSpo2 <= SPO2_MAX_VALIDE);

  // Aucune nouvelle valeur valide sur ce cycle
  if (!bpmOk && !spo2Ok) {
    cycles_sans_mesure++;
    if (finger_present && cycles_sans_mesure >= CYCLES_ABSENCE_MAX) {
      finger_present = false;
      resetMeasurements();
      publishFingerState("absent");
      publishIdleState();
      Serial.println("[MAX30102] Doigt retire -> etat remis en 'en_attente'.");
    }
    return; // On ne republie PAS d'anciennes valeurs perimees !
  }

  // Nouvelle mesure valide detectee
  cycles_sans_mesure = 0;
  if (!finger_present) {
    finger_present = true;
    publishFingerState("present");
  }

  if (bpmOk) {
    dernier_bpm_lisse = addAndFilter(bpm_hist, bpm_count, bpm_idx, rawBpm);
  }
  if (spo2Ok) {
    dernier_spo2_lisse = addAndFilter(spo2_hist, spo2_count, spo2_idx, rawSpo2);
  }

  Serial.printf("[MESURE] Brut BPM=%d SpO2=%d%% | Lisse BPM=%d SpO2=%d%%\n",
                rawBpm, rawSpo2, dernier_bpm_lisse, dernier_spo2_lisse);

  // Si on a les deux valeurs lissees -> inference IA + publication complete
  if (dernier_bpm_lisse > 0 && dernier_spo2_lisse > 0) {
    runInferenceAndPublish((float)dernier_bpm_lisse,
                           (float)dernier_spo2_lisse,
                           current_sys_bp,
                           current_dia_bp,
                           false);
  } else if (mqttClient.connected() && bpmOk) {
    // Envoie le BPM des qu'il arrive en attendant le verrouillage SpO2
    char num_buf[16];
    snprintf(num_buf, sizeof(num_buf), "%d", dernier_bpm_lisse);
    mqttClient.publish(MQTT_TOPIC_BPM, num_buf, true);
  }
}