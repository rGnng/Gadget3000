#pragma once

#include "core/g3k_elf_sdk.h"
#include "esp_err.h"
#include "sdkconfig.h"
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifdef CONFIG_G3K_WEB_PORTAL
/* Start / stop the Gadget3000 unified HTTP :80 configuration server */
esp_err_t g3k_httpd_start(void);
void      g3k_httpd_stop(void);
bool      g3k_httpd_is_running(void);
#endif

/* Register / unregister the currently running app's configuration provider.
 * Initialize once at boot, before starting the UI and wireless tasks. */
void      g3k_cfg_init(void);
void      g3k_cfg_register(const g3k_cfg_provider_t *provider);
void      g3k_cfg_unregister(void);
bool      g3k_cfg_has_active(void);

/* A non-NULL result pins the provider until release. Never retain ELF pointers
 * after release or hold this lock while waiting for user input. */
const g3k_cfg_provider_t *g3k_cfg_acquire(uint32_t *generation);
void g3k_cfg_release(void);

#ifdef __cplusplus
}
#endif
