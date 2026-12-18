/*
 * ============================================================================
 *  Carte 2 - Pilulier Connecte : DFRobot_BloodOxygen_S (MAX30102) + Edge Impulse
 *  Carte     : DFRobot FireBeetle ESP32
 *  Cablage   : SDA = D/T (GPIO 21) | SCL = C/R (GPIO 22) | VCC = 3.3V | GND
 *  Broker    : 172.18.32.42:1883 (arborescence esp32/sante/max30102/*)
 *  Modele IA : ei-max30102-arduino-1.0.1-impulse-#1
 *              Entrees : [heart_rate, spo2, sys_bp, dia_bp]
 *              Classes : hypertension | hypoxie | normal | tachycardie
 *
 *  Bibliotheques requises :
 *    1) PubSubClient (Nick O'Leary)
 *    2) DFRobot_BloodOxygen_S
 *    3) ei-max30102-arduino-1.0.1-impulse-#1.zip (Edge Impulse)
 * ============================================================================
 */

#include <WiFi.h>
#include <PubSubClient.h>
#include <Wire.h>
#include <math.h>
#include <string.h>
#include <strings.h>
#include <stdio.h>

// Bonne librairie extraite de ton ancien code fonctionnel
#include "DFRobot_BloodOxygen_S.h"

// Modele Edge Impulse MAX30102 (adapter la casse exacte si besoin)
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
const char* WIFI_PASS   = "iotisis;"; // Avec le point-virgule final

const char* MQTT_BROKER = "172.18.32.42";
const int   MQTT_PORT   = 1883;

const char* MQTT_TOPIC_ONLINE    = "esp32/sante/max30102/online";
const char* MQTT_TOPIC_DOIGT     = "esp32/sante/max30102/doigt";
const char* MQTT_TOPIC_ETAT      = "esp32/sante/max30102/etat";      // Classe seule
const char* MQTT_TOPIC_BPM       = "esp32/sante/max30102/bpm";
const char* MQTT_TOPIC_SPO2      = "esp32/sante/max30102/spo2";
const char* MQTT_TOPIC_SYS_BP    = "esp32/sante/max30102/sys_bp";
const char* MQTT_TOPIC_DIA_BP    = "esp32/sante/max30102/dia_bp";
const char* MQTT_TOPIC_CONFIANCE = "esp32/sante/max30102/confiance";
const char* MQTT_TOPIC_JSON      = "esp32/sante/max30102/json";
const char* MQTT_TOPIC_BP_CMD    = "esp32/sante/max30102/tension";   // Commande entrante

#define MQTT_HEARTBEAT_MS   2000
#define MQTT_RETRY_MS       5000
#define WIFI_RETRY_MS       10000

static WiFiClient   wifiClient;
static PubSubClient mqttClient(wifiClient);
static char         mqtt_client_id[48];

static uint32_t last_wifi_retry_ms = 0;
static uint32_t last_mqtt_retry_ms = 0;

// Anti-spam des publications MQTT
static char     last_pub_finger[16] = "";
static char     last_pub_label[32]  = "";
static int32_t  last_pub_bpm        = -1;
static int32_t  last_pub_spo2       = -1;
static int32_t  last_pub_sys_bp     = -1;
static int32_t  last_pub_dia_bp     = -1;
static uint32_t last_pub_ms         = 0;

// ---------------------------------------------------------------------------
//  3. Configuration I2C & DFRobot_BloodOxygen_S
// ---------------------------------------------------------------------------
#define I2C_SDA_PIN          21       // D/T sur FireBeetle
#define I2C_SCL_PIN          22       // C/R sur FireBeetle
#define I2C_CLOCK_HZ         100000
#define MAX30102_ADDR        0x57

#define INTERVALLE_LECTURE   1000     // 1 cycle par seconde (comme ton ancien code)
#define MAX_CYCLES_SANS_DOIGT 5       // 5 s avant de declarer le doigt retire
#define CONFIDENCE_THRESHOLD 0.60f

