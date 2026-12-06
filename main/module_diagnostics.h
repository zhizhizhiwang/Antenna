#pragma once
#include "cJSON.h"
#include "module_store.h"

/* Initialise once on the app worker, after the store has opened. */
void module_diag_init(const char *boot);
void module_diag_prepare(const module_slot_t *module, const char *job, const char *stored_id);
void module_diag_live(const module_slot_t *module, const char *job);
void module_diag_stored(const char *stored_id);
void module_diag_job(const char *job);
void module_diag_phase(const char *name);
void module_diag_guard(void);
void module_diag_log(const char *line);
cJSON *module_diag_pop(void);
cJSON *module_diag_crash(void);
