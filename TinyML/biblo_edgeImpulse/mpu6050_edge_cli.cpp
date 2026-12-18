/*
 * ============================================================================
 *  Collecte Accéléromètre MPU6050 (3s @ 50Hz) -> Edge Impulse (Projet: mpu6050)
 *  Carte : DFRobot FireBeetle ESP32 (Bus I2C partagé MPU6050 + MAX30102)
 *  Aucune bibliothèque externe requise.
 * ============================================================================
 */

#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <Wire.h>
#include "esp_timer.h"

// ---------------------------------------------------------------------------
//  1. Configuration Wi-Fi & Clé API du projet Edge Impulse "mpu6050"
// ---------------------------------------------------------------------------
const char* ssid     = "iot";
const char* password = "iotisis;";   

const char* ei_api_key = "ei_21828afb6bfe96c9f3f355464bf86010f5cf23a313344d26";

// ---------------------------------------------------------------------------
//  2. Paramètres I2C (FireBeetle ESP32) & Acquisition (3 secondes à 50 Hz)
// ---------------------------------------------------------------------------
#define I2C_SDA_PIN       21
#define I2C_SCL_PIN       22
#define MPU6050_ADDR_LOW  0x68
#define MPU6050_ADDR_HIGH 0x69

#define SAMPLE_RATE_HZ    50
#define INTERVAL_MS       (1000 / SAMPLE_RATE_HZ)     // 20 ms entre chaque mesure
#define DURATION_MS       3000                        // 3 secondes de capture
#define NUM_SAMPLES       (DURATION_MS / INTERVAL_MS) // 150 échantillons

static uint8_t  mpu_addr = 0;
static String   current_label = "";
static uint32_t sample_counter = 1;

// Tampons pour les 150 mesures (accX, accY, accZ en m/s²)
static float acc_x[NUM_SAMPLES];
static float acc_y[NUM_SAMPLES];
static float acc_z[NUM_SAMPLES];

// ---------------------------------------------------------------------------
//  Initialisation & Lecture directe des registres du MPU6050
// ---------------------------------------------------------------------------
bool initMPU6050() {
  Wire.begin(I2C_SDA_PIN, I2C_SCL_PIN);
  Wire.setClock(400000); // Mode rapide 400 kHz (compatible MPU6050 + MAX30102)

  // Détection automatique de l'adresse du MPU6050 (0x68 ou 0x69)
  uint8_t candidates[2] = {MPU6050_ADDR_LOW, MPU6050_ADDR_HIGH};
  for (int i = 0; i < 2; i++) {
    Wire.beginTransmission(candidates[i]);
    if (Wire.endTransmission() == 0) {
      mpu_addr = candidates[i];
      break;
    }
  }
  if (mpu_addr == 0) return false;

  // Réveil du MPU6050 (registre PWR_MGMT_1 = 0x6B -> 0x00)
  Wire.beginTransmission(mpu_addr);
  Wire.write(0x6B);
  Wire.write(0x00);
  Wire.endTransmission(true);
  delay(50);

  // Calibre accéléromètre ±4g (registre ACCEL_CONFIG = 0x1C -> 0x08)
  Wire.beginTransmission(mpu_addr);
  Wire.write(0x1C);
  Wire.write(0x08);
  Wire.endTransmission(true);

  return true;
}

bool readMPU6050Accel(float &ax, float &ay, float &az) {
  Wire.beginTransmission(mpu_addr);
  Wire.write(0x3B); // Registre de départ ACCEL_XOUT_H
  if (Wire.endTransmission(false) != 0) return false;

  if (Wire.requestFrom((int)mpu_addr, 6, (int)true) != 6) return false;

  int16_t rawX = (Wire.read() << 8) | Wire.read();
  int16_t rawY = (Wire.read() << 8) | Wire.read();
  int16_t rawZ = (Wire.read() << 8) | Wire.read();

  // Conversion en m/s² (sensibilité ±4g = 8192 LSB/g, 1g = 9.80665 m/s²)
  const float scale = 9.80665f / 8192.0f;
  ax = rawX * scale;
  ay = rawY * scale;
  az = rawZ * scale;
  return true;
}

