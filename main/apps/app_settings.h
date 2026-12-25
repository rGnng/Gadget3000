#pragma once

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

void app_settings_set_next_tab(int tab_idx);
void app_settings_create(lv_obj_t *parent);
void app_settings_destroy(void);

#ifdef __cplusplus
}
#endif
