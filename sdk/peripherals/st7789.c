#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include "antenna_host.h"
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

enum { WIDTH = 240, HEIGHT = 320, STRIP_ROWS = 8 };
static const gpio_num_t DC = GPIO_NUM_4, RESET = GPIO_NUM_5;
static spi_device_handle_t panel;
static uint8_t *strip;
static bool bus_owned;

static esp_err_t transfer(bool data, const uint8_t *bytes, size_t length)
{
    esp_err_t err = gpio_set_level(DC, data);
    if (err != ESP_OK) return err;
    spi_transaction_t t = {.length = length * 8};
    if (length <= sizeof t.tx_data) {
        t.flags = SPI_TRANS_USE_TXDATA;
        memcpy(t.tx_data, bytes, length);
    } else {
        t.tx_buffer = bytes;
    }
    return spi_device_polling_transmit(panel, &t);
}

static esp_err_t command(uint8_t opcode, const uint8_t *args, size_t size)
{
    esp_err_t err = transfer(false, &opcode, 1);
    return err == ESP_OK && size ? transfer(true, args, size) : err;
}

static int stop(void)
{
    if (panel && spi_bus_remove_device(panel) != ESP_OK) return -1;
    panel = NULL;
    if (bus_owned && spi_bus_free(SPI2_HOST) != ESP_OK) return -1;
    bus_owned = false;
    heap_caps_free(strip);
    strip = NULL;
    gpio_reset_pin(DC);
    gpio_reset_pin(RESET);
    return 0;
}

static esp_err_t start_panel(void)
{
    const gpio_config_t pins = {
        .pin_bit_mask = (1ULL << DC) | (1ULL << RESET), .mode = GPIO_MODE_OUTPUT
    };
    const spi_bus_config_t bus = {
        .mosi_io_num = 11, .miso_io_num = -1, .sclk_io_num = 12,
        .quadwp_io_num = -1, .quadhd_io_num = -1, .max_transfer_sz = WIDTH * STRIP_ROWS * 2
    };
    const spi_device_interface_config_t device = {
        .clock_speed_hz = 10000000, .mode = 0, .spics_io_num = 10, .queue_size = 1
    };
    esp_err_t err = gpio_config(&pins);
    if (err != ESP_OK) return err;
    err = spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO);
    if (err != ESP_OK) return err;
    bus_owned = true;
    err = spi_bus_add_device(SPI2_HOST, &device, &panel);
    if (err != ESP_OK) return err;
    strip = heap_caps_malloc(WIDTH * STRIP_ROWS * 2, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    if (!strip) return ESP_ERR_NO_MEM;
    gpio_set_level(RESET, 0);
    vTaskDelay(pdMS_TO_TICKS(20));
    gpio_set_level(RESET, 1);
    vTaskDelay(pdMS_TO_TICKS(120));
    err = command(0x11, NULL, 0); /* Sleep out */
    if (err != ESP_OK) return err;
    vTaskDelay(pdMS_TO_TICKS(120));
    const uint8_t rgb565 = 0x55, portrait = 0;
    err = command(0x3a, &rgb565, 1);
    if (err == ESP_OK) err = command(0x36, &portrait, 1);
    if (err == ESP_OK) err = command(0x21, NULL, 0); /* Inversion for IPS glass */
    if (err == ESP_OK) err = command(0x29, NULL, 0); /* Display on */
    return err;
}

static int draw(const char *operation, const antenna_buffer_t *inputs, size_t count)
{
    (void)inputs;
    if (strcmp(operation, "draw_test_pattern") || count) return antenna_fail("Expected draw_test_pattern");
    const uint8_t cols[] = {0, 0, 0, WIDTH - 1};
    const uint8_t rows[] = {0, 0, (HEIGHT - 1) >> 8, (HEIGHT - 1) & 255};
    esp_err_t err = command(0x2a, cols, sizeof cols);
    if (err == ESP_OK) err = command(0x2b, rows, sizeof rows);
    if (err == ESP_OK) err = command(0x2c, NULL, 0);
    const uint16_t bars[] = {0xf800, 0x07e0, 0x001f};
    for (int y = 0; y < HEIGHT && err == ESP_OK; y += STRIP_ROWS) {
        for (int row = 0; row < STRIP_ROWS; ++row) {
            for (int x = 0; x < WIDTH; ++x) {
                uint16_t p = x < 24 && y + row < 24 ? 0xffff : bars[x / (WIDTH / 3)];
                size_t offset = (row * WIDTH + x) * 2;
                strip[offset] = p >> 8;
                strip[offset + 1] = p;
            }
        }
        err = transfer(true, strip, WIDTH * STRIP_ROWS * 2);
    }
    if (err != ESP_OK) return antenna_fail("SPI write failed");
    return antenna_return_json("{\"width\":240,\"height\":320,\"bytes_written\":153600}");
}

int app_main(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    static const char manifest[] =
        "{\"operations\":[{\"name\":\"draw_test_pattern\",\"description\":\"Write RGB bars and an orientation mark\","
        "\"input_schema\":{\"type\":\"object\",\"additionalProperties\":false},"
        "\"output_schema\":{\"type\":\"object\"}}],\"channels\":[]}";
    const antenna_module_t module = {
        .abi_version = ANTENNA_ABI_VERSION, .struct_size = sizeof module, .manifest_json = manifest,
        .invoke = draw, .stop = stop
    };
    int rc = start_panel();
    if (!rc) rc = antenna_register(&module);
    if (rc) stop();
    return rc;
}
