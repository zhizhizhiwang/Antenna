#include "module_store.h"
#include <stdlib.h>
#include <string.h>
#include "esp_crc.h"
#include "esp_heap_caps.h"
#include "esp_partition.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "psa/crypto.h"

static const esp_partition_t *slots[2];
static nvs_handle_t metadata;
static bool ready;
static module_catalog_t catalog = {.current = -1};
typedef struct {
    uint32_t magic, version;
    module_catalog_t catalog;
    uint32_t checksum;
} stored_catalog_t;

bool module_digest(const void *data, size_t len, char out[65])
{
    static const char hex[] = "0123456789abcdef";
    uint8_t hash[32];
    size_t actual;
    if (psa_hash_compute(PSA_ALG_SHA_256, len ? data : (const uint8_t *)"", len,
                         hash, sizeof(hash), &actual) != PSA_SUCCESS || actual != 32) return false;
    for (size_t i = 0; i < 32; i++) {
        out[2*i] = hex[hash[i] >> 4];
        out[2*i+1] = hex[hash[i] & 15];
    }
    out[64] = 0;
    return true;
}

esp_err_t module_meta_set(const char *key, const void *data, size_t size)
{
    if (!ready) return ESP_ERR_INVALID_STATE;
    esp_err_t rc = nvs_set_blob(metadata, key, data, size);
    return rc == ESP_OK ? nvs_commit(metadata) : rc;
}

esp_err_t module_meta_get(const char *key, void *data, size_t size)
{
    if (!ready) return ESP_ERR_INVALID_STATE;
    size_t actual = size;
    esp_err_t rc = nvs_get_blob(metadata, key, data, &actual);
    return rc == ESP_OK && size != actual ? ESP_ERR_INVALID_SIZE : rc;
}

static esp_err_t save(module_catalog_t *next)
{
    stored_catalog_t rec = {.magic=0x414e5432, .version=1, .catalog=*next};
    rec.catalog.generation = catalog.generation + 1;
    rec.checksum = esp_crc32_le(0, (const uint8_t *)&rec, offsetof(stored_catalog_t,checksum));
    esp_err_t rc = module_meta_set("catalog", &rec, sizeof(rec));
    if (rc == ESP_OK) catalog = rec.catalog;
    return rc;
}

esp_err_t module_store_init(void)
{
    for (int i = 0; i < 2; i++) {
        slots[i] = esp_partition_find_first(0x40, i, i ? "elf_b" : "elf_a");
        if (!slots[i] || slots[i]->size != MODULE_MAX_BYTES) return ESP_ERR_NOT_FOUND;
    }
    esp_err_t rc = nvs_flash_init_partition("elf_meta");
    if (rc == ESP_OK) rc = nvs_open_from_partition("elf_meta","modules",NVS_READWRITE,&metadata);
    if (rc != ESP_OK) return rc;
    ready = true;
    stored_catalog_t rec;
    rc = module_meta_get("catalog", &rec, sizeof(rec));
    if (rc == ESP_ERR_NVS_NOT_FOUND) return ESP_OK;
    if (rc == ESP_OK && rec.magic == 0x414e5432 && rec.version == 1 &&
        rec.checksum == esp_crc32_le(0, (const uint8_t *)&rec, offsetof(stored_catalog_t,checksum)) &&
        rec.catalog.current >= -1 && rec.catalog.current < 2) {
        catalog = rec.catalog;
        return ESP_OK;
    }
    ready = false;
    return rc == ESP_OK ? ESP_ERR_INVALID_CRC : rc;
}

const module_catalog_t *module_catalog(void) { return &catalog; }

static bool healthy(int slot)
{
    return slot >= 0 && slot < 2 && catalog.slots[slot].size && !catalog.slots[slot].quarantined;
}

int module_current(void) { return healthy(catalog.current) ? catalog.current : -1; }

