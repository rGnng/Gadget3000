#pragma once

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Starts the lightweight USB-CDC debug/test command console */
esp_err_t hal_launcher_init(void);

/* Switches boot partition to the 1.5MB factory Wi-Fi OTA stub and restarts */
void      hal_ota_enter_stub(void);

/* Quiesces AHB/SDIO masters and triggers a full ESP32-P4 digital system reset
 * via LP_WDT (avoids SW_CPU_RESET AHB-to-AXI bus deadlock on I2S/SDMMC). */
void      hal_system_restart(bool quiesce_wifi);

#ifdef __cplusplus
}
#endif
