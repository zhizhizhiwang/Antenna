#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_websocket_client.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "private_provision.h"
#if ANTENNA_PUBLIC_CA_BUNDLE
#ifndef CONFIG_MBEDTLS_SSL_PROTO_TLS1_3
#error "The production Relay requires TLS 1.3; regenerate the build sdkconfig from sdkconfig.defaults"
#endif
#include "esp_crt_bundle.h"
#endif
#include "relay_transport.h"

#define MAX_MESSAGE 32768
typedef struct {
    uint8_t *data;
    size_t length;
    unsigned generation;
    bool binary;
} packet_t;

static esp_websocket_client_handle_t client;
static QueueHandle_t inbox;
static atomic_uint generation;
static atomic_bool connected, reset_needed;
static atomic_uint first_connect_ms;
static unsigned worker_generation;
static bool worker_online;

uint32_t relay_first_connect_uptime_ms(void) { return atomic_load(&first_connect_ms); }

/* Only the WSS event task touches this RFC 6455 message assembler. */
static packet_t partial;
static size_t frame_base;

static void clear_partial(void)
{
    free(partial.data);
    partial = (packet_t){0};
    frame_base = 0;
}

void relay_disconnect(void)
{
    atomic_store(&reset_needed, true);
}

static void receive_data(const esp_websocket_event_data_t *e)
{
    if (e->op_code >= 8 || atomic_load(&reset_needed)) return;
    if (e->payload_len < 0 || e->payload_offset < 0 || e->data_len < 0 ||
        e->data_len > e->payload_len - e->payload_offset) goto malformed;
    if (e->payload_offset == 0) {
        if (e->op_code == 1 || e->op_code == 2) {
            if (partial.data) goto malformed;
            partial.binary = e->op_code == 2;
            partial.generation = atomic_load(&generation);
        } else if (e->op_code != 0 || !partial.data) {
            goto malformed;
        }
        frame_base = partial.length;
        if ((size_t)e->payload_len > MAX_MESSAGE - frame_base) goto malformed;
        uint8_t *more = heap_caps_realloc(partial.data, frame_base + e->payload_len + 1,
                                         MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!more) goto malformed;
        partial.data = more;
    }
    if (!partial.data || partial.length != frame_base + e->payload_offset) goto malformed;
    if (e->data_len) memcpy(partial.data + partial.length, e->data_ptr, e->data_len);
    partial.length += e->data_len;
    if (e->fin && e->payload_offset + e->data_len == e->payload_len) {
        partial.data[partial.length] = 0;
        if (xQueueSend(inbox, &partial, 0) != pdTRUE) goto malformed;
        partial = (packet_t){0};
    }
    return;
malformed:
    clear_partial();
    relay_disconnect();
}

static void ws_event(void *unused, esp_event_base_t base, int32_t event, void *payload)
{
    if (event == WEBSOCKET_EVENT_CONNECTED || event == WEBSOCKET_EVENT_DISCONNECTED ||
        event == WEBSOCKET_EVENT_CLOSED) {
        clear_partial();
        if (event == WEBSOCKET_EVENT_CONNECTED && !atomic_load(&first_connect_ms)) {
            atomic_store(&first_connect_ms,(unsigned)(esp_timer_get_time()/1000));
        }
        atomic_store(&connected, event == WEBSOCKET_EVENT_CONNECTED);
        atomic_fetch_add(&generation, 1);
        ESP_LOGI("wss", "%s", event == WEBSOCKET_EVENT_CONNECTED ? "Connected" : "Disconnected");
    } else if (event == WEBSOCKET_EVENT_DATA) {
        receive_data(payload);
    }
}

bool relay_send(bool binary, const void *data, size_t len)
{
    if (!worker_online || !atomic_load(&connected) ||
        atomic_load(&generation) != worker_generation || atomic_load(&reset_needed)) return false;
    int written = binary ? esp_websocket_client_send_bin(client, data, len, pdMS_TO_TICKS(1000))
                         : esp_websocket_client_send_text(client, data, len, pdMS_TO_TICKS(1000));
    if (written != (int)len) relay_disconnect();
    return written == (int)len;
}

static void worker(void *ready)
{
    device_protocol_init();
    xSemaphoreGive((SemaphoreHandle_t)ready);
    for (;;) {
        if (atomic_exchange(&reset_needed, false)) {
            esp_websocket_client_stop(client);
            atomic_store(&connected, false);
            atomic_fetch_add(&generation, 1);
            esp_websocket_client_start(client);
        }
        unsigned current = atomic_load(&generation);
        if (current != worker_generation) {
            if (worker_online) device_protocol_offline();
            worker_generation = current;
            worker_online = atomic_load(&connected);
            if (worker_online) device_protocol_online();
        }
        packet_t p;
        if (xQueueReceive(inbox, &p, pdMS_TO_TICKS(10)) == pdTRUE) {
            if (worker_online && p.generation == worker_generation && p.generation == atomic_load(&generation))
                device_protocol_receive(p.binary, p.data, p.length);
            free(p.data);
        }
        device_protocol_tick();
    }
}

void relay_worker_start(void)
{
    static StaticSemaphore_t startup;
    SemaphoreHandle_t ready=xSemaphoreCreateBinaryStatic(&startup);
    inbox = xQueueCreate(32, sizeof(packet_t));
    assert(inbox && ready);
    BaseType_t started = xTaskCreatePinnedToCore(worker, "antenna-app", 16384, ready, 5, NULL, 1);
    assert(started == pdPASS);
    xSemaphoreTake(ready,portMAX_DELAY);
}

void relay_transport_start(void)
{
    static const char headers[] = "Authorization: Bearer " ANTENNA_DEVICE_TOKEN "\r\n";
    esp_websocket_client_config_t config = {
        .uri = ANTENNA_RELAY_URL, .headers = headers,
#if ANTENNA_PUBLIC_CA_BUNDLE
        .crt_bundle_attach = esp_crt_bundle_attach,
#else
        .cert_pem = ANTENNA_CA_PEM,
#endif
        .buffer_size = 4096, .task_stack = 8192, .reconnect_timeout_ms = 2000,
        .network_timeout_ms = 5000, .enable_close_reconnect = true,
        .ping_interval_sec = 15, .pingpong_timeout_sec = 30,
    };
    client = esp_websocket_client_init(&config);
    assert(client);
    ESP_ERROR_CHECK(esp_websocket_register_events(client, WEBSOCKET_EVENT_ANY, ws_event, NULL));
    ESP_ERROR_CHECK(esp_websocket_client_start(client));
}
