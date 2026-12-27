#pragma once

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

extern const lv_image_dsc_t g3k_key_icon_up_down;
extern const lv_image_dsc_t g3k_key_icon_left_right;
extern const lv_image_dsc_t g3k_key_icon_arrows;
extern const lv_image_dsc_t g3k_key_icon_left;
extern const lv_image_dsc_t g3k_key_icon_enter;
extern const lv_image_dsc_t g3k_key_icon_esc;
extern const lv_image_dsc_t g3k_key_icon_tab;
extern const lv_image_dsc_t g3k_key_icon_space;
extern const lv_image_dsc_t g3k_key_icon_c;
extern const lv_image_dsc_t g3k_key_icon_alt_z;
extern const lv_image_dsc_t g3k_key_icon_alt_q;
extern const lv_image_dsc_t g3k_key_icon_ctrl_s;
extern const lv_image_dsc_t g3k_key_icon_num;
extern const lv_image_dsc_t g3k_key_icon_brackets;
extern const lv_image_dsc_t g3k_key_icon_ctrl_brackets;
extern const lv_image_dsc_t g3k_key_icon_alt_brackets;
extern const lv_image_dsc_t g3k_key_icon_del;
extern const lv_image_dsc_t g3k_key_icon_f;
extern const lv_image_dsc_t g3k_key_icon_n;
extern const lv_image_dsc_t g3k_key_icon_r;
extern const lv_image_dsc_t g3k_key_icon_t;
extern const lv_image_dsc_t g3k_key_icon_slash;

/* Lookup keycap SVG bitmap by canonical hint key string (e.g. "Up/Down", "Enter", "C") */
const lv_image_dsc_t *ui_key_icon_for(const char *key);

#ifdef __cplusplus
}
#endif
