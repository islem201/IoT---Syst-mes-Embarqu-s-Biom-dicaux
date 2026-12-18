/*
 * ============================================================================
 *  Inférence temps réel MPU6050 -> MQTT Raspberry Pi (172.18.32.42:1883)
 *  Carte : DFRobot FireBeetle ESP32 (Bus I2C partagé MPU6050 + MAX30102)
 *  Bibliothèques : mpu6050_inferencing.h (Edge Impulse) + PubSubClient
 *  Envoie UNIQUEMENT la classe d'état sur esp32/sante/mpu6050/etat (sans X/Y/Z)
 * ============================================================================
 */

#include <WiFi.h>
#include <PubSubClient.h>
#include <Wire.h>
#include <math.h>
#include <string.h>
#include "esp_timer.h"
#include <mpu6050_inferencing.h>

// ---------------------------------------------------------------------------
//  1. Vérifications de cohérence avec mpu6050_inferencing.h
// ---------------------------------------------------------------------------
#if EI_CLASSIFIER_OBJECT_DETECTION == 1
#error "Ce sketch attend un modele de classification (MPU6050), pas FOMO."
#endif

#if EI_CLASSIFIER_RAW_SAMPLES_PER_FRAME != 3
#error "Le modele doit utiliser exactement 3 axes (accX, accY, accZ)."
#endif

#if EI_CLASSIFIER_DSP_INPUT_FRAME_SIZE != (EI_CLASSIFIER_RAW_SAMPLE_COUNT * EI_CLASSIFIER_RAW_SAMPLES_PER_FRAME)
#error "Taille de trame DSP incoherente avec SAMPLE_COUNT * 3."
#endif

// ---------------------------------------------------------------------------
//  2. Wi-Fi & MQTT (Raspberry Pi)
// ---------------------------------------------------------------------------
const char* WIFI_SSID   = "iot";
const char* WIFI_PASS   = "iotisis;"; // Avec le point-virgule final

const char* MQTT_BROKER = "172.18.32.42";
const int   MQTT_PORT   = 1883;
const char* MQTT_TOPIC  = "esp32/sante/mpu6050/etat";

#define MQTT_HEARTBEAT_MS     2000   // Rappel periodique si la classe ne change pas
#define MQTT_RETRY_MS         5000
#define WIFI_RETRY_MS         10000

static WiFiClient   wifiClient;
static PubSubClient mqttClient(wifiClient);
static char         mqtt_client_id[48];

static char     last_published_label[64] = "";
static uint32_t last_publish_ms          = 0;
static uint32_t last_mqtt_retry_ms       = 0;
static uint32_t last_wifi_retry_ms       = 0;

// ---------------------------------------------------------------------------
//  3. Paramètres matériels I2C & Remappage optionnel des axes
// ---------------------------------------------------------------------------
#define I2C_SDA_PIN          21
#define I2C_SCL_PIN          22
#define I2C_CLOCK_HZ         100000   // 100 kHz : robuste sur bus partagé avec MAX30102
#define MPU6050_ADDR_LOW     0x68
#define MPU6050_ADDR_HIGH    0x69

#define AXIS_MAP_X           0
#define AXIS_MAP_Y           1
#define AXIS_MAP_Z           2
#define AXIS_SIGN_X          1.0f
#define AXIS_SIGN_Y          1.0f
#define AXIS_SIGN_Z          1.0f

#define SAMPLE_INTERVAL_MS   EI_CLASSIFIER_INTERVAL_MS
#define WINDOW_SAMPLES       EI_CLASSIFIER_RAW_SAMPLE_COUNT
#define NUM_AXES             EI_CLASSIFIER_RAW_SAMPLES_PER_FRAME

#define INFERENCE_EVERY_MS   500
#define CONFIDENCE_THRESHOLD 0.60f

// ---------------------------------------------------------------------------
//  4. États & Buffers (strictement sur Core 1)
// ---------------------------------------------------------------------------
enum ReadMode : uint8_t {
  MODE_STOP_START     = 0,
  MODE_REPEATED_START = 1,
  MODE_SINGLE_BYTES   = 2
};

