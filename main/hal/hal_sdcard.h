#pragma once

#include "esp_err.h"
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t hal_sdcard_mount(void);
esp_err_t hal_sdcard_unmount(void);
esp_err_t hal_sdcard_refresh_stats(void);
bool      hal_sdcard_is_mounted(void);
void      hal_sdcard_ensure_default_dirs(void);
void      hal_sdcard_start_monitor(void);

#ifdef __cplusplus
}
#endif
