#include <string.h>
#include <stdatomic.h>
#include <time.h>
#include "esp_event.h"
#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_psram.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "nvs_flash.h"
#include "private_provision.h"
#include "relay_transport.h"

#ifndef CONFIG_MBEDTLS_HAVE_TIME_DATE
#error "Antenna requires TLS certificate validity-date checking"
#endif

static EventGroupHandle_t network;
static esp_timer_handle_t retry_timer;
static unsigned retry_seconds = 1;
static atomic_uint wifi_start_ms;
uint32_t station_start_uptime_ms(void) { return atomic_load(&wifi_start_ms); }
static const char *TAG = "station";

static void connect_station(void *arg)
{
    esp_err_t err = esp_wifi_connect();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Wi-Fi connect: %s", esp_err_to_name(err));
        esp_timer_start_once(retry_timer, 2000000);
    }
}

static void station_event(void *arg, esp_event_base_t event, int32_t id, void *payload)
{
    if (event == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        connect_station(NULL);
    } else if (event == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *info = payload;
        ESP_LOGW(TAG, "Wi-Fi disconnected (reason %u), retrying in %u s", info->reason, retry_seconds);
        xEventGroupClearBits(network, 1);
        esp_timer_stop(retry_timer);
        esp_timer_start_once(retry_timer, retry_seconds * 1000000ULL);
        if (retry_seconds < 16) retry_seconds *= 2;
    } else if (event == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *info = payload;
        ESP_LOGI(TAG, "Station IP " IPSTR, IP2STR(&info->ip_info.ip));
        retry_seconds = 1;
        xEventGroupSetBits(network, 1);
    }
}

void app_main(void)
{
    uint32_t flash_size = 0;
    ESP_ERROR_CHECK(esp_flash_get_physical_size(NULL, &flash_size));
    ESP_LOGI(TAG, "CPU %d MHz, flash %" PRIu32 ", PSRAM %u, free internal %u",
             CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ, flash_size, (unsigned)esp_psram_get_size(),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    ESP_ERROR_CHECK(nvs_flash_init());
    relay_worker_start();
    if (!ANTENNA_PROVISIONED) {
        ESP_LOGW(TAG, "Device is unprovisioned; build with a local provisioning file");
        return;
    }
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    ESP_ERROR_CHECK(esp_netif_create_default_wifi_sta() ? ESP_OK : ESP_ERR_NO_MEM);
    network = xEventGroupCreate();
    assert(network);
    esp_timer_create_args_t timer = {.callback = connect_station, .name = "wifi_retry"};
    ESP_ERROR_CHECK(esp_timer_create(&timer, &retry_timer));
    atomic_store(&wifi_start_ms,(unsigned)(esp_timer_get_time()/1000));
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, station_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, station_event, NULL));
    wifi_config_t cfg = {0};
    memcpy(cfg.sta.ssid, ANTENNA_SSID, sizeof(ANTENNA_SSID) - 1);
    memcpy(cfg.sta.password, ANTENNA_PASSWORD, sizeof(ANTENNA_PASSWORD) - 1);
    cfg.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
    cfg.sta.pmf_cfg.capable = true;
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &cfg));
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
    xEventGroupWaitBits(network, 1, pdFALSE, pdTRUE, portMAX_DELAY);
    esp_sntp_config_t time_config = ESP_NETIF_SNTP_DEFAULT_CONFIG_MULTIPLE(3,
        ESP_SNTP_SERVER_LIST(ANTENNA_NTP_SERVER, "time.cloudflare.com", "ntp.aliyun.com"));
    ESP_ERROR_CHECK(esp_netif_sntp_init(&time_config));
    while (esp_netif_sntp_sync_wait(pdMS_TO_TICKS(15000)) != ESP_OK) {
        ESP_LOGW(TAG, "Waiting for network time before starting TLS");
    }
    ESP_LOGI(TAG, "Clock synchronized by SNTP, Unix time %" PRId64, (int64_t)time(NULL));
    relay_transport_start();
}