static bool     wire_started      = false;
static bool     sensor_ready      = false;
static uint8_t  mpu_addr          = 0;
static uint8_t  who_am_i          = 0;
static ReadMode read_mode         = MODE_STOP_START;
static float    accel_scale       = 9.80665f / 8192.0f;

static float    ring_buf[EI_CLASSIFIER_DSP_INPUT_FRAME_SIZE];
static uint8_t  valid_buf[WINDOW_SAMPLES];
static float    infer_buf[EI_CLASSIFIER_DSP_INPUT_FRAME_SIZE];
static size_t   write_idx         = 0;
static size_t   samples_collected = 0;

static float    last_valid_ax     = 0.0f;
static float    last_valid_ay     = 0.0f;
static float    last_valid_az     = 9.81f;
static uint32_t bad_streak        = 0;

static uint32_t last_infer_ms     = 0;
static uint32_t last_retry_ms     = 0;
static int64_t  next_tick_us      = 0;
static bool     buffer_ready_msg  = false;

// ---------------------------------------------------------------------------
//  Outils I2C bas niveau
// ---------------------------------------------------------------------------
static const char* readModeName(ReadMode m) {
  switch (m) {
    case MODE_STOP_START:     return "STOP+START (burst 6 octets)";
    case MODE_REPEATED_START: return "REPEATED_START (burst 6 octets)";
    case MODE_SINGLE_BYTES:   return "OCTET PAR OCTET (0x3B..0x40)";
    default:                  return "?";
  }
}

static bool writeReg(uint8_t reg, uint8_t val) {
  Wire.beginTransmission(mpu_addr);
  Wire.write(reg);
  Wire.write(val);
  return (Wire.endTransmission(true) == 0);
}

static bool readReg(uint8_t reg, uint8_t &val) {
  Wire.beginTransmission(mpu_addr);
  Wire.write(reg);
  if (Wire.endTransmission(true) != 0) return false;
  if (Wire.requestFrom((int)mpu_addr, 1, (int)true) != 1) return false;
  val = (uint8_t)Wire.read();
  return true;
}

static bool isAllZero6(const uint8_t b[6]) {
  return (b[0] | b[1] | b[2] | b[3] | b[4] | b[5]) == 0;
}

static bool isAllFF6(const uint8_t b[6]) {
  return (b[0] & b[1] & b[2] & b[3] & b[4] & b[5]) == 0xFF;
}

static bool readMPU6050Raw6(ReadMode mode, uint8_t out[6]) {
  if (mode == MODE_SINGLE_BYTES) {
    for (int i = 0; i < 6; i++) {
      if (!readReg((uint8_t)(0x3B + i), out[i])) return false;
    }
    return true;
  }

  Wire.beginTransmission(mpu_addr);
  Wire.write(0x3B); // ACCEL_XOUT_H
  bool sendStop = (mode == MODE_STOP_START);
  if (Wire.endTransmission(sendStop) != 0) return false;
  if (Wire.requestFrom((int)mpu_addr, 6, (int)true) != 6) return false;
  for (int i = 0; i < 6; i++) {
    out[i] = (uint8_t)Wire.read();
  }
  return true;
}

static void applyAxisMapping(float sx, float sy, float sz, float &ax, float &ay, float &az) {
  const float s[3] = { sx, sy, sz };
  ax = s[AXIS_MAP_X] * AXIS_SIGN_X;
  ay = s[AXIS_MAP_Y] * AXIS_SIGN_Y;
  az = s[AXIS_MAP_Z] * AXIS_SIGN_Z;
}

static bool decodeAndValidateRaw(const uint8_t b[6], float &ax, float &ay, float &az, float &norm) {
  if (isAllZero6(b) || isAllFF6(b)) return false;

  int16_t rawX = (int16_t)(((uint16_t)b[0] << 8) | b[1]);
  int16_t rawY = (int16_t)(((uint16_t)b[2] << 8) | b[3]);
  int16_t rawZ = (int16_t)(((uint16_t)b[4] << 8) | b[5]);

  applyAxisMapping(rawX * accel_scale, rawY * accel_scale, rawZ * accel_scale, ax, ay, az);
  norm = sqrtf(ax * ax + ay * ay + az * az);
  return (norm > 1.0f && norm < 60.0f);
}

