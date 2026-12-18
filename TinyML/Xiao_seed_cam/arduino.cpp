/*
 * ============================================================================
 *  Comptage de médicaments + Pont USB Série (COM6) -> MQTT Raspberry Pi
 *  XIAO ESP32S3 Sense (OV2640) | Edge Impulse FOMO (160x160 RGB, int8, EON)
 * ----------------------------------------------------------------------------
 *  Sans Wi-Fi, sans téléphone, sans pare-feu !
 *  Envoie sur le port USB : "MED:{json}" et "IMG:<base64_jpeg>"
 *  Réglages Arduino IDE : XIAO_ESP32S3 | PSRAM: OPI PSRAM
 *                         USB CDC On Boot: Enabled | CPU 240 MHz
 * ============================================================================
 */

#include <stdarg.h>
#include <math.h>
#include "esp_camera.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "img_converters.h"
#include "mbedtls/base64.h"
#include <xiao_seed_cam_inferencing.h>

#if EI_CLASSIFIER_OBJECT_DETECTION != 1
#error "Ce sketch attend un modèle de détection d'objets (FOMO)."
#endif

// ---------------------------------------------------------------------------
//  Brochage CAMERA_MODEL_XIAO_ESP32S3
// ---------------------------------------------------------------------------
#define PWDN_GPIO_NUM  -1
#define RESET_GPIO_NUM -1
#define XCLK_GPIO_NUM  10
#define SIOD_GPIO_NUM  40
#define SIOC_GPIO_NUM  39
#define Y9_GPIO_NUM    48
#define Y8_GPIO_NUM    11
#define Y7_GPIO_NUM    12
#define Y6_GPIO_NUM    14
#define Y5_GPIO_NUM    16
#define Y4_GPIO_NUM    18
#define Y3_GPIO_NUM    17
#define Y2_GPIO_NUM    15
#define VSYNC_GPIO_NUM 38
#define HREF_GPIO_NUM  47
#define PCLK_GPIO_NUM  13

// ---------------------------------------------------------------------------
//  Paramètres Image & IA (alignés sur l'entraînement 240x240 -> 160x160)
// ---------------------------------------------------------------------------
#define CAM_W                  240
#define CAM_H                  240

#define JPG_MAX                (48 * 1024)
#define B64_MAX                (((JPG_MAX + 2) / 3) * 4 + 4)
#define JSON_MAX               3072
#define MAX_RAW_DETS           64
#define MAX_OUT_DETS           24

#define SERIAL_IMG_INTERVAL_MS 250   // ~4 images/s vers Node-RED
#define SERIAL_MED_INTERVAL_MS 250

static volatile float g_merge_dist = 14.0f;
static volatile float g_min_conf   = 0.55f;

#define SWAP_RB_AFTER_DECODE 1

struct Det {
  int   cls;
  float score;
  float cx, cy;
  float x1, y1, x2, y2;
  float weight_sum;
};

// ---------------------------------------------------------------------------
//  Tampons pré-alloués en OPI PSRAM
// ---------------------------------------------------------------------------
static uint8_t *jpg_shared = nullptr;
static size_t   jpg_len    = 0;
static uint32_t frame_seq  = 0;
static SemaphoreHandle_t frame_mtx = nullptr;

static uint8_t *ai_jpg     = nullptr;
static uint8_t *rgb_cam    = nullptr;
static uint8_t *model_in   = nullptr;
static uint8_t *tx_jpg     = nullptr;
static uint8_t *b64_buf    = nullptr;

static char json_shared[JSON_MAX];
static uint32_t json_seq   = 0;
static SemaphoreHandle_t res_mtx = nullptr;

// ---------------------------------------------------------------------------
//  Utilitaires JSON & envoi USB non bloquant
// ---------------------------------------------------------------------------
static int jprintf(char *b, int cap, int off, const char *fmt, ...) {
  if (off >= cap - 1) return off;
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(b + off, cap - off, fmt, ap);
  va_end(ap);
  if (n < 0) return off;
  if (n >= cap - off) return cap - 1;
  return off + n;
}

