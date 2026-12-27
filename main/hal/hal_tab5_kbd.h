#pragma once

#include "esp_err.h"
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* M5Stack Tab5 Keyboard (M5STACK-A164, I2C 0x6D on Ext.Port1 GPIO0/1 + INT GPIO50) */
esp_err_t hal_tab5_kbd_init(void);
bool      hal_tab5_kbd_is_attached(void);
esp_err_t hal_tab5_kbd_set_brightness(uint8_t pct);

#ifdef __cplusplus
}
#endif