static bool readMPU6050Accel(float &ax, float &ay, float &az, float &norm) {
  uint8_t buf[6] = {0};
  if (!readMPU6050Raw6(read_mode, buf)) return false;
  return decodeAndValidateRaw(buf, ax, ay, az, norm);
}

static bool configureMPU6050(uint8_t clock_src) {
  writeReg(0x6B, 0x80);
  delay(100);
  writeReg(0x68, 0x07);
  delay(50);

  if (!writeReg(0x6B, clock_src)) return false;
  delay(50);
  if (!writeReg(0x6C, 0x00)) return false;
  delay(10);
  if (!writeReg(0x1C, 0x08)) return false; // ±4g (identique entraînement)
  delay(50);

  uint8_t pwr1 = 0xFF, pwr2 = 0xFF, acfg = 0xFF;
  if (!readReg(0x6B, pwr1) || !readReg(0x6C, pwr2) || !readReg(0x1C, acfg)) {
    return false;
  }

  uint8_t afs_sel = (acfg >> 3) & 0x03;
  static const float lsb_per_g[4] = { 16384.0f, 8192.0f, 4096.0f, 2048.0f };
  accel_scale = 9.80665f / lsb_per_g[afs_sel];
  return ((pwr1 & 0x40) == 0);
}

static bool detectWorkingReadMode() {
  const ReadMode modes[3] = { MODE_STOP_START, MODE_REPEATED_START, MODE_SINGLE_BYTES };
  for (int m = 0; m < 3; m++) {
    uint8_t buf[6] = {0};
    float ax = 0, ay = 0, az = 0, norm = 0;
    if (readMPU6050Raw6(modes[m], buf) && decodeAndValidateRaw(buf, ax, ay, az, norm)) {
      read_mode     = modes[m];
      last_valid_ax = ax;
      last_valid_ay = ay;
      last_valid_az = az;
      return true;
    }
    delay(10);
  }
  return false;
}

static bool initMPU6050() {
  if (wire_started) {
    Wire.end();
    delay(20);
  }
  Wire.begin(I2C_SDA_PIN, I2C_SCL_PIN);
  Wire.setClock(I2C_CLOCK_HZ);
  Wire.setTimeOut(50);
  wire_started = true;
  delay(50);

  mpu_addr = 0;
  uint8_t candidates[2] = { MPU6050_ADDR_LOW, MPU6050_ADDR_HIGH };
  for (int i = 0; i < 2; i++) {
    Wire.beginTransmission(candidates[i]);
    if (Wire.endTransmission(true) == 0) {
      mpu_addr = candidates[i];
      break;
    }
  }
  if (mpu_addr == 0) {
    Serial.println("[ERREUR] MPU6050 introuvable (0x68/0x69). Verifiez le cablage I2C.");
    return false;
  }

  readReg(0x75, who_am_i);
  if (configureMPU6050(0x00) && detectWorkingReadMode()) {
    Serial.printf("[OK] MPU6050 (0x%02X, WHO=0x%02X) pret en mode %s\n",
                  mpu_addr, who_am_i, readModeName(read_mode));
    return true;
  }
  if (configureMPU6050(0x01) && detectWorkingReadMode()) {
    Serial.printf("[OK] MPU6050 (0x%02X, WHO=0x%02X, PLL) pret en mode %s\n",
                  mpu_addr, who_am_i, readModeName(read_mode));
    return true;
  }

  Serial.println("[ERREUR] MPU6050 detecte mais lectures accel invalides.");
  return false;
}

// ---------------------------------------------------------------------------
//  Gestion Wi-Fi & MQTT (non bloquante dans loop)
// ---------------------------------------------------------------------------
static void connectWiFi(uint32_t timeout_ms) {
  if (WiFi.status() == WL_CONNECTED) return;

  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  Serial.printf("[WiFi] Connexion a '%s'", WIFI_SSID);

  uint32_t start = millis();
  while (WiFi.status() != WL_CONNECTED && (millis() - start) < timeout_ms) {
    delay(300);
    Serial.print(".");
  }

  if (WiFi.status() == WL_CONNECTED) {
    Serial.printf("\n[WiFi] Connecte ! IP : %s\n", WiFi.localIP().toString().c_str());
  } else {
    Serial.println("\n[WiFi] Delai depasse (nouvelle tentative automatique en cours).");
  }
}