// Tension par defaut (modifiable via Serie "bp 150 95" ou MQTT)
#define DEFAULT_SYS_BP       120.0f
#define DEFAULT_DIA_BP       80.0f

DFRobot_BloodOxygen_S_I2C MAX30102(&Wire, MAX30102_ADDR);

static bool     max_connected     = false;
static uint32_t last_sensor_cycle = 0;

// Memoire tampon anti -1 transitoires (issue de ton ancien code)
static int      dernier_bpm_valide  = -1;
static int      dernier_spo2_valide = -1;
static uint8_t  compteur_sans_doigt = 0;
static bool     finger_present      = false;

// Entrees Edge Impulse : ordre EXACT [heart_rate, spo2, sys_bp, dia_bp]
static float ei_features[EI_CLASSIFIER_DSP_INPUT_FRAME_SIZE] = {0};
static float current_sys_bp = DEFAULT_SYS_BP;
static float current_dia_bp = DEFAULT_DIA_BP;

// ---------------------------------------------------------------------------
//  Outils I2C & Initialisation capteur
// ---------------------------------------------------------------------------
static bool checkI2CDevice(uint8_t address) {
  Wire.beginTransmission(address);
  return (Wire.endTransmission() == 0);
}

static bool initMAX30102() {
  Wire.begin(I2C_SDA_PIN, I2C_SCL_PIN);
  Wire.setClock(I2C_CLOCK_HZ);
  Wire.setTimeOut(50);

  if (!checkI2CDevice(MAX30102_ADDR)) {
    Serial.println("[ERREUR] MAX30102 introuvable sur 0x57. Verifiez SDA=D/T(21), SCL=C/R(22), 3V3, GND.");
    return false;
  }

  if (MAX30102.begin()) {
    MAX30102.sensorStartCollect();
    Serial.println("[OK] DFRobot MAX30102 initialise et collecte demarree ! Posez le doigt.");
    return true;
  }

  Serial.println("[ERREUR] Echec MAX30102.begin() (DFRobot_BloodOxygen_S).");
  return false;
}

static void invalidatePublishedCache() {
  last_pub_finger[0] = '\0';
  last_pub_label[0]  = '\0';
  last_pub_bpm       = -1;
  last_pub_spo2      = -1;
  last_pub_sys_bp    = -1;
  last_pub_dia_bp    = -1;
}

// ---------------------------------------------------------------------------
//  Callback Edge Impulse (StandardScaler integre au modele)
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

