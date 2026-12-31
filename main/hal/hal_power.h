#pragma once

#include <time.h>
#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    HAL_PWR_AWAKE = 0,
    HAL_PWR_DIMMED,
    HAL_PWR_SLEEP,
} hal_pwr_state_t;

typedef void (*hal_pwr_state_cb_t)(hal_pwr_state_t state);

/* Initializes INA226 (0x41) battery monitor, RX8130CE (0x32) RTC, and idle power manager */
esp_err_t hal_power_init(void);

/* Poll battery voltage/current/SOC into g3k_state */
esp_err_t hal_power_update_battery(void);

/* Idle dim / sleep / power-off tracking */
void            hal_power_note_activity(void);
uint32_t        hal_power_idle_ms(void);
bool            hal_power_wake_if_asleep(void); /* Returns true if waking from SLEEP (consume wake event) */
void            hal_power_set_idle_inhibit(bool inhibit);
bool            hal_power_is_idle_inhibited(void);
hal_pwr_state_t hal_power_get_state(void);
void            hal_power_set_state(hal_pwr_state_t state);
void            hal_power_sleep_manual(void);
void            hal_power_set_state_cb(hal_pwr_state_cb_t cb);
void            hal_power_shutdown(void);

/* Tab5 backlight PWM flickers below ~46-50%; floor hardware PWM at 50% when on,
 * and compress display contrast/luminance below 50% with zero overhead at >= 50%. */
#define HAL_BACKLIGHT_PWM_MIN 50

/* Prepare contrast scale before first frame (without turning backlight on yet) */
void     hal_power_prepare_brightness(int brightness_pct);
/* Apply effective brightness (0 = off, 1..100 = on). Returns true if contrast scale changed. */
bool     hal_power_apply_brightness(int brightness_pct);
/* 5-bit fixed-point contrast scale (32 = 100% bypass / zero overhead, 8..31 = compressed) */
uint32_t hal_power_get_contrast_scale5(void);

/* Read/write RX8130CE hardware RTC and sync with system clock */
esp_err_t hal_rtc_read(struct tm *out_tm);
esp_err_t hal_rtc_write(const struct tm *tm_val);
void      hal_rtc_apply_timezone(const char *posix_tz);

#ifdef __cplusplus
}
#endif