// ---------------------------------------------------------------------------
//  Capture pendant 3 secondes précises + Envoi HTTPS vers Edge Impulse
// ---------------------------------------------------------------------------
void captureAndUpload3Seconds() {
  if (current_label.length() == 0) {
    Serial.println("[!] Tapez d'abord le nom d'une classe (ex: ouverture) + Entree.");
    return;
  }

  Serial.println("\n>>> CAPTURE EN COURS (3 secondes) — Effectuez le mouvement maintenant !");
  const int64_t step_us = (int64_t)INTERVAL_MS * 1000LL;
  int64_t next_tick = esp_timer_get_time();

  for (int i = 0; i < NUM_SAMPLES; i++) {
    while (esp_timer_get_time() < next_tick) {
      delayMicroseconds(100);
    }
    next_tick += step_us;

    if (!readMPU6050Accel(acc_x[i], acc_y[i], acc_z[i])) {
      acc_x[i] = (i > 0) ? acc_x[i - 1] : 0.0f;
      acc_y[i] = (i > 0) ? acc_y[i - 1] : 0.0f;
      acc_z[i] = (i > 0) ? acc_z[i - 1] : 9.81f;
    }
  }
  Serial.println(">>> Capture terminee ! Construction et envoi HTTPS vers Edge Impulse...");

  // Construction du payload JSON au format officiel Edge Impulse Data Acquisition
  String payload;
  payload.reserve(4600);
  payload += "{\"protected\":{\"ver\":\"v1\",\"alg\":\"none\",\"iat\":0},\"signature\":\"00\",";
  payload += "\"payload\":{\"device_name\":\"FireBeetle_ESP32_MPU6050\",\"device_type\":\"ESP32_FIREBEETLE\",";
  payload += "\"interval_ms\":" + String(INTERVAL_MS) + ",";
  payload += "\"sensors\":[{\"name\":\"accX\",\"units\":\"m/s2\"},{\"name\":\"accY\",\"units\":\"m/s2\"},{\"name\":\"accZ\",\"units\":\"m/s2\"}],";
  payload += "\"values\":[";

  char row[48];
  for (int i = 0; i < NUM_SAMPLES; i++) {
    snprintf(row, sizeof(row), "[%.3f,%.3f,%.3f]%s",
             acc_x[i], acc_y[i], acc_z[i], (i < NUM_SAMPLES - 1) ? "," : "");
    payload += row;
  }
  payload += "]}}";

  // Nom de fichier unique pour éviter tout rejet de doublon par Edge Impulse
  String safeLabel = current_label;
  safeLabel.replace(" ", "_");
  String fileName = safeLabel + "_" + String(sample_counter++) + ".json";

  WiFiClientSecure client;
  client.setInsecure();

  HTTPClient http;
  if (!http.begin(client, "https://ingestion.edgeimpulse.com/api/training/data")) {
    Serial.println("[Erreur] Impossible d'initialiser la connexion HTTPS.");
    return;
  }

  http.addHeader("Content-Type", "application/json");
  http.addHeader("x-api-key", ei_api_key);
  http.addHeader("x-label", current_label);
  http.addHeader("x-file-name", fileName);
  http.addHeader("x-disallow-duplicates", "0");

  int httpCode = http.POST(payload);
  if (httpCode == 200) {
    Serial.printf("[OK] HTTP 200 -> Ech. [%s] (%s) envoye dans le projet mpu6050 !\n",
                  current_label.c_str(), fileName.c_str());
  } else {
    Serial.printf("[Erreur HTTP %d] Reponse : %s\n", httpCode, http.getString().c_str());
  }
  http.end();

  Serial.println("Appuyez sur Entree (ou Espace + Entree) pour relancer 3s, ou tapez une nouvelle classe.");
}

// ---------------------------------------------------------------------------
void setup() {
  Serial.begin(115200);
  uint32_t t = millis();
  while (!Serial && millis() - t < 3000) delay(10);

  Serial.println("\n=== Collecte MPU6050 (3s) -> Edge Impulse (Projet: mpu6050) ===");

  if (!initMPU6050()) {
    Serial.println("[ERREUR] MPU6050 non detecte sur SDA=21, SCL=22 ! Verifiez le cablage.");
    while (true) delay(1000);
  }
  Serial.printf("MPU6050 detecte sur l'adresse I2C 0x%02X (MAX30102 ignore).\n", mpu_addr);

  WiFi.mode(WIFI_STA);
  WiFi.begin(ssid, password);
  Serial.print("Connexion au Wi-Fi 'iot'");
  while (WiFi.status() != WL_CONNECTED) {
    delay(400);
    Serial.print(".");
  }
  Serial.printf("\nWi-Fi connecte ! IP : %s\n", WiFi.localIP().toString().c_str());

  Serial.println("\n--- MODE D'EMPLOI ---");
  Serial.println("1) Tapez le nom de la classe + Entree :");
  Serial.println("   -> ouverture | fermeture | maintenue ouvert | maintenue fermet");
  Serial.println("2) Appuyez sur Entree (ou Espace + Entree) pour enregistrer 3 secondes.");
}

void loop() {
  if (Serial.available()) {
    String cmd = Serial.readStringUntil('\n');
    cmd.trim();

    if (cmd.length() > 0) {
      current_label = cmd;
      Serial.println("\n>> Classe active : [" + current_label + "]");
      Serial.println(">> Appuyez sur Entree (ou Espace + Entree) pour demarrer la capture de 3s.");
    } else {
      captureAndUpload3Seconds();
    }
  }
}