#pragma once

#include <stdbool.h>
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

void app_markdown_set_next_mode(bool table_mode);
void app_markdown_create(lv_obj_t *parent, const char *open_path);
void app_markdown_destroy(void);

#ifdef __cplusplus
}
#endif