static void maintainNetwork() {
  uint32_t now_ms = millis();
  const int64_t step_us = (int64_t)SAMPLE_INTERVAL_MS * 1000LL;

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
      if (mqttClient.connect(mqtt_client_id)) {
        Serial.println(" Connecte !");
        last_published_label[0] = '\0'; // Force l'envoi de la prochaine classe détectée
      } else {
        Serial.printf(" Echec (rc=%d)\n", mqttClient.state());
      }
      next_tick_us = esp_timer_get_time() + step_us;
    }
    return;
  }

  mqttClient.loop();
}

static void publishStateClass(const char* label) {
  if (!mqttClient.connected()) return;

  uint32_t now_ms = millis();
  bool changed = (strcmp(label, last_published_label) != 0);
  if (!changed && (now_ms - last_publish_ms < MQTT_HEARTBEAT_MS)) return;

  // Envoie UNIQUEMENT le nom de la classe (retained=true)
  if (mqttClient.publish(MQTT_TOPIC, label, true)) {
    strlcpy(last_published_label, label, sizeof(last_published_label));
    last_publish_ms = now_ms;
    Serial.printf("[MQTT] -> %s : '%s'%s\n", MQTT_TOPIC, label, changed ? " (changement)" : "");
  } else {
    Serial.printf("[MQTT] Echec publication (rc=%d)\n", mqttClient.state());
  }
}

static void resetWindow() {
  write_idx         = 0;
  samples_collected = 0;
  bad_streak        = 0;
  buffer_ready_msg  = false;
  last_infer_ms     = millis();
  next_tick_us      = esp_timer_get_time();
}

static int ei_get_data(size_t offset, size_t length, float *out_ptr) {
  memcpy(out_ptr, infer_buf + offset, length * sizeof(float));
  return 0;
}

// ---------------------------------------------------------------------------
void setup() {
  Serial.begin(115200);
  uint32_t t = millis();
  while (!Serial && millis() - t < 3000) delay(10);

  Serial.println("\n=== MPU6050 Temps Reel -> MQTT (Classe seule) ===");
  Serial.printf("Classes (%d) : ", (int)EI_CLASSIFIER_LABEL_COUNT);
  for (size_t i = 0; i < EI_CLASSIFIER_LABEL_COUNT; i++) {
    Serial.printf("[%s] ", ei_classifier_inferencing_categories[i]);
  }
  Serial.println();

  sensor_ready = initMPU6050();

  // Client ID MQTT unique basé sur l'adresse MAC de la carte
  uint64_t chipid = ESP.getEfuseMac();
  snprintf(mqtt_client_id, sizeof(mqtt_client_id), "FireBeetle_MPU6050_%04X", (uint16_t)(chipid & 0xFFFF));

  connectWiFi(15000);
  mqttClient.setServer(MQTT_BROKER, MQTT_PORT);
  maintainNetwork();

  if (sensor_ready) {
    Serial.println("Remplissage initial du buffer (3 s)... Commandes: 'r' = reset MPU\n");
  }
  resetWindow();
  last_retry_ms = millis();
}

