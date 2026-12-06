#include "antenna_runtime.h"
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"
#include "esp_elf.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define MAX_OBJECT (1024U * 1024U)
#define MAX_JSON (12U * 1024U)

extern const struct esp_elfsym antenna_native_symbols[];

static antenna_runtime_hooks_t hooks;
static esp_timer_handle_t watchdog;
static esp_elf_t resident;
static antenna_module_t callbacks;
static cJSON *manifest;
static char *manifest_text;
static bool starting;
static bool quarantined;
static bool completed;
static TaskHandle_t worker;
static int entry_status;
static int (*original_entry)(int, char **);
static cJSON *arguments;
static const char *argument_text;
static antenna_reply_t *reply;

static cJSON *parse_json(const char *s)
{
    if (!s || strnlen(s, MAX_JSON + 1) > MAX_JSON) return NULL;
    return cJSON_ParseWithOpts(s, NULL, true);
}

static bool named_list(const cJSON *list)
{
    if (!cJSON_IsArray(list)) return false;
    const cJSON *item;
    cJSON_ArrayForEach(item, list) {
        const char *name = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(item, "name"));
        if (!name || !*name || strlen(name) > 96) return false;
        for (const cJSON *prior = list->child; prior != item; prior = prior->next) {
            if (strcmp(name, cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(prior, "name"))) == 0) {
                return false;
            }
        }
    }
    return true;
}

int antenna_register(const antenna_module_t *module)
{
    if (xTaskGetCurrentTaskHandle() != worker || !starting || manifest || !module ||
        module->abi_version != ANTENNA_ABI_VERSION || module->struct_size != sizeof(*module)) return -EINVAL;
    cJSON *doc = parse_json(module->manifest_json);
    cJSON *ops = cJSON_GetObjectItemCaseSensitive(doc, "operations");
    cJSON *channels = cJSON_GetObjectItemCaseSensitive(doc, "channels");
    if (!named_list(ops) || !named_list(channels) || (ops->child && !module->invoke) ||
        (channels->child && !module->channel)) {
        cJSON_Delete(doc);
        return -EINVAL;
    }
    char *text = strdup(module->manifest_json);
    if (!text) {
        cJSON_Delete(doc);
        return -ENOMEM;
    }
    callbacks = *module;
    manifest = doc;
    manifest_text = text;
    return 0;
}

const char *antenna_arguments_json(void)
{
    return xTaskGetCurrentTaskHandle() == worker ? argument_text : NULL;
}

int antenna_arg_i32(const char *field, int32_t *value)
{
    if (xTaskGetCurrentTaskHandle() != worker || !field || !value) return -EINVAL;
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(arguments, field);
    if (!cJSON_IsNumber(item) || item->valuedouble < INT32_MIN || item->valuedouble > INT32_MAX ||
        item->valuedouble != (int32_t)item->valuedouble) return -EINVAL;
    *value = (int32_t)item->valuedouble;
    return 0;
}

int antenna_return_json(const char *json)
{
    if (xTaskGetCurrentTaskHandle() != worker || !reply || reply->value_json) return -EINVAL;
    cJSON *value = parse_json(json);
    if (!value) return -EINVAL;
    cJSON_Delete(value);
    reply->value_json = strdup(json);
    return reply->value_json ? 0 : -ENOMEM;
}

int antenna_output(const char *media_type, const void *data, size_t size)
{
    if (xTaskGetCurrentTaskHandle() != worker || !reply || reply->output_media_type[0] || !media_type || !*media_type ||
        strlen(media_type) >= sizeof(reply->output_media_type) ||
        (!data && size) || size > MAX_OBJECT) return -EINVAL;
    if (size) {
        reply->output_data = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!reply->output_data) return -ENOMEM;
        memcpy(reply->output_data, data, size);
    }
    reply->output_size = size;
    strcpy(reply->output_media_type, media_type);
    return 0;
}

int antenna_fail(const char *message)
{
    if (xTaskGetCurrentTaskHandle() == worker && reply && message)
        snprintf(reply->error, sizeof(reply->error), "%s", message);
    return -EINVAL;
}

int antenna_emit(const char *name, const char *json)
{
    if (xTaskGetCurrentTaskHandle() != worker || starting || !manifest || !hooks.event ||
        !name || !*name || strlen(name) > 96) return -EINVAL;
    cJSON *value = parse_json(json);
    if (!value) return -EINVAL;
    cJSON_Delete(value);
    return hooks.event(name, json);
}

