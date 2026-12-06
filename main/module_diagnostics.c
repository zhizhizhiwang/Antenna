#include "module_diagnostics.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include "antenna_runtime.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_private/panic_internal.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "xtensa_context.h"

#define TRACE_MAGIC 0x41445432u
#define LINES 8
#define LINE_CAP 128
enum phase { IDLE, INIT, STOP, INVOKE, TICK, CHANNEL };
static const char *const phases[] = {"idle","init","stop","invoke","tick","channel"};
typedef struct {
    uint32_t magic, guard, phase, text_start, text_size;
    char boot[37], deployment[MODULE_ID_CAP], artifact[MODULE_ID_CAP], job[MODULE_ID_CAP];
    char stored_id[MODULE_ID_CAP];
    uint32_t faulted, core, worker_fault, pc, caller, line_counter;
    char lines[LINES][LINE_CAP];
} crash_trace_t;
static RTC_NOINIT_ATTR crash_trace_t trace;
static struct {
    crash_trace_t trace;
    uint32_t reason;
} last;
static module_slot_t next_identity;
static char next_job[MODULE_ID_CAP], next_stored[MODULE_ID_CAP], activation_job[MODULE_ID_CAP];
static TaskHandle_t app_task;
static vprintf_like_t original_log = vprintf;
static portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
typedef struct { char job[MODULE_ID_CAP], line[LINE_CAP]; int64_t uptime; } notice_t;
static notice_t pending[LINES];
static unsigned read_index, write_index;

/* Panic-time hook on the pinned ESP-IDF target. Registers only, without
 * touching arbitrary (possibly damaged or inaccessible) stack memory. */
void __real_esp_panic_handler(panic_info_t *info);
void IRAM_ATTR __wrap_esp_panic_handler(panic_info_t *info)
{
    if (trace.magic == TRACE_MAGIC && info && info->frame) {
        const XtExcFrame *regs = info->frame;
        trace.core = (uint32_t)info->core;
        trace.worker_fault = info->core == 1 && xTaskGetCurrentTaskHandle() == app_task;
        trace.pc = (uint32_t)info->addr;
        if (!trace.pc) trace.pc = regs->pc;
        trace.caller = regs->a0 ? ((regs->a0 & 0x3fffffffU) | 0x40000000U) : 0;
        trace.faulted = 1;
    }
    __real_esp_panic_handler(info);
}

static bool inside_module(uint32_t pc)
{
    return pc >= trace.text_start && pc - trace.text_start < trace.text_size;
}

void module_diag_guard(void)
{
    /* The esp_timer callback may execute while the module worker is wedged. */
    trace.guard = 1;
}

static int capture_log(const char *fmt, va_list ap)
{
    if (trace.phase != IDLE && xTaskGetCurrentTaskHandle() == app_task) {
        va_list copy;
        char text[LINE_CAP];
        va_copy(copy,ap);
        vsnprintf(text,sizeof(text),fmt,copy);
        va_end(copy);
        module_diag_log(text);
    }
    return original_log(fmt,ap);
}

static bool crash_reset(esp_reset_reason_t reason)
{
    return reason == ESP_RST_PANIC || reason == ESP_RST_TASK_WDT || reason == ESP_RST_INT_WDT ||
           reason == ESP_RST_WDT || reason == ESP_RST_CPU_LOCKUP;
}

void module_diag_init(const char *boot)
{
    esp_reset_reason_t reason = esp_reset_reason();
    module_meta_get("last_crash",&last,sizeof(last));
    bool guard = trace.guard == 1 && reason == ESP_RST_SW;
    bool in_callback = trace.phase > IDLE && trace.phase <= CHANNEL;
    bool module_pc = trace.faulted == 1 && (inside_module(trace.pc) || inside_module(trace.caller));
    bool worker_fault = trace.faulted == 1 && trace.worker_fault && in_callback;
    if (trace.magic == TRACE_MAGIC && trace.deployment[0] &&
        (guard || (crash_reset(reason) && (module_pc || worker_fault)))) {
        last.trace = trace;
        last.reason = reason;
        module_meta_set("last_crash",&last,sizeof(last));
        module_store_quarantine(trace.stored_id[0] ? trace.stored_id : trace.deployment);
    }
    memset(&trace,0,sizeof(trace));
    strlcpy(trace.boot,boot,sizeof(trace.boot));
    trace.magic = TRACE_MAGIC;
    app_task = xTaskGetCurrentTaskHandle();
    original_log = esp_log_set_vprintf(capture_log);
}

void module_diag_prepare(const module_slot_t *m,const char *job,const char *stored_id)
{
    next_identity = m ? *m : (module_slot_t){0};
    strlcpy(next_job,job ? job : "",sizeof(next_job));
    strlcpy(next_stored,stored_id ? stored_id : "",sizeof(next_stored));
}

