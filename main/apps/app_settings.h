#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Embedded Settings panel (Column 3 directly on the Home screen) */
void app_settings_embed_create(lv_obj_t *parent, void (*on_focus_cb)(void), void (*on_leave_cb)(void));
void app_settings_embed_destroy(void);
void app_settings_embed_set_tab(int tab_idx);
void app_settings_embed_set_focused(bool focused);
bool app_settings_embed_is_focused(void);
bool app_settings_embed_has_modal(void);
bool app_settings_embed_handle_key(uint32_t lv_key, uint8_t mod, uint8_t hid);
void app_settings_embed_update_hints(void);

#ifdef __cplusplus
}
#endif
