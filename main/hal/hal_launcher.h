#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Starts the lightweight USB-CDC debug/test command console */
esp_err_t hal_launcher_init(void);

/* Switches boot partition to the 1.5MB factory Wi-Fi OTA stub and restarts */
void      hal_ota_enter_stub(void);

#ifdef __cplusplus
}
#endif
