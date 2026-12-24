// RAM probe: can the ESP8266 in the SmallTV-Ultra / SD PRO do WPA3 and still have
// room for what AssetPriceTv does (web server + HTTPS price requests)?
// It is not a firmware for daily use: no screen, no settings, no update page.
//
// Results go to the serial port (115200) and to http://<ip>/ once connected.
#include <stdio.h>
#include <string.h>
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_tls.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "secrets.h"

#define GOT_IP BIT0
#define FETCH_STACK 8192
#define ROUNDS 5  // repeats show leaks and fragmentation

static const char *TAG = "probe";
static EventGroupHandle_t events;

// ---------- measurements ----------
// "dram" is ordinary memory. "iram" is spare instruction RAM that only takes 32-bit
// access, so most buffers can't use it. "low" is the least that was ever free.
typedef struct {
  const char *step;
  uint32_t dram, dramLow, iram;
} Sample;
static Sample samples[12];
static int sampleCount;

static void sample(const char *step) {
  Sample s = {.step = step,
              .dram = heap_caps_get_free_size(MALLOC_CAP_8BIT),
              .dramLow = heap_caps_get_minimum_free_size(MALLOC_CAP_8BIT)};
  s.iram = heap_caps_get_free_size(MALLOC_CAP_32BIT) - s.dram;
  ESP_LOGI(TAG, "RAM %-14s dram %6u  low %6u  iram %6u", s.step, s.dram, s.dramLow, s.iram);
  if (sampleCount < sizeof(samples) / sizeof(samples[0])) samples[sampleCount++] = s;
}

// ---------- Wi-Fi ----------
static void onWifi(void *arg, esp_event_base_t base, int32_t id, void *data) {
  if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
    esp_wifi_connect();
  } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
    xEventGroupClearBits(events, GOT_IP);
    ESP_LOGW(TAG, "disconnected, reason %d", ((wifi_event_sta_disconnected_t *)data)->reason);
    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_wifi_connect();
  } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
    ESP_LOGI(TAG, "open http://%s/", ip4addr_ntoa(&((ip_event_got_ip_t *)data)->ip_info.ip));
    xEventGroupSetBits(events, GOT_IP);
  }
}

static void startWifi(void) {
  events = xEventGroupCreate();
  ESP_ERROR_CHECK(esp_netif_init());
  ESP_ERROR_CHECK(esp_event_loop_create_default());
  wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
  ESP_ERROR_CHECK(esp_wifi_init(&init));
  ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, onWifi, NULL));
  ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, onWifi, NULL));
  wifi_config_t cfg = {.sta = {.ssid = WIFI_SSID, .password = WIFI_PASS}};
#if CONFIG_ESP8266_WIFI_ENABLE_WPA3_SAE
  // Refuse anything below WPA3, so a connection proves that WPA3 works.
  cfg.sta.threshold.authmode = WIFI_AUTH_WPA3_PSK;
  cfg.sta.pmf_cfg.capable = true;
  cfg.sta.pmf_cfg.required = true;
#else
  cfg.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
#endif
  ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
  ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
  ESP_ERROR_CHECK(esp_wifi_set_config(ESP_IF_WIFI_STA, &cfg));
  ESP_ERROR_CHECK(esp_wifi_start());
}

// ---------- web page ----------
static esp_err_t onIndex(httpd_req_t *req) {
  char line[96];
  httpd_resp_set_type(req, "text/plain");
  for (int i = 0; i < sampleCount; i++) {
    const Sample *s = &samples[i];
    snprintf(line, sizeof(line), "%-14s dram %6u  low %6u  iram %6u\n", s->step, s->dram, s->dramLow,
             s->iram);
    httpd_resp_send_chunk(req, line, strlen(line));
  }
  return httpd_resp_send_chunk(req, NULL, 0);
}

static void startWeb(void) {
  httpd_handle_t server = NULL;
  httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
  cfg.max_open_sockets = 3;
  ESP_ERROR_CHECK(httpd_start(&server, &cfg));
  static const httpd_uri_t index = {.uri = "/", .method = HTTP_GET, .handler = onIndex};
  ESP_ERROR_CHECK(httpd_register_uri_handler(server, &index));
}

// ---------- HTTPS ----------
// One request to each service the firmware uses.
static const struct {
  const char *host, *path;
} SITES[] = {
    {"api.coingecko.com",
     "/api/v3/simple/price?ids=bitcoin,ethereum&vs_currencies=usd&include_24hr_change=true"},
    {"api.gold-api.com", "/price/XAU"},
    {"query1.finance.yahoo.com", "/v8/finance/chart/%5ENDX?interval=1d&range=1d"},
};

static bool fetch(const char *host, const char *path) {
  char url[160], buf[256];
  snprintf(url, sizeof(url), "https://%s%s", host, path);
  esp_tls_cfg_t cfg = {.timeout_ms = 12000};
  esp_tls_t *tls = esp_tls_conn_http_new(url, &cfg);
  if (!tls) {
    ESP_LOGE(TAG, "%s: TLS failed", host);
    return false;
  }
  int len = snprintf(buf, sizeof(buf),
                     "GET %s HTTP/1.0\r\nHost: %s\r\nUser-Agent: AssetPriceTv/wpa3-probe\r\n\r\n", path, host);
  int status = 0, total = 0, n = -1;
  if (esp_tls_conn_write(tls, buf, len) == len) {
    while ((n = esp_tls_conn_read(tls, buf, sizeof(buf) - 1)) > 0) {
      if (!total) {
        buf[n] = 0;
        sscanf(buf, "HTTP/%*s %d", &status);
      }
      total += n;
    }
  }
  esp_tls_conn_delete(tls);
  ESP_LOGI(TAG, "%s: HTTP %d, %d bytes", host, status, total);
  return status == 200;
}

static void fetchTask(void *arg) {
  static const char *const NAMES[ROUNDS] = {"https 1", "https 2", "https 3", "https 4", "https 5"};
  int ok = 0, tried = 0;
  for (int round = 0; round < ROUNDS; round++) {
    for (int i = 0; i < sizeof(SITES) / sizeof(SITES[0]); i++) {
      xEventGroupWaitBits(events, GOT_IP, pdFALSE, pdTRUE, portMAX_DELAY);
      tried++;
      ok += fetch(SITES[i].host, SITES[i].path);
    }
    sample(NAMES[round]);
    vTaskDelay(pdMS_TO_TICKS(3000));
  }
  ESP_LOGI(TAG, "done: %d of %d requests worked, fetch stack never used %u bytes", ok, tried,
           (unsigned)uxTaskGetStackHighWaterMark(NULL));
  vTaskDelete(NULL);
}

void app_main(void) {
  ESP_ERROR_CHECK(nvs_flash_init());
  sample("boot");
  startWifi();
  sample("wifi started");
  xEventGroupWaitBits(events, GOT_IP, pdFALSE, pdTRUE, portMAX_DELAY);
  sample("wifi joined");  // "low" now includes the WPA3 handshake
  startWeb();
  sample("web server");
  if (xTaskCreate(fetchTask, "fetch", FETCH_STACK, NULL, 5, NULL) != pdPASS)
    ESP_LOGE(TAG, "not enough RAM for the fetch task");
}
