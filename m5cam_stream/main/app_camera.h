#pragma once

#include <stdbool.h>
#include "esp_err.h"
#include "app_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/* M5Stack Timer Camera F (U082-F, OV3660) pins */
#define CAM_PIN_PWDN    (-1)
#define CAM_PIN_RESET   15
#define CAM_PIN_XCLK    27
#define CAM_PIN_SIOD    25
#define CAM_PIN_SIOC    23
#define CAM_PIN_D7      19
#define CAM_PIN_D6      36
#define CAM_PIN_D5      18
#define CAM_PIN_D4      39
#define CAM_PIN_D3      5
#define CAM_PIN_D2      34
#define CAM_PIN_D1      35
#define CAM_PIN_D0      32
#define CAM_PIN_VSYNC   22
#define CAM_PIN_HREF    26
#define CAM_PIN_PCLK    21

#define BOARD_PIN_BAT_HOLD 33
#define BOARD_PIN_LED      2

void      app_board_init(void);
void      app_board_set_led(bool on);
bool      app_board_is_shutting_down(void);
void      app_board_power_off(void);
esp_err_t app_camera_init(const app_cfg_t *cfg);
esp_err_t app_camera_apply_cfg(const app_cfg_t *cfg);
bool      app_camera_is_ready(void);
const char *app_camera_sensor_name(void);

#ifdef __cplusplus
}
#endif