int module_other_healthy(int except)
{
    int current = module_current();
    if (current >= 0 && current != except) return current;
    for (int i = 0; i < 2; i++) if (i != except && healthy(i)) return i;
    return -1;
}

esp_err_t module_store_read(int slot, uint8_t **out)
{
    *out = NULL;
    if (!ready || !healthy(slot)) return ESP_ERR_NOT_FOUND;
    const module_slot_t *s = &catalog.slots[slot];
    if (s->size > MODULE_MAX_BYTES) return ESP_ERR_INVALID_SIZE;
    uint8_t *data = heap_caps_malloc(s->size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!data) return ESP_ERR_NO_MEM;
    esp_err_t rc = esp_partition_read(slots[slot],0,data,s->size);
    char hash[65];
    if (rc == ESP_OK && (!module_digest(data,s->size,hash) || strcmp(hash,s->sha256))) rc = ESP_ERR_INVALID_CRC;
    if (rc != ESP_OK) free(data);
    else *out = data;
    return rc;
}

esp_err_t module_store_confirm(const module_slot_t *info, const uint8_t *data)
{
    if (!ready || !info || !data || !info->size || info->size > MODULE_MAX_BYTES) return ESP_ERR_INVALID_STATE;
    int protect = module_other_healthy(-1);
    int slot = protect == 0 ? 1 : 0;
    module_catalog_t next = catalog;
    if (next.slots[slot].size) {
        /* Tear down the oldest reference before destructive writes. A power cut
         * may leave just the protected image, never a half-written fallback. */
        memset(&next.slots[slot],0,sizeof(next.slots[slot]));
        next.current = protect;
        esp_err_t rc = save(&next);
        if (rc != ESP_OK) return rc;
    }
    const esp_partition_t *part = slots[slot];
    size_t erase = (info->size + part->erase_size - 1) / part->erase_size * part->erase_size;
    esp_err_t rc = esp_partition_erase_range(part,0,erase);
    if (rc == ESP_OK) rc = esp_partition_write(part,0,data,info->size);
    const void *view = NULL;
    esp_partition_mmap_handle_t mapping;
    if (rc == ESP_OK) rc = esp_partition_mmap(part,0,info->size,ESP_PARTITION_MMAP_DATA,&view,&mapping);
    if (rc == ESP_OK) {
        char hash[65];
        if (!module_digest(view,info->size,hash) || strcmp(hash,info->sha256)) rc = ESP_ERR_INVALID_CRC;
        esp_partition_munmap(mapping);
    }
    if (rc != ESP_OK) return rc;
    next = catalog;
    next.slots[slot] = *info;
    next.current = slot;
    next.disabled = false;
    return save(&next);
}

esp_err_t module_store_activate(int slot, const char *deployment)
{
    if (!healthy(slot) || !*deployment || strlen(deployment) >= MODULE_ID_CAP) return ESP_ERR_INVALID_ARG;
    module_catalog_t next = catalog;
    strcpy(next.slots[slot].deployment, deployment);
    next.current = slot;
    next.disabled = false;
    return save(&next);
}

esp_err_t module_store_disable(void)
{
    if (catalog.disabled && ready) return ESP_OK;
    module_catalog_t next = catalog;
    next.disabled = true;
    return save(&next);
}

esp_err_t module_store_stopped(const char *job,const char *request)
{
    if (!*job || !*request || strlen(job)>=MODULE_ID_CAP || strlen(request)>=MODULE_ID_CAP) return ESP_ERR_INVALID_ARG;
    module_catalog_t next=catalog;
    next.disabled=true;
    strcpy(next.stopped_job,job);
    strcpy(next.stopped_request,request);
    return save(&next);
}

esp_err_t module_store_quarantine(const char *deployment)
{
    module_catalog_t next = catalog;
    for (int i = 0; i < 2; i++) {
        if (*deployment && !strcmp(next.slots[i].deployment,deployment)) next.slots[i].quarantined = true;
    }
    next.disabled = true;
    return save(&next);
}
