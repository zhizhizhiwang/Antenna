#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ANTENNA_ABI_VERSION 2
enum { ANTENNA_CHANNEL_OPEN = 1, ANTENNA_CHANNEL_DATA, ANTENNA_CHANNEL_CLOSE };

typedef struct {
    const uint8_t *data;
    size_t size;
} antenna_buffer_t;

/* All callbacks run serially on the board's application worker. Set optional
 * callbacks to NULL. Borrowed arguments and buffers expire on return.
 * tick receives the wrapping board uptime in milliseconds. */
typedef struct {
    uint32_t abi_version;
    uint32_t struct_size;
    const char *manifest_json;
    int (*invoke)(const char *operation, const antenna_buffer_t *inputs, size_t input_count);
    void (*tick)(uint32_t now_ms);
    int (*channel)(const char *name, int action, const uint8_t *data, size_t len);
    /* Stop/join native tasks and timers, drain DMA and release every driver.
     * A nonzero result requests base-firmware recovery without unloading code. */
    int (*stop)(void);
} antenna_module_t;

/* Register once during app_main. The host copies the table. Keep the module's
 * state live until stop returns. Zero is success for int APIs unless specified. */
int antenna_register(const antenna_module_t *module);
/* Request clean completion. The host observes this after the callback returns.
 * Call only from app_main after registration, or an Antenna callback. */
int antenna_finish(void);
int antenna_log(const char *line);
/* The original JSON object is borrowed for the invocation's duration.
 * The integer accessor covers common control parameters without a parser. */
const char *antenna_arguments_json(void);
int antenna_arg_i32(const char *field, int32_t *value);
/* Publish the call's JSON value, optional binary output, or error. The host
 * copies data immediately. Each invocation can publish one binary object. */
int antenna_return_json(const char *json);
int antenna_output(const char *media_type, const void *data, size_t size);
int antenna_fail(const char *message);
int antenna_emit(const char *name, const char *json);
int antenna_channel_send(const char *name, const uint8_t *data, size_t size);

#ifdef __cplusplus
}
#endif
