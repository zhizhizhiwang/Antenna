#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "antenna_runtime.h"
#include "inventory.h"
#include "module_diagnostics.h"
#include "module_store.h"
#include "cJSON.h"
#include "esp_attr.h"
#include "esp_crc.h"
#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_psram.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "psa/crypto.h"
#include "private_provision.h"
#include "relay_transport.h"
#include "status_led.h"

#define ID_CAP 96
#define CHUNK_SIZE 4096
#define MAX_BLOB (1024 * 1024)
#define MAX_INPUTS 4
#define MAX_CHANNELS 4
#define EVENT_QUEUE 16
#define BUILD_PROFILE "antenna-s3-build@3"
#define HOST_ABI "antenna-host@2"
#define HEALTH_MS 30000
#define HEADER_SIZE 21

static const char *TAG = "protocol";
static char boot_id[37], deployment[ID_CAP], artifact[ID_CAP], active_hash[65];
static bool welcomed, completed_cleanly;
static module_slot_t trial;
static uint8_t *trial_data;
static int64_t trial_started;
static int running_slot = -1;
static char persistence_error[96], activation_job[ID_CAP];
typedef struct {
    uint32_t magic;
    char job[ID_CAP], request[ID_CAP], from_boot[37];
    uint32_t checksum;
} reboot_receipt_t;
static RTC_NOINIT_ATTR reboot_receipt_t pending_reboot;
static reboot_receipt_t resumed_reboot;

static uint32_t reboot_checksum(const reboot_receipt_t *r)
{
    return esp_crc32_le(0,(const uint8_t *)r,offsetof(reboot_receipt_t,checksum));
}

typedef struct {
    bool ready, elf;
    char transfer[37], id[ID_CAP], job[ID_CAP], dep[ID_CAP], hash[65];
    uint8_t uuid[16], *data;
    size_t size, offset;
    int64_t updated;
} blob_t;
static blob_t blobs[MAX_INPUTS + 1], *receiving;

typedef struct {
    char id[37], name[ID_CAP];
    uint8_t uuid[16];
    uint32_t in_seq, out_seq;
    antenna_channel_policy_t policy;
} channel_t;
static channel_t channels[MAX_CHANNELS];
typedef struct {
    char channel_id[37];
    uint8_t *data;
    size_t len;
} pending_frame_t;
static pending_frame_t frames[MAX_CHANNELS];

typedef struct {
    char transfer[37], object[45], job[ID_CAP], dep[ID_CAP];
    uint8_t uuid[16];
    antenna_reply_t reply;
    bool accepted;
    size_t offset;
    int64_t updated;
} output_t;
static output_t outgoing;
static char *events[EVENT_QUEUE];
static uint32_t event_num;
static int64_t next_event_send;