static bool serial_write_all(const uint8_t *data, size_t len) {
  size_t off = 0;
  uint32_t last_progress = millis();
  while (off < len) {
    int avail = Serial.availableForWrite();
    if (avail > 0) {
      size_t chunk = len - off;
      if (chunk > (size_t)avail) chunk = (size_t)avail;
      if (chunk > 256) chunk = 256;
      size_t written = Serial.write(data + off, chunk);
      if (written > 0) {
        off += written;
        last_progress = millis();
        continue;
      }
    }
    if (millis() - last_progress > 200) return false;
    vTaskDelay(1);
  }
  return true;
}

// ---------------------------------------------------------------------------
//  Tâche d'envoi USB Série vers le script PC (Core 0)
// ---------------------------------------------------------------------------
static void serial_task(void *) {
  static char tx_json[JSON_MAX];
  uint32_t last_img_seq  = 0;
  uint32_t last_json_seq = 0;
  int64_t  last_img_ms   = 0;
  int64_t  last_med_ms   = 0;

  for (;;) {
    if (!Serial) {
      vTaskDelay(pdMS_TO_TICKS(50));
      continue;
    }

    int64_t now_ms = esp_timer_get_time() / 1000;

    // 1) Envoi du comptage & boîtes JSON
    if (now_ms - last_med_ms >= SERIAL_MED_INTERVAL_MS) {
      size_t jlen = 0;
      xSemaphoreTake(res_mtx, portMAX_DELAY);
      if (json_seq != last_json_seq) {
        strlcpy(tx_json, json_shared, sizeof(tx_json));
        jlen = strlen(tx_json);
        last_json_seq = json_seq;
      }
      xSemaphoreGive(res_mtx);

      if (jlen > 0) {
        if (serial_write_all((const uint8_t *)"MED:", 4) &&
            serial_write_all((const uint8_t *)tx_json, jlen)) {
          serial_write_all((const uint8_t *)"\n", 1);
        }
        last_med_ms = now_ms;
      }
    }

    // 2) Envoi de l'image JPEG encodée en Base64
    if (now_ms - last_img_ms >= SERIAL_IMG_INTERVAL_MS) {
      size_t len = 0;
      xSemaphoreTake(frame_mtx, portMAX_DELAY);
      if (frame_seq != last_img_seq && jpg_len > 0 && jpg_len <= JPG_MAX) {
        len = jpg_len;
        memcpy(tx_jpg, jpg_shared, len);
        last_img_seq = frame_seq;
      }
      xSemaphoreGive(frame_mtx);

      if (len > 0) {
        size_t b64_len = 0;
        if (mbedtls_base64_encode(b64_buf, B64_MAX, &b64_len, tx_jpg, len) == 0 && b64_len > 0) {
          if (serial_write_all((const uint8_t *)"IMG:", 4) &&
              serial_write_all(b64_buf, b64_len)) {
            serial_write_all((const uint8_t *)"\n", 1);
          }
        }
        last_img_ms = now_ms;
      }
    }

    vTaskDelay(pdMS_TO_TICKS(15));
  }
}

// ---------------------------------------------------------------------------
//  Tâche caméra (Core 1)
// ---------------------------------------------------------------------------
static void cam_task(void *) {
  for (;;) {
    camera_fb_t *fb = esp_camera_fb_get();
    if (!fb) { vTaskDelay(pdMS_TO_TICKS(15)); continue; }

    if (fb->format == PIXFORMAT_JPEG && fb->len > 0 && fb->len <= JPG_MAX) {
      xSemaphoreTake(frame_mtx, portMAX_DELAY);
      memcpy(jpg_shared, fb->buf, fb->len);
      jpg_len = fb->len;
      frame_seq++;
      xSemaphoreGive(frame_mtx);
    }
    esp_camera_fb_return(fb);
    vTaskDelay(pdMS_TO_TICKS(15));
  }
}