static void publishMax30102Data(const char* label,
                                int32_t bpm,
                                int32_t spo2,
                                float sys_bp,
                                float dia_bp,
                                float confidence,
                                bool force_publish) {
  if (!mqttClient.connected()) return;

  uint32_t now_ms = millis();
  int32_t sys_i   = (int32_t)lroundf(sys_bp);
  int32_t dia_i   = (int32_t)lroundf(dia_bp);

  bool changed = (strcmp(label, last_pub_label) != 0) ||
                 (bpm   != last_pub_bpm)              ||
                 (spo2  != last_pub_spo2)             ||
                 (sys_i != last_pub_sys_bp)           ||
                 (dia_i != last_pub_dia_bp);

  if (!force_publish && !changed && (now_ms - last_pub_ms < MQTT_HEARTBEAT_MS)) {
    return;
  }

  char num_buf[16];
  char json[256];
  float conf_pct = confidence * 100.0f;

  bool ok = true;
  ok &= mqttClient.publish(MQTT_TOPIC_ETAT, label, true);

  snprintf(num_buf, sizeof(num_buf), "%ld", (long)bpm);
  ok &= mqttClient.publish(MQTT_TOPIC_BPM, num_buf, true);

  snprintf(num_buf, sizeof(num_buf), "%ld", (long)spo2);
  ok &= mqttClient.publish(MQTT_TOPIC_SPO2, num_buf, true);

  snprintf(num_buf, sizeof(num_buf), "%ld", (long)sys_i);
  ok &= mqttClient.publish(MQTT_TOPIC_SYS_BP, num_buf, true);

  snprintf(num_buf, sizeof(num_buf), "%ld", (long)dia_i);
  ok &= mqttClient.publish(MQTT_TOPIC_DIA_BP, num_buf, true);

  snprintf(num_buf, sizeof(num_buf), "%.1f", conf_pct);
  ok &= mqttClient.publish(MQTT_TOPIC_CONFIANCE, num_buf, true);

  snprintf(json, sizeof(json),
           "{\"classe\":\"%s\",\"bpm\":%ld,\"spo2\":%ld,\"sys_bp\":%ld,\"dia_bp\":%ld,\"confiance\":%.1f}",
           label, (long)bpm, (long)spo2, (long)sys_i, (long)dia_i, conf_pct);
  ok &= mqttClient.publish(MQTT_TOPIC_JSON, json, true);

  if (ok) {
    strlcpy(last_pub_label, label, sizeof(last_pub_label));
    last_pub_bpm    = bpm;
    last_pub_spo2   = spo2;
    last_pub_sys_bp = sys_i;
    last_pub_dia_bp = dia_i;
    last_pub_ms     = now_ms;
    Serial.printf("[MQTT] -> %s : '%s' | %s\n", MQTT_TOPIC_ETAT, label, json);
  } else {
    Serial.printf("[MQTT] Echec publication (rc=%d)\n", mqttClient.state());
  }
}

// ---------------------------------------------------------------------------
//  Inference Edge Impulse
// ---------------------------------------------------------------------------
static void runInferenceAndPublish(float bpm,
                                   float spo2,
                                   float sys_bp,
                                   float dia_bp,
                                   bool is_test,
                                   bool force_publish) {
  // Ordre EXACT : heart_rate, spo2, sys_bp, dia_bp
  ei_features[0] = bpm;
  ei_features[1] = spo2;
  ei_features[2] = sys_bp;
  ei_features[3] = dia_bp;

  signal_t signal;
  signal.total_length = EI_CLASSIFIER_DSP_INPUT_FRAME_SIZE;
  signal.get_data     = &ei_get_data;

  ei_impulse_result_t result = {0};
  EI_IMPULSE_ERROR err = run_classifier(&signal, &result, false);
  if (err != EI_IMPULSE_OK) {
    Serial.printf("[ERREUR] Echec run_classifier (%d)\n", (int)err);
    return;
  }

  size_t best_idx = 0;
  float  best_val = 0.0f;
  Serial.print(is_test ? "[TEST IA] " : "[IA] ");
  for (size_t ix = 0; ix < EI_CLASSIFIER_LABEL_COUNT; ix++) {
    float v = result.classification[ix].value;
    Serial.printf("%s=%.1f%% ", result.classification[ix].label, v * 100.0f);
    if (v > best_val) {
      best_val = v;
      best_idx = ix;
    }
  }
  Serial.printf("| BPM=%.0f SpO2=%.0f%% BP=%.0f/%.0f\n", bpm, spo2, sys_bp, dia_bp);

  const char* best_label = result.classification[best_idx].label;
  if (best_val >= CONFIDENCE_THRESHOLD) {
    Serial.printf(">> CLASSE : %s (%.1f %%)\n", best_label, best_val * 100.0f);
    publishMax30102Data(best_label,
                        (int32_t)lroundf(bpm),
                        (int32_t)lroundf(spo2),
                        sys_bp,
                        dia_bp,
                        best_val,
                        force_publish);
  } else {
    Serial.printf(">> CLASSE : incertain (meilleur: %s %.1f %%)\n",
                  best_label, best_val * 100.0f);
  }
}

