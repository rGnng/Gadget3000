#pragma once

#include "lvgl.h"
#include "core/g3k_elf_sdk.h"

#ifdef __cplusplus
extern "C" {
#endif

void app_elf_create(lv_obj_t *parent, const char *elf_path);
void app_elf_destroy(void);
bool app_elf_is_running(void);

/* Read embedded .g3k_meta section from an ELF32 file header without loading the app */
bool app_elf_read_meta(const char *elf_path, g3k_elf_meta_t *out);

#ifdef __cplusplus
}
#endif