// ---------------------------------------------------------------------------
//  Redimensionnement bilinéaire 240x240 -> 160x160
// ---------------------------------------------------------------------------
static void resize_to_model(const uint8_t *src, uint8_t *dst) {
  const int   dw = EI_CLASSIFIER_INPUT_WIDTH;
  const int   dh = EI_CLASSIFIER_INPUT_HEIGHT;
  const float sx = (float)CAM_W / dw;
  const float sy = (float)CAM_H / dh;

  for (int y = 0; y < dh; y++) {
    float fy = (y + 0.5f) * sy - 0.5f;
    if (fy < 0) fy = 0;
    int y0 = (int)fy;
    int y1 = (y0 + 1 < CAM_H) ? y0 + 1 : CAM_H - 1;
    float wy = fy - y0;
    const uint8_t *r0 = src + (y0 * CAM_W) * 3;
    const uint8_t *r1 = src + (y1 * CAM_W) * 3;

    for (int x = 0; x < dw; x++) {
      float fx = (x + 0.5f) * sx - 0.5f;
      if (fx < 0) fx = 0;
      int x0 = (int)fx;
      int x1 = (x0 + 1 < CAM_W) ? x0 + 1 : CAM_W - 1;
      float wx = fx - x0;

      for (int c = 0; c < 3; c++) {
        float p00 = r0[x0 * 3 + c], p01 = r0[x1 * 3 + c];
        float p10 = r1[x0 * 3 + c], p11 = r1[x1 * 3 + c];
        float top = p00 + (p01 - p00) * wx;
        float bot = p10 + (p11 - p10) * wx;
        int   oc  = SWAP_RB_AFTER_DECODE ? (2 - c) : c;
        dst[(y * dw + x) * 3 + oc] = (uint8_t)(top + (bot - top) * wy + 0.5f);
      }
    }
  }
}

static int ei_get_data(size_t offset, size_t length, float *out_ptr) {
  size_t px = offset * 3;
  for (size_t i = 0; i < length; i++) {
    out_ptr[i] = (float)((model_in[px] << 16) | (model_in[px + 1] << 8) | model_in[px + 2]);
    px += 3;
  }
  return 0;
}

// ---------------------------------------------------------------------------
//  Clustering adaptatif FOMO (Anchors dynamiques + 3 classes séparées)
// ---------------------------------------------------------------------------
static int cluster_fomo_detections(Det *in, int n, Det *out, int max_out, float merge_dist) {
  for (int i = 1; i < n; i++) {
    Det k = in[i];
    int j = i - 1;
    while (j >= 0 && in[j].score < k.score) { in[j + 1] = in[j]; j--; }
    in[j + 1] = k;
  }

  bool valid[MAX_RAW_DETS];
  for (int i = 0; i < n; i++) {
    valid[i] = true;
    for (int prev = 0; prev < i; prev++) {
      if (!valid[prev]) continue;
      if (in[prev].cls != in[i].cls) {
        float dx = in[prev].cx - in[i].cx;
        float dy = in[prev].cy - in[i].cy;
        if (dx * dx + dy * dy < 36.0f) {
          valid[i] = false;
          break;
        }
      }
    }
  }

  const float d2max = merge_dist * merge_dist;
  int kept = 0;

  for (int i = 0; i < n; i++) {
    if (!valid[i]) continue;

    int best_cluster = -1;
    float best_d2 = d2max;

    if (merge_dist > 0.0f) {
      for (int k = 0; k < kept; k++) {
        if (out[k].cls != in[i].cls) continue;
        float clamped_x = fmaxf(out[k].x1, fminf(in[i].cx, out[k].x2));
        float clamped_y = fmaxf(out[k].y1, fminf(in[i].cy, out[k].y2));
        float dx = clamped_x - in[i].cx;
        float dy = clamped_y - in[i].cy;
        float d2 = dx * dx + dy * dy;
        if (d2 <= best_d2) {
          best_d2 = d2;
          best_cluster = k;
        }
      }
    }

    if (best_cluster >= 0) {
      Det &c = out[best_cluster];
      if (in[i].x1 < c.x1) c.x1 = in[i].x1;
      if (in[i].y1 < c.y1) c.y1 = in[i].y1;
      if (in[i].x2 > c.x2) c.x2 = in[i].x2;
      if (in[i].y2 > c.y2) c.y2 = in[i].y2;
      c.cx = 0.5f * (c.x1 + c.x2);
      c.cy = 0.5f * (c.y1 + c.y2);
      if (in[i].score > c.score) c.score = in[i].score;
      c.weight_sum += in[i].score;
    } else if (kept < max_out) {
      out[kept] = in[i];
      out[kept].weight_sum = in[i].score;
      kept++;
    }
  }
  return kept;
}