// ---------------------------------------------------------------------------
//  Commandes Tension (MQTT ou Serie) & Test rapide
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
    float s = 0.0f, d = 0.0f;
    if ((sscanf(p, "%f , %f", &s, &d) == 2 || sscanf(p, "%f %f", &s, &d) == 2) &&
        s >= 70.0f && s <= 250.0f && d >= 40.0f && d <= 150.0f && s > d) {
      current_sys_bp = s;
      current_dia_bp = d;
      updated = true;
      Serial.printf("[BP] Tension mise a jour -> %.0f / %.0f mmHg\n", current_sys_bp, current_dia_bp);
    } else {
      Serial.printf("[BP] Format invalide ('%s'). Ex: 150,95 ou reset\n", raw);
    }
  }

  if (updated && dernier_bpm_valide > 0 && dernier_spo2_valide > 0) {
    runInferenceAndPublish((float)dernier_bpm_valide, (float)dernier_spo2_valide,
                           current_sys_bp, current_dia_bp, false, true);
  }
}

static void mqttCallback(char* topic, byte* payload, unsigned int length) {
  if (strcmp(topic, MQTT_TOPIC_BP_CMD) != 0) return;

  char msg[48];
  size_t copy_len = (length < sizeof(msg) - 1) ? length : (sizeof(msg) - 1);
  memcpy(msg, payload, copy_len);
  msg[copy_len] = '\0';
  parseAndApplyBP(msg);
}

static void handleSerialCommands() {
  if (!Serial.available()) return;

  String cmd = Serial.readStringUntil('\n');
  cmd.trim();
  if (cmd.length() == 0) return;

  if (cmd.equalsIgnoreCase("r")) {
    Serial.println("\n[CMD] Reinitialisation MAX30102...");
    max_connected = initMAX30102();
    dernier_bpm_valide  = -1;
    dernier_spo2_valide = -1;
    compteur_sans_doigt = 0;
    finger_present      = false;
    publishFingerState("absent");
  } else if (strncasecmp(cmd.c_str(), "bp ", 3) == 0) {
    parseAndApplyBP(cmd.c_str() + 3);
  } else if (strncasecmp(cmd.c_str(), "test ", 5) == 0) {
    float tb = 0, ts = 0, tsy = 0, td = 0;
    const char* args = cmd.c_str() + 5;
    if (sscanf(args, "%f %f %f %f", &tb, &ts, &tsy, &td) == 4 ||
        sscanf(args, "%f,%f,%f,%f", &tb, &ts, &tsy, &td) == 4) {
      runInferenceAndPublish(tb, ts, tsy, td, true, true);
    } else {
      Serial.println("[TEST] Format: test <bpm> <spo2> <sys_bp> <dia_bp> (ex: test 125 97 120 80)");
    }
  } else {
    Serial.println("[CMD] Commandes : 'r' | 'bp 150 95' | 'bp reset' | 'test 125 97 120 80'");
  }
}

// ---------------------------------------------------------------------------
//  Gestion Wi-Fi & MQTT (non bloquante)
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

  if (WiFi.status() == WL_CONNECTED) {
    Serial.printf("\n[WiFi] Connecte ! IP : %s\n", WiFi.localIP().toString().c_str());
  } else {
    Serial.println("\n[WiFi] Delai depasse (nouvelle tentative auto en cours).");
  }
}

