#pragma once

#include "esp_err.h"
#include "core/sys_state.h"
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t g3k_nextcloud_init(void);

/* Resolve canonical Nextcloud User ID via OCS (/ocs/v2.php/cloud/user?format=json).
 * Necessary when the user configures a login email instead of their Nextcloud UID.
 * Cached in RAM per (url, username); falls back to nc->username on error. */
void g3k_nextcloud_resolve_dav_user(const g3k_nextcloud_state_t *nc,
                                    char *out_user, size_t out_sz);

/* Notify auto-sync engine that local files under /sdcard/Gadget3000 changed */
void g3k_nextcloud_notify_dirty(void);

/* Notify auto-sync engine that server files may have changed (from notify_push / wake) */
void g3k_nextcloud_notify_remote_change(void);

/* True while a WebDAV sync/test/upload/download job is actively running */
bool g3k_nextcloud_is_busy(void);

/* Current notify_push status string ("Live", "Connecting", "Paused", "Unavailable", "Off") */
const char *g3k_nextcloud_push_status(void);

/* Asynchronous operations (safe to call from LVGL UI callbacks) */
esp_err_t g3k_nextcloud_sync_async(void);
esp_err_t g3k_nextcloud_upload_file_async(const char *local_path);

#ifdef __cplusplus
}
#endif
