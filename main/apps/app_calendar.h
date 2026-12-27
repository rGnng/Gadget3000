#pragma once

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

void app_calendar_create(lv_obj_t *parent);
void app_calendar_destroy(void);

#ifdef __cplusplus
}
#endif