static cJSON *find_named(const char *key, const char *name)
{
    if (!name) return NULL;
    cJSON *item;
    cJSON_ArrayForEach(item, cJSON_GetObjectItemCaseSensitive(manifest, key)) {
        if (!strcmp(name, cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(item, "name")))) return item;
    }
    return NULL;
}

int antenna_channel_send(const char *name, const uint8_t *data, size_t size)
{
    if (xTaskGetCurrentTaskHandle() != worker || !hooks.channel_send ||
        !find_named("channels", name) || (!data && size)) return -EINVAL;
    return hooks.channel_send(name, data, size);
}

bool antenna_runtime_channel_policy(const char *name, antenna_channel_policy_t *policy)
{
    const cJSON *ch = find_named("channels", name);
    const char *dir = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(ch, "direction"));
    const char *overflow = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(ch, "overflow"));
    const cJSON *limit = cJSON_GetObjectItemCaseSensitive(ch, "max_frame_bytes");
    if (!policy || !dir || !cJSON_IsNumber(limit) || limit->valueint < 1 ||
        limit->valuedouble != limit->valueint) return false;
    bool duplex = strcmp(dir, "duplex") == 0;
    *policy = (antenna_channel_policy_t){
        .max_frame_bytes = (size_t)limit->valueint,
        .receive = duplex || strcmp(dir, "in") == 0,
        .send = duplex || strcmp(dir, "out") == 0,
        .drop_oldest = overflow && strcmp(overflow, "drop_oldest") == 0,
    };
    return policy->receive || policy->send;
}

uint32_t antenna_uptime_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

int antenna_finish(void)
{
    if (xTaskGetCurrentTaskHandle() != worker || !manifest || quarantined) return -EINVAL;
    completed = true;
    return 0;
}

bool antenna_runtime_completed(void) { return completed; }
bool antenna_runtime_healthy(void) { return manifest && !quarantined && !starting; }

void antenna_runtime_text_range(uintptr_t *base, size_t *size)
{
    if (base) *base = esp_elf_runtime_base(&resident);
    if (size) *size = resident.sec[ELF_SEC_TEXT].size;
}

int antenna_log(const char *line)
{
    if (!line || !hooks.log) return -EINVAL;
    hooks.log(line);
    return 0;
}

static void recover(void *unused)
{
    (void)unused;
    if (hooks.guard_fault) hooks.guard_fault();
    ESP_LOGE("antenna_runtime", "Module did not relinquish control; restarting resident firmware");
    esp_restart();
}

static void watch(const char *phase)
{
    if (hooks.phase) hooks.phase(phase);
    ESP_ERROR_CHECK(esp_timer_start_once(watchdog, 5000000));
}

static void unwatch(void)
{
    ESP_ERROR_CHECK(esp_timer_stop(watchdog));
    if (hooks.phase) hooks.phase("idle");
}

int antenna_runtime_init(const antenna_runtime_hooks_t *h)
{
    if (watchdog || !h) return -EINVAL;
    const esp_timer_create_args_t timer = {.callback = recover, .name = "module_guard"};
    int rc = esp_timer_create(&timer, &watchdog);
    if (rc) return rc;
    rc = esp_elf_register_symbol(antenna_native_symbols);
    if (rc) {
        esp_timer_delete(watchdog);
        watchdog = NULL;
        return rc;
    }
    hooks = *h;
    worker = xTaskGetCurrentTaskHandle();
    return 0;
}

static bool within(size_t offset, size_t length, size_t size)
{
    return offset <= size && length <= size - offset;
}

