#pragma once

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

void app_files_set_next_dir(const char *dir);
void app_files_create(lv_obj_t *parent);
void app_files_destroy(void);

#ifdef __cplusplus
}
#endif
