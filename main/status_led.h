#pragma once

#include <stdbool.h>

/* All status transitions run on the application worker. */
void status_led_module_ownership(bool module_owns_led);
void status_led_elf_pending(bool pending);
void status_led_tick(void);