static const char *validate(const uint8_t *image, size_t size)
{
    static const unsigned char identity[] = {0x7f, 'E', 'L', 'F', 1, 1, 1};
    static const char profile2[] = "antenna-host@2\0antenna-s3-build@2\0esp32s3";
    static const char profile3[] = "antenna-host@2\0antenna-s3-build@3\0esp32s3";
    _Static_assert(sizeof profile2 == sizeof profile3, "Module profile notes must have equal length");
    elf32_hdr_t h;
    if (!image || size < sizeof h || size > MAX_OBJECT || (uintptr_t)image % 4) return "Invalid ELF buffer";
    memcpy(&h, image, sizeof h);
    if (memcmp(h.ident, identity, sizeof identity) || h.version != 1 || h.type != ELF_ET_DYN ||
        h.machine != 94 || !h.entry || h.ehsize != sizeof h || h.shentsize != sizeof(elf32_shdr_t) ||
        !h.shnum || h.shstrndx >= h.shnum || !within(h.shoff, h.shnum * sizeof(elf32_shdr_t), size) ||
        (h.phnum && (h.phentsize != sizeof(elf32_phdr_t) || !within(h.phoff, h.phnum * sizeof(elf32_phdr_t), size)))) {
        return "Expected Xtensa ELF32 little-endian ET_DYN module";
    }
    elf32_shdr_t strings;
    memcpy(&strings, image + h.shoff + h.shstrndx * sizeof strings, sizeof strings);
    if (strings.type != SHT_STRTAB || !within(strings.offset, strings.size, size)) return "Invalid section-name table";
    bool entry_found = false, profile_found = false;
    size_t resident_bytes = 0;
    for (unsigned i = 0; i < h.shnum; i++) {
        elf32_shdr_t s;
        memcpy(&s, image + h.shoff + i * sizeof s, sizeof s);
        if (s.type != SHT_NOBITS && !within(s.offset, s.size, size)) return "Invalid section bounds";
        if (s.name >= strings.size) return "Invalid section name";
        const char *name = (const char *)image + strings.offset + s.name;
        if (!memchr(name, 0, strings.size - s.name)) return "Unterminated section name";
        if (!strcmp(name, ".antenna")) {
            if (profile_found || s.type != SHT_PROGBITS || s.size < sizeof profile2 ||
                (memcmp(image + s.offset, profile2, sizeof profile2) &&
                 memcmp(image + s.offset, profile3, sizeof profile3))) return "Incompatible module ABI or build profile";
            for (size_t j = sizeof profile2; j < s.size; j++) {
                if (image[s.offset + j]) return "Invalid module profile padding";
            }
            profile_found = true;
        }
        if (s.flags & SHF_ALLOC) {
            if (s.size > MAX_OBJECT - resident_bytes) return "Resident module exceeds memory limit";
            resident_bytes += s.size;
            if ((s.flags & SHF_EXECINSTR) && s.type == SHT_PROGBITS && h.entry >= s.addr &&
                h.entry - s.addr < s.size) entry_found = true;
        }
    }
    if (!entry_found) return "Missing executable entry";
    return profile_found ? NULL : "Missing Antenna ABI metadata";
}

static void unload(void)
{
    cJSON_Delete(manifest);
    manifest = NULL;
    free(manifest_text);
    manifest_text = NULL;
    callbacks = (antenna_module_t){0};
    esp_elf_deinit(&resident);
    resident = (esp_elf_t){0};
    completed = false;
}

/* validate() has already checked section-table bounds. Resolve imports while
 * the previous module, its channels and its peripheral transactions are live. */
static int check_imports(const uint8_t *image, size_t size, char *error, size_t cap)
{
    elf32_hdr_t header;
    memcpy(&header, image, sizeof header);
    const unsigned dynamic_symbols = 11; /* ELF SHT_DYNSYM */
    for (unsigned i = 0; i < header.shnum; i++) {
        elf32_shdr_t table, strings;
        memcpy(&table, image + header.shoff + i * sizeof table, sizeof table);
        if (table.type != dynamic_symbols) continue;
        if (table.link >= header.shnum || table.entsize != sizeof(elf32_sym_t) ||
            table.size % sizeof(elf32_sym_t)) goto invalid;
        memcpy(&strings, image + header.shoff + table.link * sizeof strings, sizeof strings);
        if (strings.type != SHT_STRTAB || !within(strings.offset, strings.size, size)) goto invalid;
        for (size_t j = 0; j < table.size; j += sizeof(elf32_sym_t)) {
            elf32_sym_t symbol;
            memcpy(&symbol, image + table.offset + j, sizeof symbol);
            if (symbol.shndx != SHN_UNDEF || ELF_ST_BIND(symbol.info) != STB_GLOBAL) continue;
            if (symbol.name >= strings.size) goto invalid;
            const char *name = (const char *)image + strings.offset + symbol.name;
            if (!memchr(name, 0, strings.size - symbol.name)) goto invalid;
            if (*name && !esp_elf_find_symbol(name)) {
                snprintf(error, cap, "Missing native import: %.92s", name);
                return -ENOSYS;
            }
        }
    }
    return 0;
invalid:
    snprintf(error, cap, "Invalid ELF dynamic import table");
    return -EINVAL;
}

static void quarantine(void)
{
    quarantined = true;
    ESP_ERROR_CHECK(esp_timer_start_once(watchdog, 400000));
}

int antenna_runtime_stop(char *error, size_t cap)
{
    if (!error || !cap || !watchdog || quarantined) return -EINVAL;
    error[0] = 0;
    if (!manifest) return 0;
    if (hooks.quiesce) hooks.quiesce();
    watch("stop");
    int rc = callbacks.stop ? callbacks.stop() : 0;
    if (!rc) {
        unload();
        unwatch();
        if (hooks.module_owns_led) hooks.module_owns_led(false);
    } else {
        ESP_ERROR_CHECK(esp_timer_stop(watchdog));
        snprintf(error, cap, "Module stop failed (%d); restarting firmware", rc);
        quarantine();
    }
    return rc;
}

