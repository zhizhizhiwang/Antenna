#include "antenna_host.h"
#include "antenna_rgb_timing.h"
#include <stdio.h>
#include "driver/gpio.h"
#include "driver/rmt_tx.h"
#include "esp_timer.h"

#define NO_ARGS "{\"type\":\"object\",\"properties\":{},\"additionalProperties\":false}"
#define BYTE_FIELD "{\"type\":\"integer\",\"minimum\":0,\"maximum\":255}"
#define OBJ_RESULT "{\"type\":\"object\"}"

static const char capabilities[] =
    "{\"operations\":["
    "{\"name\":\"sample_once\",\"description\":\"Read the physical BOOT button and module state\","
    "\"input_schema\":" NO_ARGS ",\"output_schema\":" OBJ_RESULT "},"
    "{\"name\":\"set_period\",\"description\":\"Set the BOOT telemetry interval in milliseconds\","
    "\"input_schema\":{\"type\":\"object\",\"properties\":{\"period_ms\":{\"type\":\"integer\","
    "\"minimum\":100,\"maximum\":60000}},\"required\":[\"period_ms\"],\"additionalProperties\":false},"
    "\"output_schema\":" OBJ_RESULT "},"
    "{\"name\":\"set_rgb\",\"description\":\"Set the onboard RGB LED\","
    "\"input_schema\":{\"type\":\"object\",\"properties\":{\"red\":" BYTE_FIELD ",\"green\":" BYTE_FIELD
    ",\"blue\":" BYTE_FIELD "},\"required\":[\"red\",\"green\",\"blue\"],\"additionalProperties\":false},"
    "\"output_schema\":" OBJ_RESULT "},"
    "{\"name\":\"echo_blob\",\"description\":\"Return the first binary input unchanged\","
    "\"input_schema\":" NO_ARGS ",\"output_schema\":" OBJ_RESULT "}"
#ifdef ANTENNA_INVERT_COLOR
    ",{\"name\":\"invert_color\",\"description\":\"Invert each channel of the current LED color\","
    "\"input_schema\":" NO_ARGS ",\"output_schema\":" OBJ_RESULT "}"
#endif
    "],\"channels\":[{\"name\":\"board_io\",\"direction\":\"duplex\",\"format\":\"application/octet-stream\","
    "\"max_frame_bytes\":5,\"overflow\":\"drop_oldest\"}]}";

static uint8_t rgb[3];
static uint32_t period_ms = 250;
static uint32_t last_sample, changed_at;
static int channel_open, stable_button, raw_button, pending_event;