static int label_index(const char *label) {
  for (int i = 0; i < EI_CLASSIFIER_LABEL_COUNT; i++)
    if (strcmp(label, ei_classifier_inferencing_categories[i]) == 0) return i;
  return -1;
}

// ---------------------------------------------------------------------------
//  Tâche IA (Core 1)
// ---------------------------------------------------------------------------
static void ai_task(void *) {
  static ei_impulse_result_t result;
  static Det raw[MAX_RAW_DETS];
  static Det kept[MAX_OUT_DETS];
  static char json_tmp[JSON_MAX];

  signal_t signal;
  signal.total_length = EI_CLASSIFIER_INPUT_WIDTH * EI_CLASSIFIER_INPUT_HEIGHT;
  signal.get_data     = &ei_get_data;

  uint32_t last_seq = 0;
  float    fps = 0;
  int64_t  last_done = esp_timer_get_time();

  for (;;) {
    size_t len = 0;
    xSemaphoreTake(frame_mtx, portMAX_DELAY);
    if (frame_seq != last_seq && jpg_len > 0) {
      len = jpg_len;
      memcpy(ai_jpg, jpg_shared, len);
      last_seq = frame_seq;
    }
    xSemaphoreGive(frame_mtx);

    if (len == 0) { vTaskDelay(pdMS_TO_TICKS(10)); continue; }

    if (!fmt2rgb888(ai_jpg, len, PIXFORMAT_JPEG, rgb_cam)) continue;
    resize_to_model(rgb_cam, model_in);

    EI_IMPULSE_ERROR err = run_classifier(&signal, &result, false);
    if (err != EI_IMPULSE_OK) { vTaskDelay(pdMS_TO_TICKS(50)); continue; }

    const float thr = g_min_conf;
    int nraw = 0;
    for (uint32_t i = 0; i < result.bounding_boxes_count && nraw < MAX_RAW_DETS; i++) {
      ei_impulse_result_bounding_box_t bb = result.bounding_boxes[i];
      if (bb.value < thr || bb.label == nullptr) continue;
      int ci = label_index(bb.label);
      if (ci < 0) continue;

      raw[nraw].cls   = ci;
      raw[nraw].score = bb.value;
      raw[nraw].x1    = (float)bb.x;
      raw[nraw].y1    = (float)bb.y;
      raw[nraw].x2    = (float)(bb.x + bb.width);
      raw[nraw].y2    = (float)(bb.y + bb.height);
      raw[nraw].cx    = bb.x + bb.width  * 0.5f;
      raw[nraw].cy    = bb.y + bb.height * 0.5f;
      nraw++;
    }

    int nk = cluster_fomo_detections(raw, nraw, kept, MAX_OUT_DETS, g_merge_dist);

    int counts[EI_CLASSIFIER_LABEL_COUNT] = {0};
    for (int i = 0; i < nk; i++) counts[kept[i].cls]++;

    const float scale = (float)CAM_W / EI_CLASSIFIER_INPUT_WIDTH;
    int inf_ms = (int)(result.timing.dsp + result.timing.classification);

    int64_t now = esp_timer_get_time();
    float inst = 1e6f / (float)(now - last_done);
    fps = (fps == 0) ? inst : fps * 0.8f + inst * 0.2f;
    last_done = now;

    int o = 0;
    o = jprintf(json_tmp, JSON_MAX, o, "{\"inf_ms\":%d,\"fps\":%.1f,\"dist\":%.0f,\"thr\":%.2f,\"total\":%d,\"counts\":{",
                inf_ms, fps, (float)g_merge_dist, (float)g_min_conf, nk);
    for (int i = 0; i < EI_CLASSIFIER_LABEL_COUNT; i++)
      o = jprintf(json_tmp, JSON_MAX, o, "%s\"%s\":%d", i ? "," : "", ei_classifier_inferencing_categories[i], counts[i]);
    o = jprintf(json_tmp, JSON_MAX, o, "},\"dets\":[");
    for (int i = 0; i < nk; i++) {
      int X = (int)(kept[i].x1 * scale + 0.5f);
      int Y = (int)(kept[i].y1 * scale + 0.5f);
      int W = (int)((kept[i].x2 - kept[i].x1) * scale + 0.5f);
      int H = (int)((kept[i].y2 - kept[i].y1) * scale + 0.5f);
      o = jprintf(json_tmp, JSON_MAX, o, "%s{\"i\":%d,\"l\":\"%s\",\"c\":%.2f,\"x\":%d,\"y\":%d,\"w\":%d,\"h\":%d}",
                  i ? "," : "", kept[i].cls, ei_classifier_inferencing_categories[kept[i].cls],
                  kept[i].score, X, Y, W, H);
    }
    o = jprintf(json_tmp, JSON_MAX, o, "]}");

    xSemaphoreTake(res_mtx, portMAX_DELAY);
    memcpy(json_shared, json_tmp, o + 1);
    json_seq++;
    xSemaphoreGive(res_mtx);

    vTaskDelay(1);
  }
}