// ---------------------------------------------------------------------------
void loop() {
  // Maintien Wi-Fi + MQTT en continu
  maintainNetwork();

  // Commande manuelle de réinitialisation capteur
  if (Serial.available()) {
    String cmd = Serial.readStringUntil('\n');
    cmd.trim();
    if (cmd.equalsIgnoreCase("r")) {
      Serial.println("\n[CMD] Reinitialisation MPU6050...");
      sensor_ready = initMPU6050();
      resetWindow();
    }
  }

  // Re-tentative automatique si le capteur se déconnecte
  if (!sensor_ready) {
    if (millis() - last_retry_ms >= 3000) {
      last_retry_ms = millis();
      sensor_ready = initMPU6050();
      if (sensor_ready) resetWindow();
    }
    delay(20);
    return;
  }

  // Acquisition cadencée à la fréquence exacte du modèle (mono-cœur Core 1)
  int64_t now_us = esp_timer_get_time();
  const int64_t step_us = (int64_t)SAMPLE_INTERVAL_MS * 1000LL;
  if (now_us < next_tick_us) {
    delay(1);
    return;
  }

  next_tick_us += step_us;
  if (next_tick_us < now_us - step_us * 2) {
    next_tick_us = now_us + step_us;
  }

  float ax = 0, ay = 0, az = 0, norm = 0;
  bool ok = readMPU6050Accel(ax, ay, az, norm);
  if (ok) {
    last_valid_ax = ax;
    last_valid_ay = ay;
    last_valid_az = az;
    bad_streak = 0;
  } else {
    bad_streak++;
    if (bad_streak >= 25) {
      Serial.println("[ALERTE] Lectures capteur invalides -> reinitialisation MPU6050 !");
      sensor_ready = false;
      last_retry_ms = millis();
      return;
    }
  }

  size_t base = write_idx * NUM_AXES;
  ring_buf[base + 0] = last_valid_ax;
  ring_buf[base + 1] = last_valid_ay;
  ring_buf[base + 2] = last_valid_az;
  valid_buf[write_idx] = ok ? 1 : 0;

  write_idx = (write_idx + 1) % WINDOW_SAMPLES;
  if (samples_collected < WINDOW_SAMPLES) {
    samples_collected++;
  }

  // Inférence toutes les 500 ms
  uint32_t now_ms = millis();
  if (samples_collected < WINDOW_SAMPLES || (now_ms - last_infer_ms < INFERENCE_EVERY_MS)) {
    return;
  }
  last_infer_ms = now_ms;

  if (!buffer_ready_msg) {
    Serial.println(">>> Buffer 3s pret ! Classification et envoi MQTT demarres.\n");
    buffer_ready_msg = true;
  }

  // Copie chronologique + contrôle interne anti-données corrompues (non envoyé à MQTT)
  float sumNorm = 0.0f;
  size_t invalidCount = 0;
  for (size_t i = 0; i < WINDOW_SAMPLES; i++) {
    size_t src = (write_idx + i) % WINDOW_SAMPLES;
    float vx = ring_buf[src * NUM_AXES + 0];
    float vy = ring_buf[src * NUM_AXES + 1];
    float vz = ring_buf[src * NUM_AXES + 2];

    infer_buf[i * NUM_AXES + 0] = vx;
    infer_buf[i * NUM_AXES + 1] = vy;
    infer_buf[i * NUM_AXES + 2] = vz;

    sumNorm += sqrtf(vx * vx + vy * vy + vz * vz);
    if (!valid_buf[src]) invalidCount++;
  }

  float normMean = sumNorm / WINDOW_SAMPLES;
  if (invalidCount > (WINDOW_SAMPLES / 4) || normMean < 4.0f || normMean > 20.0f) {
    Serial.println("[BLOQUE] Lecture capteur invalide -> rien envoye sur MQTT.");
    return;
  }

  signal_t signal;
  signal.total_length = EI_CLASSIFIER_DSP_INPUT_FRAME_SIZE;
  signal.get_data     = &ei_get_data;

  ei_impulse_result_t result = { 0 };
  if (run_classifier(&signal, &result, false) != EI_IMPULSE_OK) {
    Serial.println("[ERREUR] Echec run_classifier.");
    return;
  }

  size_t best_idx = 0;
  float  best_val = 0.0f;
  for (size_t ix = 0; ix < EI_CLASSIFIER_LABEL_COUNT; ix++) {
    if (result.classification[ix].value > best_val) {
      best_val = result.classification[ix].value;
      best_idx = ix;
    }
  }

  const char* best_label = result.classification[best_idx].label;
  if (best_val >= CONFIDENCE_THRESHOLD) {
    Serial.printf(">> ETAT : %s (%.1f %%)\n", best_label, best_val * 100.0f);
    publishStateClass(best_label);
  } else {
    Serial.printf(">> ETAT : incertain (meilleur: %s %.1f %%)\n", best_label, best_val * 100.0f);
  }
}