/* The firmware link retains these native implementations. The published SDK uses
 * the same list to diagnose unresolved imports before uploading an artifact. */
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "antenna_host.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/ledc.h"
#include "driver/rmt_encoder.h"
#include "driver/rmt_tx.h"
#include "driver/spi_master.h"
#include "esp_elf.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "soc/gpio_struct.h"
#include "usb/usb_host.h"

extern int64_t __divdi3(int64_t, int64_t);
extern uint64_t __udivdi3(uint64_t, uint64_t);
extern int64_t __moddi3(int64_t, int64_t);
extern uint64_t __umoddi3(uint64_t, uint64_t);

static int module_vprintf(const char *format, va_list args)
{
    char line[256];
    va_list copy;
    va_copy(copy, args);
    int length = vsnprintf(line, sizeof line, format, copy);
    va_end(copy);
    if (length >= 0) antenna_log(line);
    return vprintf(format, args);
}

static int module_printf(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    int written = module_vprintf(format, args);
    va_end(args);
    return written;
}

static int module_puts(const char *line)
{
    antenna_log(line);
    return puts(line);
}

static int module_putchar(int c)
{
    const char text[] = {(char)c, '\0'};
    antenna_log(text);
    return putchar(c);
}

const struct esp_elfsym antenna_native_symbols[] = {
#define ANTENNA_EXPORT(name) ESP_ELFSYM_EXPORT(name),
#define ANTENNA_EXPORT_ALIAS(name, implementation) ESP_ELFSYM_EXPORT_NAMED(#name, implementation),
#include "../../sdk/exports.def"
#undef ANTENNA_EXPORT
#undef ANTENNA_EXPORT_ALIAS
    ESP_ELFSYM_END
};