static int64_t now_ms(void) { return esp_timer_get_time() / 1000; }
static const cJSON *field(const cJSON *obj, const char *name) { return cJSON_GetObjectItemCaseSensitive(obj, name); }
static const char *str(const cJSON *obj, const char *name)
{
    const cJSON *f = field(obj, name);
    return cJSON_IsString(f) ? f->valuestring : "";
}
static bool copy_id(char *dest, size_t cap, const char *src)
{
    size_t n = strlen(src);
    if (n == 0 || n >= cap) return false;
    memcpy(dest, src, n + 1);
    return true;
}
static void uuid_text(const uint8_t raw[16], char text[37])
{
    static const char hex[] = "0123456789abcdef";
    size_t j = 0;
    for (size_t i = 0; i < 16; i++) {
        if (i == 4 || i == 6 || i == 8 || i == 10) text[j++] = '-';
        text[j++] = hex[raw[i] >> 4];
        text[j++] = hex[raw[i] & 15];
    }
    text[j] = 0;
}
static void make_uuid(uint8_t raw[16], char text[37])
{
    esp_fill_random(raw, 16);
    raw[6] = (raw[6] & 15) | 0x40;
    raw[8] = (raw[8] & 63) | 0x80;
    uuid_text(raw, text);
}
static int nibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}
static bool parse_uuid(const char *text, uint8_t raw[16])
{
    if (strlen(text) != 36) return false;
    size_t j = 0;
    for (size_t i = 0; i < 16; i++) {
        if ((i == 4 || i == 6 || i == 8 || i == 10) && text[j++] != '-') return false;
        int a = nibble(text[j++]), b = nibble(text[j++]);
        if (a < 0 || b < 0) return false;
        raw[i] = (a << 4) | b;
    }
    return true;
}
static bool digest(const void *data, size_t len, char text[65])
{
    uint8_t hash[32];
    size_t actual = 0;
    if (psa_hash_compute(PSA_ALG_SHA_256, len ? data : (const uint8_t *)"", len, hash,
                         sizeof(hash), &actual) != PSA_SUCCESS || actual != sizeof(hash)) return false;
    for (size_t i = 0; i < sizeof(hash); i++) snprintf(text + 2*i, 3, "%02x", hash[i]);
    return true;
}
static cJSON *message(const char *type)
{
    cJSON *m = cJSON_CreateObject();
    cJSON_AddNumberToObject(m, "v", 1);
    cJSON_AddStringToObject(m, "type", type);
    return m;
}
static void send_message(cJSON *m)
{
    char *s = cJSON_PrintUnformatted(m);
    if (s) relay_send(false, s, strlen(s));
    else relay_disconnect();
    cJSON_free(s);
    cJSON_Delete(m);
}
static void add_error(cJSON *m, const char *code, const char *reason)
{
    cJSON *e = cJSON_AddObjectToObject(m, "error");
    cJSON_AddStringToObject(e, "code", code);
    cJSON_AddStringToObject(e, "message", reason);
}
static void add_manifest(cJSON *m)
{
    const char *description = antenna_runtime_manifest();
    cJSON *manifest = description ? cJSON_Parse(description) : NULL;
    const char *names[] = {"operations", "channels"};
    for (size_t i = 0; i < 2; i++) {
        cJSON *v = cJSON_DetachItemFromObjectCaseSensitive(manifest, names[i]);
        cJSON_AddItemToObject(m, names[i], v ? v : cJSON_CreateArray());
    }
    cJSON_Delete(manifest);
}
static cJSON *active(void)
{
    if (!*deployment) return cJSON_CreateNull();
    cJSON *m = cJSON_CreateObject();
    cJSON_AddStringToObject(m, "deployment_id", deployment);
    cJSON_AddStringToObject(m, "artifact_id", artifact);
    cJSON_AddStringToObject(m, "sha256", active_hash);
    add_manifest(m);
    return m;
}
static int previous_slot(void)
{
    return module_other_healthy(running_slot);
}
static cJSON *stored_identity(int i)
{
    if (i < 0) return cJSON_CreateNull();
    const module_slot_t *s=&module_catalog()->slots[i];
    cJSON *m=cJSON_CreateObject();
    cJSON_AddStringToObject(m,"deployment_id",s->deployment);
    cJSON_AddStringToObject(m,"artifact_id",s->artifact);
    cJSON_AddStringToObject(m,"sha256",s->sha256);
    cJSON_AddNumberToObject(m,"size_bytes",s->size);
    cJSON_AddNumberToObject(m,"inventory_mask_at_deploy",s->inventory_mask);
    return m;
}
static void add_store_state(cJSON *m)
{
    cJSON_AddItemToObject(m,"active_deployment",active());
    cJSON_AddItemToObject(m,"previous_deployment",stored_identity(previous_slot()));
    cJSON *p=cJSON_AddObjectToObject(m,"persistence");
    const char *state=trial_data ? "probation" : (running_slot>=0 ? "confirmed" :
        (module_catalog()->disabled ? "disabled" : (completed_cleanly ? "completed" : "idle")));
    if (persistence_error[0]) state="failed";
    cJSON_AddStringToObject(p,"state",state);
    int current=module_current();
    cJSON_AddBoolToObject(p,"autostart",!module_catalog()->disabled && current>=0);
    cJSON_AddItemToObject(p,"current",stored_identity(module_current()));
    cJSON_AddNumberToObject(p,"probation_ms",HEALTH_MS);
    if (*persistence_error) cJSON_AddStringToObject(p,"error",persistence_error);
    cJSON_AddItemToObject(m,"last_crash",module_diag_crash());
    const module_catalog_t *catalog=module_catalog();
    if (resumed_reboot.magic) {
        cJSON *last=cJSON_AddObjectToObject(m,"last_control");
        cJSON_AddStringToObject(last,"operation","device.reboot");
        cJSON_AddStringToObject(last,"job_id",resumed_reboot.job);
        cJSON_AddStringToObject(last,"request_id",resumed_reboot.request);
        cJSON_AddStringToObject(last,"from_boot_id",resumed_reboot.from_boot);
        cJSON_AddBoolToObject(last,"ok",true);
    } else if (*catalog->stopped_request) {
        cJSON *last=cJSON_AddObjectToObject(m,"last_control");
        cJSON_AddStringToObject(last,"operation","module.stop");
        cJSON_AddStringToObject(last,"job_id",catalog->stopped_job);
        cJSON_AddStringToObject(last,"request_id",catalog->stopped_request);
        cJSON_AddBoolToObject(last,"ok",true);
    }
}
static void status_update(void)
{
    if (!welcomed) return;
    cJSON *m=message("device.status");
    cJSON_AddStringToObject(m,"boot_id",boot_id);
    add_store_state(m);
    send_message(m);
}
static cJSON *add_metrics(cJSON *m)
{
    uint32_t caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    cJSON *s = cJSON_AddObjectToObject(m,"metrics");
    cJSON_AddNumberToObject(s,"free_internal_bytes",heap_caps_get_free_size(caps));
    cJSON_AddNumberToObject(s,"min_internal_bytes",heap_caps_get_minimum_free_size(caps));
    cJSON_AddNumberToObject(s,"largest_internal_bytes",heap_caps_get_largest_free_block(caps));
    cJSON_AddNumberToObject(s,"free_psram_bytes",heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    return s;
}
static void hello(void)
{
    cJSON *m = message("hello");
    cJSON_AddStringToObject(m, "device_id", ANTENNA_DEVICE_ID);
    cJSON_AddStringToObject(m, "boot_id", boot_id);
    cJSON_AddStringToObject(m, "target", "esp32s3");
    cJSON_AddStringToObject(m, "board_profile", "esp32s3-devkitc-1-n16r8@1.1");
    cJSON_AddStringToObject(m, "build_profile", BUILD_PROFILE);
    cJSON_AddStringToObject(m, "host_abi", HOST_ABI);
    cJSON_AddNumberToObject(m, "inventory_revision", inventory_revision());
    cJSON_AddStringToObject(m, "identity_source", "demo_config");
    const char *features[]={"inventory.apply","module.stop","module.rollback","device.reboot"};
    cJSON_AddItemToObject(m,"features",cJSON_CreateStringArray(features,4));
    cJSON_AddStringToObject(cJSON_AddObjectToObject(m, "skill_ids"), "platform", "platform/" BUILD_PROFILE);
    cJSON_AddItemToObject(m,"peripherals",inventory_peripherals());
    cJSON_AddItemToObject(m,"supported_peripheral_ids",inventory_supported_ids());
    add_store_state(m);
    cJSON *limits = cJSON_AddObjectToObject(m, "limits");
    cJSON_AddNumberToObject(limits, "max_blob_bytes", MAX_BLOB);
    cJSON_AddNumberToObject(limits, "max_chunk_bytes", CHUNK_SIZE);
    cJSON_AddNumberToObject(limits, "max_inputs", MAX_INPUTS);
    cJSON *metrics = add_metrics(m);
    cJSON_AddNumberToObject(metrics,"wifi_init_uptime_ms",station_start_uptime_ms());
    cJSON_AddNumberToObject(metrics,"first_wss_connect_uptime_ms",relay_first_connect_uptime_ms());
    uint32_t flash_bytes = 0;
    if (esp_flash_get_physical_size(NULL,&flash_bytes) == ESP_OK)
        cJSON_AddNumberToObject(metrics,"flash_bytes",flash_bytes);
    cJSON_AddNumberToObject(metrics,"psram_bytes",esp_psram_get_size());
    cJSON_AddNumberToObject(metrics,"cpu_mhz",CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ);
    send_message(m);
}

static void drop_blob(blob_t *b)
{
    if (b == receiving) receiving = NULL;
    if (b->elf) status_led_elf_pending(false);
    free(b->data);
    *b = (blob_t){0};
}
static void blob_status(const char *id, const char *type, const char *error)
{
    cJSON *m = message(type);
    cJSON_AddStringToObject(m, "transfer_id", id);
    if (error) add_error(m, "BLOB_FAILED", error);
    send_message(m);
}
static void finish_blob(blob_t *b)
{
    char actual[65];
    if (!digest(b->data, b->size, actual) || strcmp(actual, b->hash)) {
        blob_status(b->transfer, "blob.error", "SHA-256 mismatch");
        drop_blob(b);
        return;
    }
    b->ready = true;
    receiving = NULL;
    blob_status(b->transfer, "blob.ready", NULL);
}
static void begin_blob(const cJSON *m)
{
    const char *id = str(m, "transfer_id"), *purpose = str(m, "purpose");
    const cJSON *z = field(m, "size_bytes");
    bool elf = strcmp(purpose, "elf") == 0;
    uint8_t raw[16];
    if (receiving || !parse_uuid(id, raw) || !cJSON_IsNumber(z) || z->valuedouble < 0 ||
        z->valuedouble > MAX_BLOB || z->valuedouble != z->valueint ||
        (!elf && (strcmp(purpose, "input") || !*deployment || strcmp(str(m,"deployment_id"),deployment)))) {
        blob_status(id, "blob.error", "Invalid transfer limits, purpose, or deployment");
        return;
    }
    blob_t *b = NULL;
    size_t reserved = 0;
    for (size_t i = 0; i < MAX_INPUTS + 1; i++) {
        if (blobs[i].data) reserved += blobs[i].size;
        else if (!b && ((i == MAX_INPUTS) == elf)) b = &blobs[i];
    }
    if (!b || reserved + (size_t)z->valueint > 2 * MAX_BLOB) {
        blob_status(id, "blob.error", "Object staging area full");
        return;
    }
    if (!copy_id(b->id,sizeof(b->id),str(m,"object_id")) ||
        !copy_id(b->job,sizeof(b->job),str(m,"job_id")) ||
        !copy_id(b->dep,sizeof(b->dep),str(m,"deployment_id")) ||
        !copy_id(b->hash,sizeof(b->hash),str(m,"sha256")) || strlen(b->hash) != 64) {
        blob_status(id, "blob.error", "Invalid object metadata");
        drop_blob(b);
        return;
    }
    b->size = (size_t)z->valueint;
    b->data = heap_caps_malloc(b->size ? b->size : 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!b->data) {
        blob_status(id, "blob.error", "Not enough PSRAM");
        drop_blob(b);
        return;
    }
    memcpy(b->uuid,raw,sizeof(raw));
    strcpy(b->transfer, id);
    b->updated = now_ms();
    b->elf = elf;
    receiving = b;
    if (elf) status_led_elf_pending(true);
    blob_status(id, "blob.accept", NULL);
    if (b->size == 0) finish_blob(b);
}
static bool binary_send(uint8_t kind, const uint8_t uuid[16], uint32_t offset,
                        const uint8_t *data, size_t size)
{
    if (size > CHUNK_SIZE) return false;
    uint8_t *frame = malloc(HEADER_SIZE + size);
    if (!frame) return false;
    frame[0] = kind;
    memcpy(frame + 1, uuid, 16);
    for (size_t i = 0; i < 4; i++) frame[17+i] = offset >> (24 - 8*i);
    if (size) memcpy(frame + HEADER_SIZE, data, size);
    bool ok = relay_send(true, frame, HEADER_SIZE + size);
    free(frame);
    return ok;
}
static void close_channel(channel_t *ch, bool notify)
{
    if (notify) {
        cJSON *m = message("channel.close");
        cJSON_AddStringToObject(m, "channel_id", ch->id);
        send_message(m);
    }
    antenna_runtime_channel(ch->name, ANTENNA_CHANNEL_CLOSE, NULL, 0);
    *ch = (channel_t){0};
}
static void quiesce(void)
{
    for (size_t i=0; i<MAX_CHANNELS; i++) {
        if (*channels[i].id) close_channel(&channels[i],welcomed);
        free(frames[i].data);
        frames[i]=(pending_frame_t){0};
    }
    /* A transport reply belongs to the old module, even when a fresh activation
     * is loading the same bytes. */
    if (*outgoing.transfer) {
        antenna_runtime_reply_free(&outgoing.reply);
        outgoing=(output_t){0};
    }
}
static void clear_trial(void)
{
    free(trial_data);
    trial_data=NULL;
    trial=(module_slot_t){0};
}
static void set_live(const module_slot_t *s,int slot,const char *job)
{
    running_slot=slot;
    strlcpy(deployment,s ? s->deployment : "",sizeof(deployment));
    strlcpy(artifact,s ? s->artifact : "",sizeof(artifact));
    strlcpy(active_hash,s ? s->sha256 : "",sizeof(active_hash));
    strlcpy(activation_job,job ? job : "",sizeof(activation_job));
    module_diag_live(s,job);
}
static bool resume_slot(int slot,const char *new_id,const char *job,char *error,size_t cap)
{
    uint8_t *image;
    esp_err_t rc=module_store_read(slot,&image);
    if (rc!=ESP_OK) {
        snprintf(error,cap,"Stored ELF unavailable: %s",esp_err_to_name(rc));
        if (rc==ESP_ERR_INVALID_CRC && slot>=0) module_store_quarantine(module_catalog()->slots[slot].deployment);
        return false;
    }
    module_slot_t s=module_catalog()->slots[slot];
    if (new_id) strlcpy(s.deployment,new_id,sizeof(s.deployment));
    module_diag_prepare(&s,job,module_catalog()->slots[slot].deployment);
    module_diag_job(job);
    bool ok=antenna_runtime_deploy(image,s.size,error,cap)==0;
    free(image);
    if (!ok) {
        if (antenna_runtime_healthy()) module_diag_job(NULL);
        if (!antenna_runtime_manifest()) {
            clear_trial();
            deployment[0]=artifact[0]=active_hash[0]=0;
            running_slot=-1;
        }
        return false;
    }
    clear_trial();
    completed_cleanly=false;
    set_live(&s,slot,job);
    if (new_id && module_store_activate(slot,new_id)!=ESP_OK) {
        snprintf(error,cap,"Failed to record rollback activation");
        if (!antenna_runtime_stop(persistence_error,sizeof(persistence_error))) set_live(NULL,-1,NULL);
        return false;
    }
    /* A rollback gets a new persisted identity after successful initialization. */
    if (new_id) module_diag_stored(new_id);
    *persistence_error=0;
    return true;
}
static void receive_binary(const uint8_t *data, size_t len)
{
    if (len < HEADER_SIZE || len > HEADER_SIZE + CHUNK_SIZE) { relay_disconnect(); return; }
    uint32_t off = 0;
    for (size_t i = 17; i < HEADER_SIZE; i++) off = (off << 8) | data[i];
    size_t size = len - HEADER_SIZE;
    if (data[0] == 1) {
        blob_t *b = receiving;
        if (!b || memcmp(b->uuid, data + 1, 16)) { relay_disconnect(); return; }
        if (!size || off != b->offset || size > b->size - b->offset) {
            blob_status(b->transfer, "blob.error", "Invalid block offset or length");
            drop_blob(b);
            return;
        }
        memcpy(b->data + b->offset, data + HEADER_SIZE, size);
        b->offset += size;
        b->updated = now_ms();
        if (b->offset == b->size) finish_blob(b);
    } else if (data[0] == 2) {
        for (size_t i = 0; i < MAX_CHANNELS; i++) {
            channel_t *ch = &channels[i];
            if (*ch->id && !memcmp(ch->uuid, data + 1, 16)) {
                if (!ch->policy.receive || size > ch->policy.max_frame_bytes ||
                    off != ch->in_seq++ || antenna_runtime_channel(ch->name, ANTENNA_CHANNEL_DATA,
                                                                   data + HEADER_SIZE, size))
                    close_channel(ch, true);
                return;
            }
        }
    } else relay_disconnect();
}
static void deploy(const cJSON *m)
{
    int64_t start = now_ms();
    cJSON *r = message("deploy.result");
    const char *new_dep = str(m,"deployment_id"), *job = str(m,"job_id");
    cJSON_AddStringToObject(r, "job_id", job);
    cJSON_AddStringToObject(r, "deployment_id", new_dep);
    blob_t *b = &blobs[MAX_INPUTS];
    const cJSON *expected = field(m,"expected_active");
    char error[128] = "Invalid deployment metadata";
    const char *code = "INVALID_DEPLOYMENT";
    bool success = false;
    if (!cJSON_IsNumber(field(m,"inventory_revision")) ||
        field(m,"inventory_revision")->valuedouble != inventory_revision()) {
        code = "INVENTORY_CHANGED"; strcpy(error,"Inventory revision changed");
    } else if ((*deployment && (!expected || !cJSON_IsString(expected) || strcmp(deployment, expected->valuestring))) ||
               (!*deployment && !cJSON_IsNull(expected))) {
        code = "STALE_DEPLOYMENT"; strcpy(error,"Active deployment changed");
    } else if (strcmp(str(m,"target"),"esp32s3") ||
               (strcmp(str(m,"build_profile"),BUILD_PROFILE) && strcmp(str(m,"build_profile"),"antenna-s3-build@2")) ||
               strcmp(str(m,"host_abi"),HOST_ABI)) {
        code = "INCOMPATIBLE_ARTIFACT"; strcpy(error,"Target, ABI or build profile mismatch");
    } else if (*outgoing.transfer) {
        code = "MODULE_BUSY"; strcpy(error,"The previous invocation is still returning its output");
    } else if (b->ready && !strcmp(b->dep,new_dep) && !strcmp(b->job,job) &&
               !strcmp(b->id,str(m,"artifact_id")) && !strcmp(b->hash,str(m,"sha256"))) {
        module_slot_t incoming={.size=b->size,.inventory_mask=inventory_mask()};
        strcpy(incoming.deployment,b->dep);
        strcpy(incoming.artifact,b->id);
        strcpy(incoming.sha256,b->hash);
        module_diag_prepare(&incoming,job,NULL);
        module_diag_job(job);
        code = "LOAD_FAILED";
        success = antenna_runtime_deploy(b->data,b->size,error,sizeof(error)) == 0;
        if (success) {
            clear_trial();
            completed_cleanly=false;
            trial=incoming;
            trial_data=b->data;
            b->data=NULL;
            trial_started=now_ms();
            set_live(&incoming,-1,job);
            *persistence_error=0;
            drop_blob(b);
        } else if (antenna_runtime_healthy()) {
            module_diag_job(NULL);
        } else if (!antenna_runtime_manifest()) {
            clear_trial();
            /* Failed init may still have a guard restart scheduled. Preserve its
             * diagnostics until the timer actually reboots the resident image. */
            deployment[0]=artifact[0]=active_hash[0]=0;
            running_slot=-1;
            module_store_disable();
        }
    }
    if (b->data && !strcmp(b->job,job)) drop_blob(b);
    cJSON_AddBoolToObject(r, "ok", success);
    if (success) add_manifest(r);
    else {
        add_error(r,code,error);
    }
    add_store_state(r);
    ESP_LOGI(TAG, "Deployment %s %s; min internal %u, largest %u", new_dep,
             success ? "active" : error,
             (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL));
    cJSON_AddNumberToObject(add_metrics(r),"load_ms",now_ms()-start);
    send_message(r);
}
static void call_result(const char *job, const char *dep, const char *value, const char *output,
                        const char *code, const char *reason)
{
    cJSON *r = message("app.result");
    cJSON_AddStringToObject(r,"job_id",job);
    cJSON_AddStringToObject(r,"deployment_id",dep);
    cJSON_AddBoolToObject(r,"ok",!code);
    if (code) add_error(r,code,reason);
    else {
        cJSON *v = value ? cJSON_Parse(value) : NULL;
        cJSON_AddItemToObject(r,"value",v ? v : cJSON_CreateNull());
        cJSON *ids = cJSON_AddArrayToObject(r,"output_ids");
        if (output) cJSON_AddItemToArray(ids,cJSON_CreateString(output));
    }
    send_message(r);
}
static bool begin_output(const char *job, antenna_reply_t *reply)
{
    char hash[65], suffix[37];
    uint8_t object_uuid[16];
    if (reply->output_size > MAX_BLOB || !digest(reply->output_data,reply->output_size,hash) ||
        !copy_id(outgoing.job,sizeof(outgoing.job),job)) return false;
    strcpy(outgoing.dep,deployment);
    outgoing.reply = *reply;
    *reply = (antenna_reply_t){0};
    make_uuid(outgoing.uuid,outgoing.transfer);
    make_uuid(object_uuid,suffix);
    snprintf(outgoing.object,sizeof(outgoing.object),"out-%s",suffix);
    outgoing.updated = now_ms();
    cJSON *m = message("blob.begin");
    cJSON_AddStringToObject(m,"transfer_id",outgoing.transfer);
    cJSON_AddStringToObject(m,"purpose","output");
    cJSON_AddStringToObject(m,"object_id",outgoing.object);
    cJSON_AddStringToObject(m,"job_id",job);
    cJSON_AddStringToObject(m,"deployment_id",deployment);
    cJSON_AddStringToObject(m,"sha256",hash);
    cJSON_AddStringToObject(m,"media_type",outgoing.reply.output_media_type);
    cJSON_AddNumberToObject(m,"size_bytes",outgoing.reply.output_size);
    send_message(m);
    return true;
}
static void end_output(bool success, const char *reason)
{
    call_result(outgoing.job,outgoing.dep,outgoing.reply.value_json,outgoing.object,
                success ? NULL : "OUTPUT_FAILED",reason);
    antenna_runtime_reply_free(&outgoing.reply);
    outgoing = (output_t){0};
}
static void invoke(const cJSON *m)
{
    const char *job = str(m,"job_id"), *dep = str(m,"deployment_id");
    const cJSON *ids = field(m,"input_ids"), *args = field(m,"arguments");
    int count = cJSON_GetArraySize(ids);
    const char *code = NULL, *reason = NULL;
    antenna_buffer_t inputs[MAX_INPUTS] = {0};
    antenna_reply_t reply = {0};
    if (!*deployment || strcmp(deployment,dep)) {
        code = "STALE_DEPLOYMENT"; reason = "Requested deployment is inactive";
    } else if (*outgoing.transfer || (ids && !cJSON_IsArray(ids)) || count > MAX_INPUTS ||
               !cJSON_IsObject(args) || !*job || strlen(job) >= ID_CAP) {
        code = "INVALID_INVOCATION"; reason = "Invalid inputs, arguments or job state";
    }
    for (int i = 0; !code && i < count; i++) {
        const cJSON *id = cJSON_GetArrayItem(ids,i);
        for (size_t j = 0; cJSON_IsString(id) && j < MAX_INPUTS; j++) {
            blob_t *b = &blobs[j];
            if (b->ready && !strcmp(b->id,id->valuestring) && !strcmp(b->dep,dep) && !strcmp(b->job,job)) {
                inputs[i] = (antenna_buffer_t){.data=b->data,.size=b->size};
                break;
            }
        }
        if (!inputs[i].data) { code = "INPUT_MISSING"; reason = "Input object is not ready"; }
    }
    if (!code) {
        char *json = cJSON_PrintUnformatted(args);
        module_diag_job(job);
        if (!json || antenna_runtime_invoke(str(m,"operation"),json,inputs,count,&reply)) {
            code = "INVOKE_FAILED"; reason = *reply.error ? reply.error : "Module rejected invocation";
        }
        module_diag_job(NULL);
        cJSON_free(json);
    }
    bool pending = false;
    if (!code && *reply.output_media_type) {
        pending = begin_output(job,&reply);
        if (!pending) { code = "OUTPUT_FAILED"; reason = "Output exceeds negotiated limits"; }
    }
    if (!pending) call_result(job,dep,reply.value_json,NULL,code,reason);
    antenna_runtime_reply_free(&reply);
    for (size_t i = 0; i < MAX_INPUTS; i++)
        if (blobs[i].data && !strcmp(blobs[i].job,job)) drop_blob(&blobs[i]);
}

static void open_channel(const cJSON *m)
{
    const char *id = str(m,"channel_id"), *name = str(m,"channel_name");
    channel_t *slot = NULL;
    uint8_t uuid[16];
    bool ok = *deployment && !strcmp(str(m,"deployment_id"),deployment) &&
              *name && strlen(name) < ID_CAP && parse_uuid(id,uuid);
    for (size_t i = 0; i < MAX_CHANNELS; i++) {
        if (!*channels[i].id && !slot) slot = &channels[i];
        else if (!strcmp(id,channels[i].id) || !strcmp(name,channels[i].name)) ok = false;
    }
    if (ok && slot && antenna_runtime_channel_policy(name,&slot->policy)) {
        strcpy(slot->id,id);
        strcpy(slot->name,name);
        memcpy(slot->uuid,uuid,16);
        ok = antenna_runtime_channel(name,ANTENNA_CHANNEL_OPEN,NULL,0) == 0;
        if (!ok) *slot = (channel_t){0};
    } else ok = false;
    cJSON *r = message("channel.opened");
    cJSON_AddStringToObject(r,"channel_id",id);
    cJSON_AddBoolToObject(r,"ok",ok);
    if (!ok) add_error(r,"CHANNEL_REJECTED","Unavailable channel or stale deployment");
    send_message(r);
}

/* Modules can retry a full slot. A declared drop_oldest channel keeps the
 * latest sample. No module callback waits for the network. */
static int queue_frame(const char *name, const uint8_t *data, size_t size)
{
    if (size > CHUNK_SIZE || (!data && size)) return -EINVAL;
    for (size_t i = 0; i < MAX_CHANNELS; i++) {
        if (!*channels[i].id || strcmp(channels[i].name,name)) continue;
        if (!channels[i].policy.send) return -EACCES;
        if (size > channels[i].policy.max_frame_bytes) return -EMSGSIZE;
        if (frames[i].data && !strcmp(frames[i].channel_id,channels[i].id) &&
            !channels[i].policy.drop_oldest) return -EAGAIN;
        uint8_t *next = realloc(frames[i].data, size ? size : 1);
        if (!next) return -ENOMEM;
        frames[i].data = next;
        frames[i].len = size;
        strcpy(frames[i].channel_id,channels[i].id);
        if (size) memcpy(next,data,size);
        return 0;
    }
    return -ENOENT;
}
static int record_event(const char *name, const char *payload_json)
{
    if (!*deployment || !*name || !payload_json || strlen(payload_json) > 4096) return -1;
    size_t pos = 0;
    while (pos < EVENT_QUEUE && events[pos]) pos++;
    if (pos == EVENT_QUEUE) return -1;
    cJSON *payload = cJSON_Parse(payload_json);
    if (!payload) return -1;
    cJSON *e = message("app.event");
    char id[58];
    snprintf(id,sizeof(id),"%s:%" PRIu32,boot_id,++event_num);
    cJSON_AddStringToObject(e,"event_id",id);
    cJSON_AddStringToObject(e,"deployment_id",deployment);
    cJSON_AddStringToObject(e,"name",name);
    cJSON_AddNumberToObject(e,"uptime_ms",(double)now_ms());
    cJSON_AddItemToObject(e,"payload",payload);
    cJSON_AddArrayToObject(e,"output_ids");
    events[pos] = cJSON_PrintUnformatted(e);
    cJSON_Delete(e);
    if (!events[pos]) return -1;
    next_event_send = 0;
    return 0;
}
static void ack_event(const char *id)
{
    for (size_t i = 0; i < EVENT_QUEUE; i++) {
        if (!events[i]) continue;
        cJSON *m = cJSON_Parse(events[i]);
        bool matches = m && strcmp(str(m,"event_id"),id) == 0;
        cJSON_Delete(m);
        if (matches) { cJSON_free(events[i]); events[i] = NULL; return; }
    }
}
void device_protocol_init(void)
{
    uint8_t uuid[16];
    make_uuid(uuid,boot_id);
    if (esp_reset_reason()==ESP_RST_SW && pending_reboot.magic==0x41524232 &&
        pending_reboot.checksum==reboot_checksum(&pending_reboot)) resumed_reboot=pending_reboot;
    pending_reboot.magic=0;
    ESP_LOGI(TAG, "Device %s boot_id=%s", ANTENNA_DEVICE_ID, boot_id);
    const antenna_runtime_hooks_t hooks = {.event=record_event,.channel_send=queue_frame,
        .phase=module_diag_phase,.guard_fault=module_diag_guard,.log=module_diag_log,.quiesce=quiesce,
        .module_owns_led=status_led_module_ownership};
    status_led_module_ownership(false);
    ESP_ERROR_CHECK(psa_crypto_init() == PSA_SUCCESS ? ESP_OK : ESP_FAIL);
    esp_err_t rc=module_store_init();
    if (rc!=ESP_OK) snprintf(persistence_error,sizeof(persistence_error),"Module store: %s",esp_err_to_name(rc));
    inventory_init();
    module_diag_init(boot_id);
    ESP_ERROR_CHECK(antenna_runtime_init(&hooks) == 0 ? ESP_OK : ESP_FAIL);
    int slot=module_current();
    if (rc==ESP_OK && !module_catalog()->disabled && slot>=0) {
        char error[128]={0};
        uint8_t raw[16];
        char activation[41]="dep-";
        make_uuid(raw,activation+4);
        if (!resume_slot(slot,activation,NULL,error,sizeof(error))) {
            module_store_disable();
            strlcpy(persistence_error,error,sizeof(persistence_error));
        }
    }
}
void device_protocol_online(void)
{
    welcomed = false;
    hello();
}
void device_protocol_offline(void)
{
    welcomed = false;
    for (size_t i = 0; i < MAX_INPUTS + 1; i++) drop_blob(&blobs[i]);
    for (size_t i = 0; i < MAX_CHANNELS; i++) {
        if (*channels[i].id) close_channel(&channels[i],false);
        free(frames[i].data);
        frames[i] = (pending_frame_t){0};
    }
    antenna_runtime_reply_free(&outgoing.reply);
    outgoing = (output_t){0};
    next_event_send = 0;
}

static void apply_inventory(const cJSON *cmd)
{
    cJSON *r=message("inventory.result");
    const cJSON *revision=field(cmd,"inventory_revision");
    const char *error="Stop the active module before changing inventory";
    bool ok=!*deployment && inventory_apply(revision,field(cmd,"peripheral_ids"),&error);
    cJSON_AddNumberToObject(r,"inventory_revision",cJSON_IsNumber(revision) ? revision->valuedouble : 0);
    cJSON_AddBoolToObject(r,"ok",ok);
    if (ok) cJSON_AddItemToObject(r,"peripherals",inventory_peripherals());
    else add_error(r,*deployment ? "MODULE_ACTIVE" : "INVENTORY_REJECTED",error);
    send_message(r);
    if (ok) status_update();
}

static void control(const cJSON *m,const char *type)
{
    const char *job=str(m,"job_id"),*new_id=str(m,"deployment_id");
    const cJSON *guard=field(m,"expected_active");
    const char *code=NULL;
    char error[128]={0};
    bool reboot=false;
    const char *request=str(m,"request_id");
    if (!*job || strlen(job)>=ID_CAP || !*request || strlen(request)>=ID_CAP) code="INVALID_CONTROL";
    else if (strcmp(str(m,"expected_boot_id"),boot_id)) code="STALE_BOOT";
    else if ((*deployment && (!cJSON_IsString(guard) || strcmp(deployment,guard->valuestring))) ||
             (!*deployment && !cJSON_IsNull(guard))) code="STALE_DEPLOYMENT";
    else if (*outgoing.transfer) code="MODULE_BUSY";
    else if (!strcmp(type,"device.reboot")) reboot=true;
    else if (!strcmp(type,"module.stop")) {
        if (!*deployment) code="NO_ACTIVE_MODULE";
        else if (module_store_disable()!=ESP_OK) code="PERSIST_FAILED";
        else {
            module_diag_job(job);
            if (antenna_runtime_stop(error,sizeof(error))) code="STOP_FAILED";
            else {
                clear_trial();
                set_live(NULL,-1,NULL);
                *persistence_error=0;
                if (module_store_stopped(job,request)!=ESP_OK) code="PERSIST_FAILED";
                else resumed_reboot.magic=0;
            }
        }
    } else {
        int slot=previous_slot();
        if (!*new_id || strlen(new_id)>=ID_CAP) code="INVALID_CONTROL";
        else if (slot<0 || strcmp(module_catalog()->slots[slot].deployment,str(m,"expected_previous"))) code="STALE_DEPLOYMENT";
        else if (!resume_slot(slot,new_id,job,error,sizeof(error))) code="ROLLBACK_FAILED";
    }
    cJSON *r=message("module.result");
    cJSON_AddStringToObject(r,"job_id",job);
    cJSON_AddBoolToObject(r,"ok",!code);
    if (code) add_error(r,code,*error ? error : code);
    add_store_state(r);
    send_message(r);
    if (reboot) {
        /* A successful WebSocket write does not mean the peer received the
         * bytes before the Wi-Fi radio reset. Echo the accepted request on
         * the next authenticated hello, without an NVS write for a reboot. */
        reboot_receipt_t receipt={.magic=0x41524232};
        strlcpy(receipt.job,job,sizeof(receipt.job));
        strlcpy(receipt.request,request,sizeof(receipt.request));
        strlcpy(receipt.from_boot,boot_id,sizeof(receipt.from_boot));
        receipt.checksum=reboot_checksum(&receipt);
        pending_reboot=receipt;
        esp_restart();
    }
}

void device_protocol_receive(bool binary, const uint8_t *data, size_t len)
{
    if (binary) {
        if (welcomed) receive_binary(data,len);
        else relay_disconnect();
        return;
    }
    cJSON *m = cJSON_ParseWithLengthOpts((const char *)data,len+1,NULL,true);
    if (!m || !cJSON_IsNumber(field(m,"v")) || field(m,"v")->valuedouble != 1) {
        cJSON_Delete(m);
        relay_disconnect();
        return;
    }
    const char *type = str(m,"type");
    if (!strcmp(type,"welcome")) {
        welcomed = true;
        next_event_send = 0;
        ESP_LOGI(TAG, "Relay accepted device %s", ANTENNA_DEVICE_ID);
    } else if (!welcomed) relay_disconnect();
    else if (!strcmp(type,"inventory.apply")) apply_inventory(m);
    else if (!strcmp(type,"module.stop") || !strcmp(type,"module.rollback") || !strcmp(type,"device.reboot")) control(m,type);
    else if (!strcmp(type,"blob.begin")) begin_blob(m);
    else if (!strcmp(type,"deploy.begin")) deploy(m);
    else if (!strcmp(type,"app.invoke")) invoke(m);
    else if (!strcmp(type,"channel.open")) open_channel(m);
    else if (!strcmp(type,"event.ack")) ack_event(str(m,"event_id"));
    else if (!strcmp(type,"channel.close")) {
        for (size_t i = 0; i < MAX_CHANNELS; i++)
            if (*channels[i].id && !strcmp(channels[i].id,str(m,"channel_id"))) close_channel(&channels[i],false);
    } else if (*outgoing.transfer && !strcmp(str(m,"transfer_id"),outgoing.transfer)) {
        if (!strcmp(type,"blob.accept")) { outgoing.accepted = true; outgoing.updated = now_ms(); }
        else if (!strcmp(type,"blob.ready") && outgoing.accepted && outgoing.offset == outgoing.reply.output_size)
            end_output(true,NULL);
        else if (!strcmp(type,"blob.error")) end_output(false,"Relay rejected output");
    } else if (!strcmp(type,"blob.error")) {
        for (size_t i = 0; i < MAX_INPUTS + 1; i++) {
            if (blobs[i].data && !strcmp(blobs[i].transfer, str(m,"transfer_id"))) {
                drop_blob(&blobs[i]);
                break;
            }
        }
    }
    cJSON_Delete(m);
}

void device_protocol_tick(void)
{
    status_led_tick();
    if (!antenna_runtime_completed()) antenna_runtime_tick();
    bool completed=antenna_runtime_completed() && antenna_runtime_healthy();
    if (trial_data && antenna_runtime_healthy() && (completed || now_ms()-trial_started>=HEALTH_MS)) {
        esp_err_t rc=module_store_confirm(&trial,trial_data);
        if (rc==ESP_OK) {
            running_slot=module_current();
            module_diag_stored(trial.deployment);
        }
        else snprintf(persistence_error,sizeof(persistence_error),"Could not confirm module: %s",esp_err_to_name(rc));
        clear_trial();
        if (!completed) status_update();
    }
    if (completed && !*outgoing.transfer) {
        char error[128]={0};
        if (!antenna_runtime_stop(error,sizeof(error))) {
            set_live(NULL,-1,NULL);
            completed_cleanly=true;
        } else strlcpy(persistence_error,error,sizeof(persistence_error));
        status_update();
    }
    if (!welcomed) return;
    cJSON *notice=module_diag_pop();
    if (notice) {
        cJSON_AddNumberToObject(notice,"v",1);
        cJSON_AddStringToObject(notice,"type","job.diagnostic");
        send_message(notice);
    }
    int64_t now = now_ms();
    if (now >= next_event_send) {
        for (size_t i = 0; i < EVENT_QUEUE; i++)
            if (events[i]) relay_send(false,events[i],strlen(events[i]));
        next_event_send = now + 5000;
    }
    for (size_t i = 0; i < MAX_INPUTS + 1; i++) {
        blob_t *b = &blobs[i];
        if (b->data && now - b->updated > 30000) {
            if (!b->ready) blob_status(b->transfer,"blob.error","Transfer timeout");
            drop_blob(b);
        }
    }
    if (*outgoing.transfer) {
        if (now - outgoing.updated > 30000) end_output(false,"Output transfer timeout");
        else if (outgoing.accepted && outgoing.offset < outgoing.reply.output_size) {
            size_t n = outgoing.reply.output_size - outgoing.offset;
            if (n > CHUNK_SIZE) n = CHUNK_SIZE;
            if (binary_send(1,outgoing.uuid,outgoing.offset,outgoing.reply.output_data + outgoing.offset,n)) {
                outgoing.offset += n;
                outgoing.updated = now;
            }
        }
    }
    for (size_t i = 0; i < MAX_CHANNELS; i++) {
        pending_frame_t *p = &frames[i];
        if (!p->data) continue;
        if (*channels[i].id && !strcmp(channels[i].id,p->channel_id)) {
            if (!binary_send(2,channels[i].uuid,channels[i].out_seq,p->data,p->len)) continue;
            channels[i].out_seq++;
        }
        free(p->data);
        *p = (pending_frame_t){0};
    }
}
