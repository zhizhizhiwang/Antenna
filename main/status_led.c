#include "status_led.h"
#include "antenna_rgb_timing.h"
#include "driver/rmt_tx.h"
#include "esp_log.h"
#include "esp_timer.h"

#define STATUS_BRIGHTNESS 8
#define BLINK_HALF_PERIOD_US 250000

static bool module_owns_led;
static bool elf_pending;
static bool yellow_on;
static int64_t next_edge;

/* The LED latches the frame. Give the channel and encoder back immediately
 * so the native module can configure GPIO38 and any available RMT channel. */
static void show(uint8_t red, uint8_t green, uint8_t blue)
{
    const rmt_tx_channel_config_t tx = {
        .gpio_num = GPIO_NUM_38, .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = 20000000, .mem_block_symbols = 48, .trans_queue_depth = 1,
    };
    const rmt_copy_encoder_config_t copy = {};
    const rmt_transmit_config_t transmit = {};
    rmt_channel_handle_t channel = NULL;
    rmt_encoder_handle_t encoder = NULL;
    rmt_symbol_word_t symbols[25];
    antenna_rgb_symbols(symbols, red, green, blue);
    esp_err_t err = rmt_new_tx_channel(&tx, &channel);
    if (err == ESP_OK) err = rmt_new_copy_encoder(&copy, &encoder);
    if (err == ESP_OK) err = rmt_enable(channel);
    if (err == ESP_OK) {
        err = rmt_transmit(channel, encoder, symbols, sizeof symbols, &transmit);
        if (err == ESP_OK) err = rmt_tx_wait_all_done(channel, 100);
        ESP_ERROR_CHECK(rmt_disable(channel));
    }
    if (encoder) ESP_ERROR_CHECK(rmt_del_encoder(encoder));
    if (channel) ESP_ERROR_CHECK(rmt_del_channel(channel));
    if (err != ESP_OK) ESP_LOGW("status_led", "Could not write status frame: %s", esp_err_to_name(err));
}

static void show_base_state(void)
{
    yellow_on = elf_pending;
    next_edge = esp_timer_get_time() + BLINK_HALF_PERIOD_US;
    show(STATUS_BRIGHTNESS, STATUS_BRIGHTNESS, elf_pending ? 0 : STATUS_BRIGHTNESS);
}

void status_led_module_ownership(bool owned)
{
    module_owns_led = owned;
    if (owned) show(0, STATUS_BRIGHTNESS, 0);
    else show_base_state();
}

void status_led_elf_pending(bool pending)
{
    if (elf_pending == pending) return;
    elf_pending = pending;
    if (!module_owns_led) show_base_state();
}

void status_led_tick(void)
{
    if (module_owns_led || !elf_pending) return;
    int64_t now = esp_timer_get_time();
    if (now < next_edge) return;
    next_edge = now + BLINK_HALF_PERIOD_US;
    yellow_on = !yellow_on;
    uint8_t level = yellow_on ? STATUS_BRIGHTNESS : 0;
    show(level, level, 0);
}
