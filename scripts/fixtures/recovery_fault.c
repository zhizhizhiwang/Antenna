#include "antenna_host.h"
#include "esp_timer.h"
#include <stdio.h>
#include <string.h>

static uint32_t started_ms;
/* A deliberate processor trap is reachable only through the named operation;
 * booting and ticking this test module are harmless. Keep its PC identifiable. */
__attribute__((noinline, noclone)) static void recovery_trap_site(void)
{
    __builtin_trap();
}

static int invoke(const char *operation, const antenna_buffer_t *inputs, size_t count)
{
    (void)inputs;
    (void)count;
    if (strcmp(operation, "startup_time") == 0) {
        char value[80];
        snprintf(value, sizeof(value), "{\"started_ms\":%lu,\"now_ms\":%lu}",
                 (unsigned long)started_ms, (unsigned long)(esp_timer_get_time() / 1000));
        return antenna_return_json(value);
    }
    if (strcmp(operation, "trigger_test_fault") == 0) {
        antenna_log("recovery fixture entering deliberate trap");
        recovery_trap_site();
    }
    if (strcmp(operation, "finish_with_output") == 0) {
        static uint8_t payload[12288];
        for (size_t i = 0; i < sizeof(payload); i++) payload[i] = (uint8_t)(i * 13 + 7);
        if (antenna_output("application/octet-stream", payload, sizeof(payload))) return -1;
        if (antenna_return_json("{\"bytes\":12288}")) return -1;
        return antenna_finish();
    }
    return antenna_fail("Unknown recovery fixture operation");
}

int app_main(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    started_ms = (uint32_t)(esp_timer_get_time() / 1000);
    const antenna_module_t app = {
        .abi_version = ANTENNA_ABI_VERSION,
        .struct_size = sizeof(app),
        .manifest_json = "{\"operations\":[{\"name\":\"finish_with_output\","
            "\"input_schema\":{\"type\":\"object\"},\"output_schema\":{\"type\":\"object\"}},"
            "{\"name\":\"startup_time\",\"input_schema\":{\"type\":\"object\"},"
            "\"output_schema\":{\"type\":\"object\"}},"
            "{\"name\":\"trigger_test_fault\",\"input_schema\":{\"type\":\"object\"},"
            "\"output_schema\":{\"type\":\"object\"}}],\"channels\":[]}",
        .invoke = invoke,
    };
    return antenna_register(&app);
}
