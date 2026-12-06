#pragma once
#include "cJSON.h"
#include <stdbool.h>
#include <stdint.h>

void inventory_init(void);
uint32_t inventory_revision(void);
uint32_t inventory_mask(void);
cJSON *inventory_supported_ids(void);
cJSON *inventory_peripherals(void);
bool inventory_apply(const cJSON *revision, const cJSON *ids, const char **error);
