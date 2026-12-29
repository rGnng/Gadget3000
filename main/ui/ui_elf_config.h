#pragma once

#include <stdbool.h>
#include <stdint.h>

/* The runner owns the cooperative pause. Back returns to its system menu. */
bool ui_elf_config_open(void (*back)(void));
void ui_elf_config_close(void);
bool ui_elf_config_key(uint32_t key, uint8_t mod, uint8_t hid);
