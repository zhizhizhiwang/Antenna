#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#define MODULE_ID_CAP 96
#define MODULE_MAX_BYTES (1024U * 1024U)

typedef struct {
    char deployment[MODULE_ID_CAP], artifact[MODULE_ID_CAP], sha256[65];
    uint32_t size, inventory_mask;
    bool quarantined;
} module_slot_t;

typedef struct {
    uint32_t generation;
    bool disabled;
    int8_t current;
    char stopped_job[MODULE_ID_CAP], stopped_request[MODULE_ID_CAP];
    module_slot_t slots[2];
} module_catalog_t;

esp_err_t module_store_init(void);
const module_catalog_t *module_catalog(void);
int module_current(void);
int module_other_healthy(int except);
esp_err_t module_store_confirm(const module_slot_t *info, const uint8_t *data);
esp_err_t module_store_read(int slot, uint8_t **out);
esp_err_t module_store_activate(int slot, const char *deployment);
esp_err_t module_store_disable(void);
esp_err_t module_store_stopped(const char *job,const char *request);
esp_err_t module_store_quarantine(const char *deployment);
esp_err_t module_meta_set(const char *key, const void *data, size_t size);
esp_err_t module_meta_get(const char *key, void *data, size_t size);
bool module_digest(const void *data, size_t len, char out[65]);
