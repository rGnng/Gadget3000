#pragma once

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*g3k_nc_push_cb_t)(void);

/* Start background Nextcloud notify_push WebSocket listener.
 * Automatically pauses/disconnects when screen sleeps, ELF apps run, Wi-Fi drops,
 * or auto_sync is disabled, and invokes on_file_notify() on server file changes
 * (and once upon waking from sleep/ELF) so the sync engine can check remote_dir ETag. */
esp_err_t g3k_nc_push_start(g3k_nc_push_cb_t on_file_notify);

/* Wake the push task immediately (e.g. when Nextcloud settings or power state change) */
void g3k_nc_push_poke(void);

/* Human-readable short status for Settings UI ("Live", "Connecting", "Paused", "Unavailable", "Off") */
const char *g3k_nc_push_status(void);

#ifdef __cplusplus
}
#endif
