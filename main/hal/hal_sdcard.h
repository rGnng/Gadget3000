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

/* Reference-counted SD I/O guard: returns false if SD is offline or unmounting.
 * Teardown waits for active guards to drain before releasing SPI3. */
bool      hal_sdcard_io_begin(void);
void      hal_sdcard_io_end(void);

/* Coarse-grained file operation lock (priority-inheriting mutex) to keep whole-file
 * writes/fsyncs from interleaving with background sync reads or monitor probes. */
bool      hal_sdcard_op_lock(uint32_t timeout_ms);
void      hal_sdcard_op_unlock(void);

/* Reserve a unique collision-free DCIM filename (<prefix>_YYYYMMDD_HHMMSS[_N].<ext>),
 * write and fsync all bytes, unlink partial output on error, and optionally return the filename. */
bool      hal_sdcard_save_dcim_file(const char *prefix, const char *ext,
                                    const void *data, size_t len,
                                    char *out_fname, size_t fname_sz);

/* Atomically replace a file on SD using exclusive unique staging/backup names so a
 * short write or rename failure never destroys the previous good file or user siblings. */
bool      hal_sdcard_write_file_atomic(const char *path, const void *data, size_t len);

#ifdef __cplusplus
}
#endif
