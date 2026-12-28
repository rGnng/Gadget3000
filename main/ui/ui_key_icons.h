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
extern const lv_image_dsc_t g3k_key_icon_gp_up_down;
extern const lv_image_dsc_t g3k_key_icon_gp_left_right;
extern const lv_image_dsc_t g3k_key_icon_gp_dpad;
extern const lv_image_dsc_t g3k_key_icon_gp_left;
extern const lv_image_dsc_t g3k_key_icon_gp_a;
extern const lv_image_dsc_t g3k_key_icon_gp_b;
extern const lv_image_dsc_t g3k_key_icon_gp_x;
extern const lv_image_dsc_t g3k_key_icon_gp_y;
extern const lv_image_dsc_t g3k_key_icon_gp_lr;
extern const lv_image_dsc_t g3k_key_icon_gp_l2r2;
extern const lv_image_dsc_t g3k_key_icon_gp_start;
extern const lv_image_dsc_t g3k_key_icon_gp_select;

/* Lookup keycap SVG bitmap by canonical hint key string (e.g. "Up/Down", "Enter", "C") */
const lv_image_dsc_t *ui_key_icon_for(const char *key);
/* Mode-aware lookup: returns gamepad button SVG when gamepad_mode=true, else keyboard keycap */
const lv_image_dsc_t *ui_key_icon_for_mode(const char *key, bool gamepad_mode);

#ifdef __cplusplus
}
#endif
