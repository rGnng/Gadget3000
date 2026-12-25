#pragma once

#include "esp_err.h"
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Load /sdcard/Gadget3000/config.json into g3k_state_get().
 * Returns ESP_OK if loaded, ESP_ERR_NOT_FOUND if file does not exist yet. */
esp_err_t g3k_sd_config_load(void);

/* Atomically write g3k_state_get() to /sdcard/Gadget3000/config.json. */
esp_err_t g3k_sd_config_save(void);

/* Returns true if /sdcard/Gadget3000/config.json currently exists on SD. */
bool      g3k_sd_config_exists(void);

#ifdef __cplusplus
}
#endif
