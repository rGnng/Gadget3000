#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Starts a lightweight USB-CDC console listener accepting "launcher" for remote Tab5Launcher handover */
esp_err_t hal_launcher_init(void);

/* Sets boot partition back to Tab5Launcher factory slot and restarts */
void hal_launcher_return(void);

#ifdef __cplusplus
}
#endif
