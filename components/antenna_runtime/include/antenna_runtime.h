#pragma once

#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>
#include "antenna_host.h"

/* The board's application worker owns all calls, including tick while offline.
 * Hooks copy data before returning and must finish in bounded time. */
typedef struct {
    int (*event)(const char *name, const char *payload_json);
    int (*channel_send)(const char *name, const uint8_t *data, size_t len);
    void (*phase)(const char *phase);
    void (*guard_fault)(void);
    void (*log)(const char *line);
    void (*quiesce)(void);
    void (*module_owns_led)(bool owned);
} antenna_runtime_hooks_t;

typedef struct {
    char *value_json;
    uint8_t *output_data;
    size_t output_size;
    char output_media_type[96];
    char error[128];
} antenna_reply_t;

int antenna_runtime_init(const antenna_runtime_hooks_t *hooks);
int antenna_runtime_deploy(const uint8_t *elf, size_t length, char *error, size_t error_cap);
int antenna_runtime_stop(char *error, size_t error_cap);
bool antenna_runtime_completed(void);
bool antenna_runtime_healthy(void);
void antenna_runtime_text_range(uintptr_t *base, size_t *size);
uint32_t antenna_uptime_ms(void);
const char *antenna_runtime_manifest(void);
int antenna_runtime_invoke(const char *operation, const char *arguments_json,
                          const antenna_buffer_t *inputs, size_t input_count, antenna_reply_t *reply);
void antenna_runtime_reply_free(antenna_reply_t *reply);
void antenna_runtime_tick(void);
int antenna_runtime_channel(const char *name, int action, const uint8_t *data, size_t len);
typedef struct {
    size_t max_frame_bytes;
    bool receive, send, drop_oldest;
} antenna_channel_policy_t;
bool antenna_runtime_channel_policy(const char *name, antenna_channel_policy_t *policy);
