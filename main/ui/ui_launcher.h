#pragma once

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

void ui_launcher_create(lv_obj_t *parent);
void ui_launcher_destroy(void);
void ui_launcher_focus_settings(int tab_idx);

#ifdef __cplusplus
}
#endif
