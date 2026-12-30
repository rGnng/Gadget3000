#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "lvgl.h"

/* Standalone modal (kept for unit tests) or embedded inline in the ELF APP menu tab. */
bool ui_elf_config_open(void (*back)(void));
bool ui_elf_config_embed_open(lv_obj_t *parent, void (*on_resume)(void), void (*on_exit)(void));
void ui_elf_config_close(void);
bool ui_elf_config_key(uint32_t key, uint8_t mod, uint8_t hid);
bool ui_elf_config_has_modal(void);
