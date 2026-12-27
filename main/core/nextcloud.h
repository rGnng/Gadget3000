#pragma once

#include "esp_err.h"
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t g3k_nextcloud_init(void);

/* Notify auto-sync engine that local files under /sdcard/Gadget3000 changed */
void g3k_nextcloud_notify_dirty(void);

/* True while a WebDAV sync/test/upload job is actively running */
bool g3k_nextcloud_is_busy(void);

/* Asynchronous operations (safe to call from LVGL UI callbacks) */
esp_err_t g3k_nextcloud_test_async(void);
esp_err_t g3k_nextcloud_sync_async(void);
esp_err_t g3k_nextcloud_upload_file_async(const char *local_path);

#ifdef __cplusplus
}
#endif
