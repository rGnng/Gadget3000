#pragma once

#include "esp_err.h"
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t hal_sdcard_mount(void);
esp_err_t hal_sdcard_unmount(void);
esp_err_t hal_sdcard_refresh_stats(void);
bool      hal_sdcard_is_mounted(void);
void      hal_sdcard_ensure_default_dirs(void);
void      hal_sdcard_start_monitor(void);

/* Reserve a unique collision-free DCIM filename (<prefix>_YYYYMMDD_HHMMSS[_N].<ext>),
 * write and fsync all bytes, unlink partial output on error, and optionally return the filename. */
bool      hal_sdcard_save_dcim_file(const char *prefix, const char *ext,
                                    const void *data, size_t len,
                                    char *out_fname, size_t fname_sz);

#ifdef __cplusplus
}
#endif
