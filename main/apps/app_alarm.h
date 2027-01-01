#pragma once

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

void app_alarm_create(lv_obj_t *parent);
void app_alarm_destroy(void);

#ifdef __cplusplus
}
#endif
