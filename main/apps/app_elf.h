#pragma once

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

void app_elf_create(lv_obj_t *parent, const char *elf_path);
void app_elf_destroy(void);

#ifdef __cplusplus
}
#endif
