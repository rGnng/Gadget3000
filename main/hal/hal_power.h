#pragma once

#include <time.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Initializes INA226 (0x41) battery monitor and RX8130CE (0x32) RTC on Tab5 internal I2C bus */
esp_err_t hal_power_init(void);

/* Poll battery voltage/current/SOC into g3k_state */
esp_err_t hal_power_update_battery(void);

/* Read/write RX8130CE hardware RTC and sync with system clock */
esp_err_t hal_rtc_read(struct tm *out_tm);
esp_err_t hal_rtc_write(const struct tm *tm_val);
void      hal_rtc_apply_timezone(const char *posix_tz);

#ifdef __cplusplus
}
#endif
