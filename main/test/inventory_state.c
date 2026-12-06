#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "inventory.h"
#include "module_store.h"

// Mirror the eight bytes stored by the released firmware.
static uint32_t nvs[2] = {42, 15};

esp_err_t module_meta_get(const char *key, void *data, size_t size)
{
    assert(strcmp(key, "inventory") == 0 && size == sizeof(nvs));
    memcpy(data, nvs, size);
    return ESP_OK;
}

esp_err_t module_meta_set(const char *key, const void *data, size_t size)
{
    assert(strcmp(key, "inventory") == 0 && size == sizeof(nvs));
    memcpy(nvs, data, size);
    return ESP_OK;
}

static bool apply(int revision, cJSON *ids)
{
    const char *error = NULL;
    cJSON *value = cJSON_CreateNumber(revision);
    bool ok = inventory_apply(value, ids, &error);
    cJSON_Delete(value);
    return ok;
}

static cJSON *member(cJSON *obj, const char *name)
{
    cJSON *value = cJSON_GetObjectItemCaseSensitive(obj, name);
    assert(value != NULL);
    return value;
}

static int gpio(cJSON *signals, const char *name)
{
    return member(member(signals, name), "gpio")->valueint;
}

int main(void)
{
    inventory_init();
    assert(inventory_revision() == 42 && inventory_mask() == 15);
    cJSON *ids = inventory_supported_ids();
    assert(cJSON_GetArraySize(ids) == 6);
    assert(!apply(42, ids));
    assert(apply(43, ids) && apply(43, ids));
    assert(nvs[0] == 43 && nvs[1] == 63);

    cJSON *list = inventory_peripherals();
    assert(cJSON_GetArraySize(list) == 6);
    cJSON *servo = cJSON_GetArrayItem(list, 4);
    cJSON *joystick = cJSON_GetArrayItem(list, 5);
    assert(strcmp(member(servo, "skill_id")->valuestring, "device/servo-sg90@1") == 0);
    assert(strcmp(member(joystick, "skill_id")->valuestring, "device/joystick-xy@1") == 0);
    assert(strcmp(member(joystick, "identity_source")->valuestring, "operator_configured") == 0);
    assert(gpio(member(member(servo, "binding"), "signals"), "pwm") == 16);
    cJSON *signals = member(member(joystick, "binding"), "signals");
    assert(gpio(signals, "x") == 6 && gpio(signals, "y") == 7);
    assert(gpio(signals, "sw") == 15 && gpio(signals, "power") == 17);
    cJSON_Delete(list);

    // Loading each independent selection keeps the assigned bits across a restart.
    for (unsigned bit = 4; bit <= 5; bit++) {
        nvs[1] = 3u | (1u << bit);
        inventory_init();
        list = inventory_peripherals();
        assert(cJSON_GetArraySize(list) == 3);
        assert(strcmp(member(cJSON_GetArrayItem(list, 2), "instance_id")->valuestring,
                      cJSON_GetArrayItem(ids, bit)->valuestring) == 0);
        cJSON_Delete(list);
    }
    cJSON_DeleteItemFromArray(ids, 0);
    assert(!apply(44, ids));
    cJSON_Delete(ids);
    puts("Inventory migration, persistence, selection and GPIO bindings passed.");
    return 0;
}