static int same_name(const char *a, const char *b)
{
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

/* The ESP32-S3-DevKitC-1 v1.1 carries one addressable RGB LED on GPIO38. */
static rmt_channel_handle_t led_channel;
static rmt_encoder_handle_t encoder;
static rmt_symbol_word_t symbols[25];

static int configure_button(void)
{
    const gpio_config_t button = {
        .pin_bit_mask = 1ULL << GPIO_NUM_0,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    return gpio_config(&button);
}

static int button_pressed(void)
{
    return gpio_get_level(GPIO_NUM_0) == 0;
}

static uint32_t uptime_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

static int led_init(void)
{
    const rmt_tx_channel_config_t tx = {
        .gpio_num = GPIO_NUM_38, .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = 20000000, .mem_block_symbols = 48, .trans_queue_depth = 1,
    };
    const rmt_copy_encoder_config_t copy = {};
    int err = rmt_new_tx_channel(&tx, &led_channel);
    if (err != ESP_OK) return err;
    err = rmt_new_copy_encoder(&copy, &encoder);
    if (err == ESP_OK) err = rmt_enable(led_channel);
    if (err != ESP_OK) {
        if (encoder) rmt_del_encoder(encoder);
        rmt_del_channel(led_channel);
        encoder = NULL;
        led_channel = NULL;
    }
    return err;
}

static int write_rgb(uint8_t red, uint8_t green, uint8_t blue)
{
    int err = led_channel ? ESP_OK : led_init();
    if (err != ESP_OK) return err;
    err = rmt_tx_wait_all_done(led_channel, 100);
    if (err != ESP_OK) return err;

    antenna_rgb_symbols(symbols, red, green, blue);
    const rmt_transmit_config_t transmit = {0};
    err = rmt_transmit(led_channel, encoder, symbols, sizeof symbols, &transmit);
    return err == ESP_OK ? rmt_tx_wait_all_done(led_channel, 100) : err;
}

static int color(uint8_t red, uint8_t green, uint8_t blue)
{
    int rc = write_rgb(red, green, blue);
    if (!rc) {
        rgb[0] = red;
        rgb[1] = green;
        rgb[2] = blue;
    }
    return rc;
}

static int report(void)
{
    char json[200];
    snprintf(json, sizeof json,
        "{\"pressed\":%s,\"uptime_ms\":%lu,\"effective_period_ms\":%lu,\"red\":%u,\"green\":%u,\"blue\":%u}",
        button_pressed() ? "true" : "false", (unsigned long)uptime_ms(),
        (unsigned long)period_ms, (unsigned)rgb[0], (unsigned)rgb[1], (unsigned)rgb[2]);
    return antenna_return_json(json);
}

static int invoke(const char *name, const antenna_buffer_t *inputs, size_t count)
{
    if (same_name(name, "sample_once")) return report();
    if (same_name(name, "set_period")) {
        int32_t value;
        if (antenna_arg_i32("period_ms", &value) || value < 100 || value > 60000) {
            return antenna_fail("period_ms must be an integer between 100 and 60000");
        }
        period_ms = (uint32_t)value;
        return report();
    }
    if (same_name(name, "set_rgb")) {
        int32_t r, g, b;
        if (antenna_arg_i32("red", &r) || antenna_arg_i32("green", &g) || antenna_arg_i32("blue", &b) ||
            r < 0 || r > 255 || g < 0 || g > 255 || b < 0 || b > 255) return antenna_fail("Expected RGB bytes");
        if (color((uint8_t)r, (uint8_t)g, (uint8_t)b)) return antenna_fail("RGB output failed");
        return report();
    }
    if (same_name(name, "echo_blob")) {
        if (count != 1) return antenna_fail("Pass exactly one input_id");
        if (antenna_output("application/octet-stream", inputs[0].data, inputs[0].size)) {
            return antenna_fail("Could not copy binary output");
        }
        char json[64];
        snprintf(json, sizeof json, "{\"size_bytes\":%lu}", (unsigned long)inputs[0].size);
        return antenna_return_json(json);
    }
#ifdef ANTENNA_INVERT_COLOR
    if (same_name(name, "invert_color")) {
        if (color(255 - rgb[0], 255 - rgb[1], 255 - rgb[2])) return antenna_fail("RGB output failed");
        return report();
    }
#endif
    return antenna_fail("Unknown operation");
}

static void tick(uint32_t now)
{
    int pressed = button_pressed();
    if (pressed != raw_button) {
        raw_button = pressed;
        changed_at = now;
    }
    if (pressed != stable_button && now - changed_at >= 40) {
        stable_button = pressed;
        if (pressed) pending_event = 1;
    }
    if (pending_event && antenna_emit("button_pressed", "{\"pressed\":true}") == 0) pending_event = 0;
    if (channel_open && now - last_sample >= period_ms) {
        uint8_t frame[] = {(uint8_t)(now >> 24), (uint8_t)(now >> 16), (uint8_t)(now >> 8),
                           (uint8_t)now, (uint8_t)stable_button};
        antenna_channel_send("board_io", frame, sizeof frame);
        last_sample = now;
    }
}

static int channel(const char *name, int action, const uint8_t *data, size_t len)
{
    if (!same_name(name, "board_io")) return -1;
    if (action == ANTENNA_CHANNEL_OPEN) {
        channel_open = 1;
        last_sample = uptime_ms() - period_ms;
        return 0;
    }
    if (action == ANTENNA_CHANNEL_CLOSE) {
        channel_open = 0;
        return 0;
    }
    if (action == ANTENNA_CHANNEL_DATA && channel_open && len == 3) return color(data[0], data[1], data[2]);
    return -1;
}

static int stop(void)
{
    channel_open = 0;
    if (led_channel) {
        int rc = write_rgb(0, 0, 0);
        if (!rc) rc = rmt_disable(led_channel);
        if (!rc) rc = rmt_del_encoder(encoder);
        if (!rc) rc = rmt_del_channel(led_channel);
        if (rc) return rc;
        encoder = NULL;
        led_channel = NULL;
    }
    return 0;
}

int app_main(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    const antenna_module_t app = {
        .abi_version = ANTENNA_ABI_VERSION, .struct_size = sizeof(antenna_module_t),
        .manifest_json = capabilities, .invoke = invoke, .tick = tick, .channel = channel, .stop = stop,
    };
    int rc = antenna_register(&app);
    if (!rc) rc = configure_button();
    if (!rc) stable_button = raw_button = button_pressed();
    return rc;
}
