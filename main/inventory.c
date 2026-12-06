#include "inventory.h"
#include "module_store.h"
#include <string.h>

typedef struct { const char *name; int gpio; } pin_t;
typedef struct {
    const char *id, *model, *revision, *skill, *kind;
    pin_t pins[5];
} peripheral_t;

// These indices are bit positions in existing NVS selections and Flash slot metadata.
enum { BOOT_BUTTON, RGB_LED, ST7789, CAM12, SERVO_SG90, JOYSTICK_XY };
static const peripheral_t peripherals[] = {
    [BOOT_BUTTON] = {"boot_button","espressif.devkitc.boot-button","1.1","device/devkitc-boot-button@2","gpio",{{"signal",0}}},
    [RGB_LED] = {"rgb_led","espressif.devkitc.addressable-rgb","1.1","device/devkitc-rgb@2","rmt",{{"din",38}}},
    [ST7789] = {"st7789_gmt020","gmt020.st7789","GMT020-02-8P VER:1.21","device/st7789-gmt020@1","spi",
        {{"sclk",12},{"mosi",11},{"cs",10},{"dc",4},{"reset",5}}},
    [CAM12] = {"cam12_usb","cam12-720p-v2","V2","device/cam12-usb@1","usb_host",{{"dm",19},{"dp",20}}},
    [SERVO_SG90] = {"servo_sg90","sg90","unspecified","device/servo-sg90@1","pwm",{{"pwm",16}}},
    [JOYSTICK_XY] = {"joystick_xy","analog-xy-joystick","unspecified","device/joystick-xy@1","adc_gpio",
        {{"x",6},{"y",7},{"sw",15},{"power",17}}},
};
enum {
    PERIPHERAL_COUNT = sizeof(peripherals) / sizeof(peripherals[0]),
    BUILTIN_MASK = (1u << BOOT_BUTTON) | (1u << RGB_LED),
};
_Static_assert(PERIPHERAL_COUNT < 32, "Inventory must fit its persisted bit mask");
static struct inventory_state { uint32_t revision,mask; } current={1,BUILTIN_MASK};

void inventory_init(void)
{
    struct inventory_state saved;
    if (module_meta_get("inventory",&saved,sizeof(saved)) == ESP_OK && saved.revision &&
        (saved.mask & BUILTIN_MASK) == BUILTIN_MASK && saved.mask < (1u << PERIPHERAL_COUNT)) current=saved;
}

uint32_t inventory_revision(void) { return current.revision; }
uint32_t inventory_mask(void) { return current.mask; }

cJSON *inventory_supported_ids(void)
{
    const char *ids[PERIPHERAL_COUNT];
    for (size_t i=0; i<PERIPHERAL_COUNT; i++) ids[i]=peripherals[i].id;
    return cJSON_CreateStringArray(ids,PERIPHERAL_COUNT);
}

cJSON *inventory_peripherals(void)
{
    cJSON *list=cJSON_CreateArray();
    for (size_t i=0; i<PERIPHERAL_COUNT; i++) {
        if (!(current.mask & (1u<<i))) continue;
        const peripheral_t *entry=&peripherals[i];
        cJSON *p=cJSON_CreateObject();
        cJSON_AddItemToArray(list,p);
        cJSON_AddStringToObject(p,"instance_id",entry->id);
        bool builtin=(BUILTIN_MASK & (1u<<i))!=0;
        cJSON_AddStringToObject(p,"slot",builtin ? "onboard":"external");
        cJSON_AddStringToObject(p,"identity_source",builtin ? "onboard" : "operator_configured");
        cJSON_AddStringToObject(p,"model_id",entry->model);
        cJSON_AddStringToObject(p,"hw_revision",entry->revision);
        cJSON_AddStringToObject(p,"skill_id",entry->skill);
        cJSON *b=cJSON_AddObjectToObject(p,"binding");
        cJSON_AddStringToObject(b,"kind",entry->kind);
        cJSON *signals=cJSON_AddObjectToObject(b,"signals");
        for (size_t j=0; j<5 && entry->pins[j].name; j++)
            cJSON_AddNumberToObject(cJSON_AddObjectToObject(signals,entry->pins[j].name),"gpio",entry->pins[j].gpio);
        if (i==ST7789) {
            cJSON_AddStringToObject(b,"controller","SPI2_HOST");
            cJSON_AddStringToObject(b,"backlight","3V3");
            cJSON_AddNumberToObject(b,"width",240);
            cJSON_AddNumberToObject(b,"height",320);
        }
        if (i==CAM12) {
            cJSON_AddStringToObject(b,"vbus","external_5v");
        }
        if (i==SERVO_SG90) {
            cJSON_AddStringToObject(b,"supply","4.8-5 V servo supply, common ground");
            cJSON_AddNumberToObject(b,"pwm_hz",50);
        }
        if (i==JOYSTICK_XY) {
            cJSON_AddNumberToObject(b,"adc_unit",1);
            cJSON_AddNumberToObject(cJSON_GetObjectItemCaseSensitive(signals,"x"),"adc_channel",5);
            cJSON_AddNumberToObject(cJSON_GetObjectItemCaseSensitive(signals,"y"),"adc_channel",6);
            cJSON_AddBoolToObject(b,"power_active_high",true);
            cJSON_AddBoolToObject(b,"sw_active_low",true);
        }
    }
    return list;
}

bool inventory_apply(const cJSON *rev,const cJSON *ids,const char **error)
{
    *error="Invalid inventory revision or peripheral list";
    if (!cJSON_IsNumber(rev) || rev->valuedouble<1 || rev->valuedouble>UINT32_MAX ||
        rev->valuedouble!=(uint32_t)rev->valuedouble || !cJSON_IsArray(ids) || cJSON_GetArraySize(ids)>PERIPHERAL_COUNT) return false;
    uint32_t mask=0;
    const cJSON *id;
    cJSON_ArrayForEach(id,ids) {
        bool found=false;
        for (unsigned i=0; cJSON_IsString(id) && i<PERIPHERAL_COUNT; i++) {
            if (!strcmp(id->valuestring,peripherals[i].id) && !(mask & (1u<<i))) {
                mask |= 1u<<i;
                found=true;
                break;
            }
        }
        if (!found) return false;
    }
    if ((mask&BUILTIN_MASK)!=BUILTIN_MASK) return false;
    struct inventory_state next={(uint32_t)rev->valuedouble,mask};
    if (next.revision==current.revision && next.mask==current.mask) return true;
    if (next.revision<=current.revision) { *error="Inventory revision conflict"; return false; }
    if (module_meta_set("inventory",&next,sizeof(next))!=ESP_OK) { *error="Inventory persistence failed"; return false; }
    current=next;
    return true;
}
