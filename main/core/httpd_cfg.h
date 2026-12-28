#pragma once

#include "core/g3k_elf_sdk.h"
#include "esp_err.h"
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Start / stop the Gadget3000 unified HTTP :80 configuration server */
esp_err_t g3k_httpd_start(void);
void      g3k_httpd_stop(void);
bool      g3k_httpd_is_running(void);

/* Register / unregister the currently running app's configuration provider.
 * Thread-safe: unregister blocks until any in-flight HTTP request completes. */
void      g3k_cfg_register(const g3k_cfg_provider_t *provider);
void      g3k_cfg_unregister(void);
bool      g3k_cfg_has_active(void);

#ifdef __cplusplus
}
#endif