static int capture_status(int argc, char **argv)
{
    entry_status = original_entry(argc, argv);
    return entry_status;
}

int antenna_runtime_deploy(const uint8_t *image, size_t size, char *error, size_t cap)
{
    if (!error || !cap) return -EINVAL;
    error[0] = 0;
    if (!watchdog || quarantined) {
        snprintf(error, cap, "Runtime unavailable");
        return -EBUSY;
    }
    const char *invalid = validate(image, size);
    if (invalid) {
        snprintf(error, cap, "%s", invalid);
        return -EINVAL;
    }
    int rc = check_imports(image, size, error, cap);
    if (rc) return rc;
    esp_elf_t candidate = {0};
    rc = esp_elf_init(&candidate);
    if (!rc) rc = esp_elf_relocate(&candidate, image, size);
    if (rc) {
        snprintf(error, cap, "ELF relocation failed (%d); check symbols and memory", rc);
        esp_elf_deinit(&candidate);
        return rc;
    }
    if (manifest) {
        rc = antenna_runtime_stop(error, cap);
        if (rc) {
            esp_elf_deinit(&candidate);
            return rc;
        }
    }
    resident = candidate;
    original_entry = resident.entry;
    resident.entry = capture_status;
    char name[] = "antenna";
    char *argv[] = {name, NULL};
    starting = true;
    entry_status = -EINVAL;
    /* esp_elf_request runs native constructors before calling app_main. */
    if (hooks.module_owns_led) hooks.module_owns_led(true);
    watch("init");
    rc = esp_elf_request(&resident, 0, 1, argv);
    resident.entry = original_entry;
    original_entry = NULL;
    starting = false;
    if (!rc) rc = entry_status;
    if (!rc && !manifest) rc = -EINVAL;
    unwatch();
    if (rc) {
        snprintf(error, cap, "Module initialization or callback registration failed (%d)", rc);
        if (manifest) {
            char stop_error[128];
            if (antenna_runtime_stop(stop_error, sizeof stop_error)) snprintf(error, cap, "%s", stop_error);
        } else {
            /* Native tasks or DMA may already reference unregistered module code. */
            if (hooks.phase) hooks.phase("init");
            quarantine();
        }
    }
    return rc;
}

const char *antenna_runtime_manifest(void)
{
    return manifest_text;
}

int antenna_runtime_invoke(const char *operation, const char *args, const antenna_buffer_t *inputs,
                          size_t count, antenna_reply_t *result)
{
    if (!result) return -EINVAL;
    *result = (antenna_reply_t){0};
    if (quarantined || completed || !find_named("operations", operation) || (!inputs && count)) {
        snprintf(result->error, sizeof result->error, "Operation unavailable");
        return -EINVAL;
    }
    arguments = parse_json(args);
    if (!cJSON_IsObject(arguments)) {
        cJSON_Delete(arguments);
        arguments = NULL;
        snprintf(result->error, sizeof result->error, "Expected a JSON object");
        return -EINVAL;
    }
    reply = result;
    argument_text = args;
    watch("invoke");
    int rc = callbacks.invoke(operation, inputs, count);
    unwatch();
    reply = NULL;
    argument_text = NULL;
    cJSON_Delete(arguments);
    arguments = NULL;
    if (!rc && !result->value_json) {
        result->value_json = strdup("null");
        if (!result->value_json) rc = -ENOMEM;
    }
    if (rc && !result->error[0]) snprintf(result->error, sizeof result->error, "Operation returned %d", rc);
    return rc;
}

void antenna_runtime_reply_free(antenna_reply_t *result)
{
    if (result) {
        free(result->value_json);
        heap_caps_free(result->output_data);
        *result = (antenna_reply_t){0};
    }
}

void antenna_runtime_tick(void)
{
    if (callbacks.tick && !quarantined && !completed) {
        watch("tick");
        callbacks.tick(antenna_uptime_ms());
        unwatch();
    }
}

int antenna_runtime_channel(const char *name, int action, const uint8_t *data, size_t len)
{
    if (quarantined || (completed && action != ANTENNA_CHANNEL_CLOSE) ||
        !find_named("channels", name) || !callbacks.channel) return -EINVAL;
    watch("channel");
    int rc = callbacks.channel(name, action, data, len);
    unwatch();
    return rc;
}
