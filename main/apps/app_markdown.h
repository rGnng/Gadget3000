#pragma once

#include <stdbool.h>
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

void app_markdown_set_next_mode(bool table_mode);
void app_markdown_create(lv_obj_t *parent, const char *open_path);
void app_markdown_destroy(void);
// Called under the display lock, with both paths in the same directory.
bool app_markdown_busy(void);
bool app_markdown_has_path(const char *path);
void app_markdown_retarget(const char *from, const char *to);

#ifdef __cplusplus
}
#endif