void module_diag_live(const module_slot_t *m,const char *job)
{
    if (!m || strcmp(trace.deployment,m->deployment)) {
        trace.line_counter = 0;
        trace.text_start = trace.text_size = 0;
        trace.stored_id[0] = 0;
    }
    strlcpy(trace.deployment,m ? m->deployment : "",sizeof(trace.deployment));
    strlcpy(trace.artifact,m ? m->artifact : "",sizeof(trace.artifact));
    strlcpy(activation_job,job ? job : "",sizeof(activation_job));
    strlcpy(trace.job,activation_job,sizeof(trace.job));
}

void module_diag_job(const char *job) { strlcpy(trace.job,job ? job : activation_job,sizeof(trace.job)); }

void module_diag_stored(const char *stored_id)
{
    strlcpy(trace.stored_id,stored_id,sizeof(trace.stored_id));
}

void module_diag_phase(const char *name)
{
    for (unsigned i=0; i<sizeof(phases)/sizeof(phases[0]); i++) {
        if (strcmp(name,phases[i])) continue;
        if (i == INIT && *next_identity.deployment) {
            module_diag_live(&next_identity,next_job);
            strlcpy(trace.stored_id,next_stored,sizeof(trace.stored_id));
            uintptr_t base; size_t size;
            antenna_runtime_text_range(&base,&size);
            trace.text_start = base;
            trace.text_size = size;
            next_identity = (module_slot_t){0};
        }
        trace.phase = i;
        return;
    }
}

void module_diag_log(const char *raw)
{
    if (!raw || !*raw || !trace.deployment[0]) return;
    char line[LINE_CAP];
    size_t n=0;
    for (; raw[n] && n+1<sizeof(line); n++) {
        unsigned char c = raw[n];
        line[n] = c < 32 || c == 127 ? ' ' : (char)c;
    }
    while (n && line[n-1]==' ') n--;
    line[n]=0;
    if (!n) return;
    for (const char *p=line; *p; p++) {
        if (!strncasecmp(p,"authorization",13) || !strncasecmp(p,"bearer ",7) ||
            !strncasecmp(p,"password",8) || !strncasecmp(p,"token",5)) {
            strcpy(line,"[redacted]");
            break;
        }
    }
    int64_t now = esp_timer_get_time()/1000;
    portENTER_CRITICAL(&lock);
    strlcpy(trace.lines[trace.line_counter++ % LINES],line,LINE_CAP);
    if (trace.job[0]) {
        notice_t *nptr=&pending[write_index++ % LINES];
        strlcpy(nptr->job,trace.job,sizeof(nptr->job));
        strlcpy(nptr->line,line,sizeof(nptr->line));
        nptr->uptime=now;
        if (write_index-read_index>LINES) read_index=write_index-LINES;
    }
    portEXIT_CRITICAL(&lock);
}

cJSON *module_diag_pop(void)
{
    notice_t n;
    portENTER_CRITICAL(&lock);
    bool found=read_index!=write_index;
    if (found) n=pending[read_index++ % LINES];
    portEXIT_CRITICAL(&lock);
    if (!found) return NULL;
    cJSON *m=cJSON_CreateObject();
    cJSON_AddStringToObject(m,"job_id",n.job);
    cJSON_AddStringToObject(m,"level","info");
    cJSON_AddStringToObject(m,"message",n.line);
    cJSON_AddNumberToObject(m,"uptime_ms",(double)n.uptime);
    return m;
}

cJSON *module_diag_crash(void)
{
    const crash_trace_t *t=&last.trace;
    if (t->magic != TRACE_MAGIC) return cJSON_CreateNull();
    cJSON *m=cJSON_CreateObject(), *pcs=cJSON_AddArrayToObject(m,"pcs");
    cJSON_AddStringToObject(m,"boot_id",t->boot);
    cJSON_AddStringToObject(m,"deployment_id",t->deployment);
    cJSON_AddStringToObject(m,"artifact_id",t->artifact);
    cJSON_AddStringToObject(m,"job_id",t->job);
    cJSON_AddStringToObject(m,"phase",t->phase<=CHANNEL ? phases[t->phase] : "unknown");
    cJSON_AddNumberToObject(m,"reset_reason",last.reason);
    cJSON_AddStringToObject(m,"reason",t->guard ? "module_guard" : "panic");
    cJSON_AddNumberToObject(m,"text_base",t->text_start);
    if (t->pc) cJSON_AddItemToArray(pcs,cJSON_CreateNumber(t->pc));
    if (t->caller) cJSON_AddItemToArray(pcs,cJSON_CreateNumber(t->caller));
    cJSON *lines=cJSON_AddArrayToObject(m,"log_tail");
    unsigned count=t->line_counter<LINES ? t->line_counter : LINES;
    for (unsigned i=0;i<count;i++) cJSON_AddItemToArray(lines,cJSON_CreateString(t->lines[(t->line_counter-count+i)%LINES]));
    return m;
}
