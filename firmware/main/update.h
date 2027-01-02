#pragma once
#include <stdbool.h>
#include <stdint.h>

/* Wi-Fi update (see update.c). Safe to call from any task; ignored while one runs. */
void update_start(void);          /* restarts into update-only mode, which then runs it */
bool update_busy(void);
bool update_mode_requested(void); /* main.c, once at start: true = this start is update-only (flag cleared) */
bool update_mode(void);           /* this start is update-only */
/* Call once the ball has started everything: keeps new firmware after an OTA. */
void update_confirm_boot(void);
