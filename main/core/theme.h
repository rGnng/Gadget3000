#pragma once

#include "lvgl.h"
#include "app_config.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    lv_color_t bg;
    lv_color_t surface;
    lv_color_t panel;
    lv_color_t panel_alt;
    lv_color_t bar;
    lv_color_t bar_text;
    lv_color_t bar_muted;
    lv_color_t border;
    lv_color_t border_strong;
    lv_color_t text;
    lv_color_t text_muted;
    lv_color_t text_dim;
    lv_color_t sel_bg;
    lv_color_t focus_bg;
    lv_color_t focus_fg;
    lv_color_t focus_muted;
    lv_color_t accent;
    lv_color_t accent_fg;
    lv_color_t success;
    lv_color_t warn;
    lv_color_t danger;
    lv_color_t term_bg;
    lv_color_t term_fg;
    lv_color_t ctx_bg;
    lv_color_t ctx_border;
} g3k_palette_t;

void                 g3k_theme_init(lv_display_t *disp);
void                 g3k_theme_set(g3k_theme_id_t theme_id);
g3k_theme_id_t       g3k_theme_get(void);
const g3k_palette_t *g3k_theme_palette(void);

/* Live palette macros (strict square geometry, Gray & Aqua themes) */
#define G3K_COL_BG            (g3k_theme_palette()->bg)
#define G3K_COL_SURFACE       (g3k_theme_palette()->surface)
#define G3K_COL_PANEL         (g3k_theme_palette()->panel)
#define G3K_COL_SURFACE_ALT   (g3k_theme_palette()->panel_alt)
#define G3K_COL_BAR           (g3k_theme_palette()->bar)
#define G3K_COL_BAR_TEXT      (g3k_theme_palette()->bar_text)
#define G3K_COL_BAR_MUTED     (g3k_theme_palette()->bar_muted)
#define G3K_COL_BORDER        (g3k_theme_palette()->border)
#define G3K_COL_BORDER_STRONG (g3k_theme_palette()->border_strong)
#define G3K_COL_BORDER_FOCUS  (g3k_theme_palette()->focus_bg)

#define G3K_COL_TEXT          (g3k_theme_palette()->text)
#define G3K_COL_TEXT_MUTED    (g3k_theme_palette()->text_muted)
#define G3K_COL_TEXT_DIM      (g3k_theme_palette()->text_dim)

#define G3K_COL_SEL_BG        (g3k_theme_palette()->sel_bg)
#define G3K_COL_FOCUS_BG      (g3k_theme_palette()->focus_bg)
#define G3K_COL_FOCUS_FG      (g3k_theme_palette()->focus_fg)
#define G3K_COL_FOCUS_MUTED   (g3k_theme_palette()->focus_muted)

#define G3K_COL_ACCENT        (g3k_theme_palette()->accent)
#define G3K_COL_ACCENT_DARK   (g3k_theme_palette()->sel_bg)
#define G3K_COL_ACCENT_FG     (g3k_theme_palette()->accent_fg)
#define G3K_COL_SUCCESS       (g3k_theme_palette()->success)
#define G3K_COL_WARN          (g3k_theme_palette()->warn)
#define G3K_COL_DANGER        (g3k_theme_palette()->danger)

#define G3K_COL_TERM_BG       (g3k_theme_palette()->term_bg)
#define G3K_COL_TERM_FG       (g3k_theme_palette()->term_fg)
#define G3K_COL_CTX_BG        (g3k_theme_palette()->ctx_bg)
#define G3K_COL_CTX_BORDER    (g3k_theme_palette()->ctx_border)

/* Square-geometry UI primitives */
lv_obj_t *g3k_ui_card(lv_obj_t *parent);
lv_obj_t *g3k_ui_pane(lv_obj_t *parent, lv_color_t bg);
lv_obj_t *g3k_ui_pane_hdr(lv_obj_t *parent, const char *left_text, const char *right_text, lv_obj_t **out_right_lbl);
lv_obj_t *g3k_ui_subbar(lv_obj_t *parent);
lv_obj_t *g3k_ui_tab_btn(lv_obj_t *parent, const char *text, bool active, lv_event_cb_t cb, void *user_data);
lv_obj_t *g3k_ui_menu_row(lv_obj_t *parent, const char *left_text, const char *right_text,
                          bool focused, bool selected, int32_t height,
                          lv_event_cb_t cb, void *user_data);
lv_obj_t *g3k_ui_btn(lv_obj_t *parent, const char *text, lv_color_t bg, lv_event_cb_t cb, void *user_data);
lv_obj_t *g3k_ui_btn_outline(lv_obj_t *parent, const char *text, lv_event_cb_t cb, void *user_data);
lv_obj_t *g3k_ui_input(lv_obj_t *parent, const char *placeholder, bool password);
lv_obj_t *g3k_ui_dropdown(lv_obj_t *parent, const char *options);
lv_obj_t *g3k_ui_section_title(lv_obj_t *parent, const char *text);

#ifdef __cplusplus
}
#endif
