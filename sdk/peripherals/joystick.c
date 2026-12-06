/* Passive two-axis joystick, powered only while its controls are sampled. */
#include <stdio.h>
#include <string.h>
#include "antenna_host.h"
#include "driver/gpio.h"
#include "esp_adc/adc_oneshot.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const gpio_num_t RAIL = GPIO_NUM_17, SWITCH = GPIO_NUM_15;
enum { SETTLE_MS = 5 };
/* ESP32-S3 GPIO6 is ADC1_CH5 and GPIO7 is ADC1_CH6. */
static adc_oneshot_unit_handle_t adc;

static esp_err_t power_off(void)
{
    /* Remove the switch pull-up before lowering VCC to avoid feeding the
     * unpowered board through its switch circuitry. Always attempt both. */
    esp_err_t switch_err = gpio_set_pull_mode(SWITCH, GPIO_FLOATING);
    esp_err_t rail_err = gpio_set_level(RAIL, 0);
    return rail_err ? rail_err : switch_err;
}

static int stop(void)
{
    esp_err_t err = power_off();
    if (adc) {
        esp_err_t released = adc_oneshot_del_unit(adc);
        if (released) return released;
        adc = NULL;
    }
    return err;
}

static int invoke(const char *name, const antenna_buffer_t *inputs, size_t count)
{
    (void)inputs;
    if (strcmp(name, "read_joystick") || count) return antenna_fail("Expected read_joystick with no inputs");
    int x = 0, y = 0, pressed = 0;
    esp_err_t err = gpio_set_level(RAIL, 1);
    if (!err) err = gpio_set_pull_mode(SWITCH, GPIO_PULLUP_ONLY);
    if (!err) {
        vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));
        err = adc_oneshot_read(adc, ADC_CHANNEL_5, &x);
    }
    if (!err) err = adc_oneshot_read(adc, ADC_CHANNEL_6, &y);
    if (!err) pressed = gpio_get_level(SWITCH) == 0;
    if (power_off()) return antenna_fail("Could not turn off joystick supply or switch pull-up");
    if (err) return antenna_fail("Joystick power or ADC sampling failed");
    char json[80];
    snprintf(json, sizeof json, "{\"x_raw\":%d,\"y_raw\":%d,\"pressed\":%s}", x, y, pressed ? "true" : "false");
    return antenna_return_json(json);
}

int app_main(int argc, char **argv)
{
    (void)argc; (void)argv;
    static const char manifest[] = "{\"operations\":[{\"name\":\"read_joystick\","
        "\"description\":\"Briefly power the joystick and read raw X, raw Y and active-low switch\","
        "\"input_schema\":{\"type\":\"object\",\"additionalProperties\":false},"
        "\"output_schema\":{\"type\":\"object\",\"properties\":{"
        "\"x_raw\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":4095},"
        "\"y_raw\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":4095},\"pressed\":{\"type\":\"boolean\"}},"
        "\"required\":[\"x_raw\",\"y_raw\",\"pressed\"]}}],\"channels\":[]}";
    const antenna_module_t module = {.abi_version = ANTENNA_ABI_VERSION, .struct_size = sizeof module,
        .manifest_json = manifest, .invoke = invoke, .stop = stop};
    int err = antenna_register(&module);
    if (err) return err;
    const gpio_config_t rail = {.pin_bit_mask = 1ULL << RAIL, .mode = GPIO_MODE_OUTPUT};
    const gpio_config_t sw = {.pin_bit_mask = 1ULL << SWITCH, .mode = GPIO_MODE_INPUT};
    const adc_oneshot_unit_init_cfg_t unit = {.unit_id = ADC_UNIT_1};
    const adc_oneshot_chan_cfg_t channel = {.atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_12};
    err = gpio_set_level(RAIL, 0);
    if (!err) err = gpio_config(&rail);
    if (!err) err = gpio_config(&sw);
    if (!err) err = adc_oneshot_new_unit(&unit, &adc);
    if (!err) err = adc_oneshot_config_channel(adc, ADC_CHANNEL_5, &channel);
    if (!err) err = adc_oneshot_config_channel(adc, ADC_CHANNEL_6, &channel);
    return err;
}
