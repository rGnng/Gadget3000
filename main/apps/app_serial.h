#pragma once

#include <stdbool.h>
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

void app_serial_set_next_transport(bool use_ble);
void app_serial_create(lv_obj_t *parent);
void app_serial_destroy(void);

#ifdef __cplusplus
}
#endif