// ---------------------------------------------------------------------------
//  Initialisation Caméra (240x240 natif)
// ---------------------------------------------------------------------------
static bool init_camera() {
  camera_config_t c = {};
  c.ledc_channel = LEDC_CHANNEL_0;
  c.ledc_timer   = LEDC_TIMER_0;
  c.pin_d0 = Y2_GPIO_NUM;  c.pin_d1 = Y3_GPIO_NUM;
  c.pin_d2 = Y4_GPIO_NUM;  c.pin_d3 = Y5_GPIO_NUM;
  c.pin_d4 = Y6_GPIO_NUM;  c.pin_d5 = Y7_GPIO_NUM;
  c.pin_d6 = Y8_GPIO_NUM;  c.pin_d7 = Y9_GPIO_NUM;
  c.pin_xclk  = XCLK_GPIO_NUM;
  c.pin_pclk  = PCLK_GPIO_NUM;
  c.pin_vsync = VSYNC_GPIO_NUM;
  c.pin_href  = HREF_GPIO_NUM;
  c.pin_sccb_sda = SIOD_GPIO_NUM;
  c.pin_sccb_scl = SIOC_GPIO_NUM;
  c.pin_pwdn  = PWDN_GPIO_NUM;
  c.pin_reset = RESET_GPIO_NUM;

  c.xclk_freq_hz  = 24000000;
  c.pixel_format  = PIXFORMAT_JPEG;
  c.frame_size    = FRAMESIZE_240X240;
  c.jpeg_quality  = 12;
  c.fb_count      = 2;
  c.fb_location   = CAMERA_FB_IN_PSRAM;
  c.grab_mode     = CAMERA_GRAB_LATEST;

  return (esp_camera_init(&c) == ESP_OK);
}

static void *psram_alloc(size_t n) {
  void *p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!p) { delay(2000); ESP.restart(); }
  memset(p, 0, n);
  return p;
}

// ---------------------------------------------------------------------------
void setup() {
  Serial.begin(115200);
  uint32_t t = millis();
  while (!Serial && millis() - t < 2000) delay(10);

  if (!psramFound()) { while (true) delay(1000); }

  jpg_shared = (uint8_t *)psram_alloc(JPG_MAX);
  ai_jpg     = (uint8_t *)psram_alloc(JPG_MAX);
  tx_jpg     = (uint8_t *)psram_alloc(JPG_MAX);
  b64_buf    = (uint8_t *)psram_alloc(B64_MAX);
  rgb_cam    = (uint8_t *)psram_alloc(CAM_W * CAM_H * 3);
  model_in   = (uint8_t *)psram_alloc(EI_CLASSIFIER_INPUT_WIDTH * EI_CLASSIFIER_INPUT_HEIGHT * 3);

  frame_mtx = xSemaphoreCreateMutex();
  res_mtx   = xSemaphoreCreateMutex();
  strlcpy(json_shared, "{\"inf_ms\":0,\"fps\":0,\"dist\":14,\"thr\":0.55,\"total\":0,\"counts\":{},\"dets\":[]}", JSON_MAX);

  if (!init_camera()) { delay(3000); ESP.restart(); }

  xTaskCreatePinnedToCore(serial_task, "serial_task", 8192,  nullptr, 2, nullptr, 0);
  xTaskCreatePinnedToCore(cam_task,    "cam_task",    4096,  nullptr, 4, nullptr, 1);
  xTaskCreatePinnedToCore(ai_task,     "ai_task",     20480, nullptr, 1, nullptr, 1);
}

void loop() {
  delay(10000);
}