static void maintainNetwork() {
  uint32_t now_ms = millis();

  if (WiFi.status() != WL_CONNECTED) {
    if (now_ms - last_wifi_retry_ms >= WIFI_RETRY_MS) {
      last_wifi_retry_ms = now_ms;
      Serial.println("[WiFi] Reconnexion...");
      WiFi.begin(WIFI_SSID, WIFI_PASS);
    }
    return;
  }

  if (!mqttClient.connected()) {
    if (now_ms - last_mqtt_retry_ms >= MQTT_RETRY_MS) {
      last_mqtt_retry_ms = now_ms;
      Serial.printf("[MQTT] Connexion a %s:%d (%s)...", MQTT_BROKER, MQTT_PORT, mqtt_client_id);

      if (mqttClient.connect(mqtt_client_id, MQTT_TOPIC_ONLINE, 0, true, "0")) {
        Serial.println(" Connecte !");
        mqttClient.publish(MQTT_TOPIC_ONLINE, "1", true);
        mqttClient.subscribe(MQTT_TOPIC_BP_CMD);
        invalidatePublishedCache();
        publishFingerState(finger_present ? "present" : "absent");
      } else {
        Serial.printf(" Echec (rc=%d)\n", mqttClient.state());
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
  uint32_t t = millis();
  while (!Serial && millis() - t < 3000) delay(10);

  Serial.println("\n=== Carte 2 : DFRobot_BloodOxygen_S (Edge Impulse) -> MQTT ===");
  Serial.printf("Classes du modele (%u) : ", (unsigned)EI_CLASSIFIER_LABEL_COUNT);
  for (size_t i = 0; i < EI_CLASSIFIER_LABEL_COUNT; i++) {
    Serial.printf("[%s] ", ei_classifier_inferencing_categories[i]);
  }
  Serial.printf("\nTension par defaut : %.0f / %.0f mmHg\n", current_sys_bp, current_dia_bp);
  Serial.println("Commandes Serie : 'r' | 'bp 150 95' | 'bp reset' | 'test 125 97 120 80'\n");

  max_connected = initMAX30102();

  uint64_t chipid = ESP.getEfuseMac();
  snprintf(mqtt_client_id, sizeof(mqtt_client_id),
           "FireBeetle_MAX30102_%04X", (uint16_t)(chipid & 0xFFFF));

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

  // 1. Verification deconnexion materielle & reconnexion auto
  bool maxPresent = checkI2CDevice(MAX30102_ADDR);
  if (!maxPresent) {
    if (max_connected) {
      Serial.println("[DIAGNOSTIC] Alerte : MAX30102 deconnecte !");
    }
    max_connected       = false;
    dernier_bpm_valide  = -1;
    dernier_spo2_valide = -1;
    compteur_sans_doigt = 0;
    if (finger_present) {
      finger_present = false;
      publishFingerState("absent");
    }
    return;
  }

  if (maxPresent && !max_connected) {
    max_connected = initMAX30102();
    if (!max_connected) return;
  }

  // 2. Lecture DFRobot_BloodOxygen_S
  MAX30102.getHeartbeatSPO2();
  int rawSpo2 = MAX30102._sHeartbeatSPO2.SPO2;
  int rawBpm  = MAX30102._sHeartbeatSPO2.Heartbeat;

  // Anti -1 transitoires (identique a ton ancien code)
  if (rawBpm > 0 || rawSpo2 > 0) {
    compteur_sans_doigt = 0;
    if (rawBpm  > 0) dernier_bpm_valide  = rawBpm;
    if (rawSpo2 > 0) dernier_spo2_valide = rawSpo2;

    if (!finger_present) {
      finger_present = true;
      publishFingerState("present");
    }
  } else {
    compteur_sans_doigt++;
    if (compteur_sans_doigt >= MAX_CYCLES_SANS_DOIGT) {
      dernier_bpm_valide  = -1;
      dernier_spo2_valide = -1;
      if (finger_present) {
        finger_present = false;
        publishFingerState("absent");
      }
    }
  }

  Serial.printf("MAX30102 -> SpO2: %d %% (brut:%d) | BPM: %d (brut:%d)\n",
                dernier_spo2_valide, rawSpo2, dernier_bpm_valide, rawBpm);

  // 3. Classification Edge Impulse & publication MQTT des qu'une paire valide existe
  if (dernier_bpm_valide > 0 && dernier_spo2_valide > 0) {
    runInferenceAndPublish((float)dernier_bpm_valide,
                           (float)dernier_spo2_valide,
                           current_sys_bp,
                           current_dia_bp,
                           false,
                           false);
  }
}