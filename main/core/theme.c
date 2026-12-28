#include "core/theme.h"
#include "core/fonts.h"
#include "core/sys_state.h"

static g3k_theme_id_t s_theme_id = G3K_THEME_GRAY;
static g3k_palette_t  s_pal;
static lv_theme_t    *s_g3k_theme = NULL;
static lv_style_t     s_sb_style;
static lv_style_t     s_sb_scrolled_style;
static bool           s_sb_inited = false;

static void build_palette(g3k_theme_id_t id)
{
    s_theme_id = id;
    if (id == G3K_THEME_AQUA) {
        s_pal.bg            = lv_color_hex(0xE8EDF3);
        s_pal.surface       = lv_color_hex(0xF7FAFD);
        s_pal.panel         = lv_color_hex(0xF4F7FB);
        s_pal.panel_alt     = lv_color_hex(0xE5ECF4);
        s_pal.bar           = lv_color_hex(0x23598F);
        s_pal.bar_text      = lv_color_hex(0xF2F7FC);
        s_pal.bar_muted     = lv_color_hex(0xB8D0E8);
        s_pal.border        = lv_color_hex(0xA1B3C8);
        s_pal.border_strong = lv_color_hex(0x6B85A3);
        s_pal.text          = lv_color_hex(0x172D45);
        s_pal.text_muted    = lv_color_hex(0x465970);
        s_pal.text_dim      = lv_color_hex(0x6F8299);
        s_pal.sel_bg        = lv_color_hex(0xD6E0EC);
        s_pal.focus_bg      = lv_color_hex(0x1768BB);
        s_pal.focus_fg      = lv_color_hex(0xFFFFFF);
        s_pal.focus_muted   = lv_color_hex(0xCCE0F5);
        s_pal.accent        = lv_color_hex(0x1768BB);
        s_pal.accent_fg     = lv_color_hex(0xFFFFFF);
        s_pal.success       = lv_color_hex(0x236D43);
        s_pal.warn          = lv_color_hex(0x865310);
        s_pal.danger        = lv_color_hex(0xAF3043);
        s_pal.term_bg       = lv_color_hex(0xF7FAFD);
        s_pal.term_fg       = lv_color_hex(0x172D45);
        s_pal.ctx_bg        = lv_color_hex(0xEDF3FA);
        s_pal.ctx_border    = lv_color_hex(0x6B85A3);
    } else {
        s_pal.bg            = lv_color_hex(0x000000);
        s_pal.surface       = lv_color_hex(0x000000);
        s_pal.panel         = lv_color_hex(0x000000);
        s_pal.panel_alt     = lv_color_hex(0x101010);
        s_pal.bar           = lv_color_hex(0x000000);
        s_pal.bar_text      = lv_color_hex(0xBEBEBE);
        s_pal.bar_muted     = lv_color_hex(0x767676);
        s_pal.border        = lv_color_hex(0x222222);
        s_pal.border_strong = lv_color_hex(0x444444);
        s_pal.text          = lv_color_hex(0xBEBEBE);
        s_pal.text_muted    = lv_color_hex(0x7A7A7A);
        s_pal.text_dim      = lv_color_hex(0x525252);
        s_pal.sel_bg        = lv_color_hex(0x1A1A1A);
        s_pal.focus_bg      = lv_color_hex(0x888888);
        s_pal.focus_fg      = lv_color_hex(0x000000);
        s_pal.focus_muted   = lv_color_hex(0x242424);
        s_pal.accent        = lv_color_hex(0x888888);
        s_pal.accent_fg     = lv_color_hex(0x000000);
        s_pal.success       = lv_color_hex(0x78A842);
        s_pal.warn          = lv_color_hex(0xC89E5A);
        s_pal.danger        = lv_color_hex(0xC45C64);
        s_pal.term_bg       = lv_color_hex(0x000000);
        s_pal.term_fg       = lv_color_hex(0xB8B8B8);
        s_pal.ctx_bg        = lv_color_hex(0x080808);
        s_pal.ctx_border    = lv_color_hex(0x444444);
    }
}

static void g3k_theme_apply_cb(lv_theme_t *th, lv_obj_t *obj)
{
    (void)th;
    /* Strip lv_theme_default's rounded 7px-inset scrollbar styles completely */
    lv_obj_remove_style(obj, NULL, LV_PART_SCROLLBAR | LV_STATE_ANY);
    lv_obj_add_style(obj, &s_sb_style, LV_PART_SCROLLBAR);
    lv_obj_add_style(obj, &s_sb_scrolled_style, LV_PART_SCROLLBAR | LV_STATE_SCROLLED);
}

static void apply_display_theme(lv_display_t *disp)
{
    if (!disp) return;
    const g3k_fonts_t *f = g3k_fonts_get();
    bool is_dark = (s_theme_id == G3K_THEME_GRAY);
    lv_theme_t *base = lv_theme_default_init(disp, s_pal.focus_bg, s_pal.border_strong, is_dark, f->ui_md);

    if (!s_sb_inited) {
        lv_style_init(&s_sb_style);
        lv_style_init(&s_sb_scrolled_style);
        s_sb_inited = true;
    } else {
        lv_style_reset(&s_sb_style);
        lv_style_reset(&s_sb_scrolled_style);
    }

    /* Crisp 3px square industrial scrollbar flush against the container edge (0px gap) */
    lv_style_set_radius(&s_sb_style, 0);
    lv_style_set_width(&s_sb_style, 3);
    lv_style_set_pad_all(&s_sb_style, 0);
    lv_style_set_bg_color(&s_sb_style, is_dark ? lv_color_hex(0x3C3C3C) : s_pal.border);
    lv_style_set_bg_opa(&s_sb_style, LV_OPA_COVER);

    lv_style_set_bg_color(&s_sb_scrolled_style, is_dark ? lv_color_hex(0x7E7E7E) : s_pal.border_strong);
    lv_style_set_bg_opa(&s_sb_scrolled_style, LV_OPA_COVER);

    if (!s_g3k_theme) {
        s_g3k_theme = lv_theme_create();
    }
    lv_theme_copy(s_g3k_theme, base);
    lv_theme_set_parent(s_g3k_theme, base);
    lv_theme_set_apply_cb(s_g3k_theme, g3k_theme_apply_cb);
    lv_display_set_theme(disp, s_g3k_theme);
}

void g3k_theme_init(lv_display_t *disp)
{
    g3k_state_lock();
    g3k_theme_id_t tid = (g3k_theme_id_t)g3k_state_get()->settings.theme;
    g3k_state_unlock();
    build_palette(tid);
    apply_display_theme(disp);
}

void g3k_theme_set(g3k_theme_id_t theme_id)
{
    build_palette(theme_id);
    apply_display_theme(lv_display_get_default());
}

g3k_theme_id_t g3k_theme_get(void)
{
    return s_theme_id;
}

const g3k_palette_t *g3k_theme_palette(void)
{
    return &s_pal;
}

lv_obj_t *g3k_ui_card(lv_obj_t *parent)
{
    lv_obj_t *c = lv_obj_create(parent);
    lv_obj_set_style_bg_color(c, s_pal.surface, 0);
    lv_obj_set_style_bg_opa(c, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(c, s_pal.border, 0);
    lv_obj_set_style_border_width(c, 1, 0);
    lv_obj_set_style_radius(c, 0, 0);
    lv_obj_set_style_pad_all(c, 14, 0);
    return c;
}

lv_obj_t *g3k_ui_pane(lv_obj_t *parent, lv_color_t bg)
{
    lv_obj_t *p = lv_obj_create(parent);
    lv_obj_set_style_bg_color(p, bg, 0);
    lv_obj_set_style_bg_opa(p, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(p, 0, 0);
    lv_obj_set_style_radius(p, 0, 0);
    lv_obj_set_style_pad_all(p, 0, 0);
    return p;
}

lv_obj_t *g3k_ui_pane_hdr(lv_obj_t *parent, const char *left_text, const char *right_text, lv_obj_t **out_right_lbl)
{
    const g3k_fonts_t *f = g3k_fonts_get();
    lv_obj_t *h = lv_obj_create(parent);
    lv_obj_remove_flag(h, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(h, LV_PCT(100), 40);
    lv_obj_set_style_bg_color(h, s_pal.panel, 0);
    lv_obj_set_style_bg_opa(h, LV_OPA_COVER, 0);
    lv_obj_set_style_border_side(h, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_color(h, s_pal.border, 0);
    lv_obj_set_style_border_width(h, 1, 0);
    lv_obj_set_style_radius(h, 0, 0);
    lv_obj_set_style_pad_hor(h, 16, 0);
    lv_obj_set_style_pad_ver(h, 0, 0);
    lv_obj_set_flex_flow(h, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(h, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    lv_obj_t *l = lv_label_create(h);
    lv_label_set_text(l, left_text ? left_text : "");
    lv_obj_set_style_text_font(l, f->ui_bold_sm, 0);
    lv_obj_set_style_text_color(l, s_pal.text_muted, 0);

    lv_obj_t *r = lv_label_create(h);
    lv_label_set_text(r, right_text ? right_text : "");
    lv_obj_set_style_text_font(r, f->mono_sm, 0);
    lv_obj_set_style_text_color(r, s_pal.text, 0);
    if (out_right_lbl) *out_right_lbl = r;

    return h;
}

lv_obj_t *g3k_ui_subbar(lv_obj_t *parent)
{
    lv_obj_t *sb = lv_obj_create(parent);
    lv_obj_remove_flag(sb, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(sb, LV_PCT(100), 42);
    lv_obj_set_style_bg_color(sb, s_pal.surface, 0);
    lv_obj_set_style_bg_opa(sb, LV_OPA_COVER, 0);
    lv_obj_set_style_border_side(sb, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_color(sb, s_pal.border, 0);
    lv_obj_set_style_border_width(sb, 1, 0);
    lv_obj_set_style_radius(sb, 0, 0);
    lv_obj_set_style_pad_hor(sb, 14, 0);
    lv_obj_set_style_pad_ver(sb, 0, 0);
    lv_obj_set_flex_flow(sb, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(sb, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(sb, 8, 0);
    return sb;
}

lv_obj_t *g3k_ui_tab_btn(lv_obj_t *parent, const char *text, bool active, lv_event_cb_t cb, void *user_data)
{
    const g3k_fonts_t *f = g3k_fonts_get();
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_set_height(btn, 30);
    lv_obj_set_style_bg_color(btn, active ? s_pal.focus_bg : s_pal.panel_alt, 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(btn, active ? s_pal.focus_bg : s_pal.border, 0);
    lv_obj_set_style_border_width(btn, 1, 0);
    lv_obj_set_style_radius(btn, 0, 0);
    lv_obj_set_style_pad_hor(btn, 12, 0);
    lv_obj_set_style_pad_ver(btn, 0, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);

    lv_obj_t *lbl = lv_label_create(btn);
    lv_label_set_text(lbl, text ? text : "");
    lv_obj_set_style_text_font(lbl, active ? f->ui_bold_sm : f->ui_sm, 0);
    lv_obj_set_style_text_color(lbl, active ? s_pal.focus_fg : s_pal.text, 0);
    lv_obj_center(lbl);

    if (cb) lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, user_data);
    lv_group_t *grp = lv_group_get_default();
    if (grp) lv_group_remove_obj(btn);
    return btn;
}

lv_obj_t *g3k_ui_menu_row(lv_obj_t *parent, const char *left_text, const char *right_text,
                          bool focused, bool selected, int32_t height,
                          lv_event_cb_t cb, void *user_data)
{
    const g3k_fonts_t *f = g3k_fonts_get();
    lv_obj_t *row = lv_button_create(parent);
    lv_obj_set_size(row, LV_PCT(100), height > 0 ? height : 48);
    lv_obj_set_style_bg_color(row, focused ? s_pal.focus_bg : (selected ? s_pal.sel_bg : s_pal.surface), 0);
    lv_obj_set_style_bg_color(row, s_pal.focus_bg, LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
    lv_obj_set_style_border_side(row, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_color(row, s_pal.border, 0);
    lv_obj_set_style_border_width(row, 1, 0);
    lv_obj_set_style_radius(row, 0, 0);
    lv_obj_set_style_shadow_width(row, 0, 0);
    lv_obj_set_style_pad_hor(row, 16, 0);
    lv_obj_set_style_pad_ver(row, 0, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    lv_obj_t *l = lv_label_create(row);
    lv_label_set_text(l, left_text ? left_text : "");
    lv_label_set_long_mode(l, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_text_font(l, focused ? f->ui_bold_sm : f->ui_sm, 0);
    lv_obj_set_style_text_color(l, focused ? s_pal.focus_fg : s_pal.text, 0);
    lv_obj_set_flex_grow(l, 1);

    if (right_text && right_text[0]) {
        lv_obj_t *r = lv_label_create(row);
        lv_label_set_text(r, right_text);
        lv_obj_set_style_text_font(r, f->mono_sm, 0);
        lv_obj_set_style_text_color(r, focused ? s_pal.focus_muted : s_pal.text_muted, 0);
    }

    if (cb) lv_obj_add_event_cb(row, cb, LV_EVENT_CLICKED, user_data);
    lv_group_t *grp = lv_group_get_default();
    if (grp) lv_group_remove_obj(row);
    return row;
}

lv_obj_t *g3k_ui_btn(lv_obj_t *parent, const char *text, lv_color_t bg, lv_event_cb_t cb, void *user_data)
{
    const g3k_fonts_t *f = g3k_fonts_get();
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_set_style_bg_color(btn, bg, 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(btn, 1, 0);
    lv_obj_set_style_border_color(btn, bg, 0);
    lv_obj_set_style_radius(btn, 0, 0);
    lv_obj_set_style_pad_hor(btn, 14, 0);
    lv_obj_set_style_pad_ver(btn, 7, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_outline_color(btn, s_pal.focus_bg, LV_STATE_FOCUS_KEY);
    lv_obj_set_style_outline_width(btn, 2, LV_STATE_FOCUS_KEY);
    lv_obj_set_style_outline_pad(btn, 1, LV_STATE_FOCUS_KEY);

    lv_obj_t *lbl = lv_label_create(btn);
    lv_label_set_text(lbl, text);
    lv_obj_set_style_text_font(lbl, f->ui_bold_sm, 0);
    /* Pick dark text on bright fills (Gray accent/success/warn), light text on dark/blue fills */
    uint32_t lum = (uint32_t)bg.red * 299 + (uint32_t)bg.green * 587 + (uint32_t)bg.blue * 114;
    lv_obj_set_style_text_color(lbl, lum > 120000 ? lv_color_hex(0x0A0A0A) : lv_color_hex(0xD0D0D0), 0);
    lv_obj_center(lbl);

    if (cb) lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, user_data);
    lv_group_t *grp = lv_group_get_default();
    if (grp) lv_group_remove_obj(btn);
    return btn;
}

lv_obj_t *g3k_ui_btn_outline(lv_obj_t *parent, const char *text, lv_event_cb_t cb, void *user_data)
{
    const g3k_fonts_t *f = g3k_fonts_get();
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_set_style_bg_color(btn, s_pal.panel_alt, 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(btn, s_pal.border_strong, 0);
    lv_obj_set_style_border_width(btn, 1, 0);
    lv_obj_set_style_radius(btn, 0, 0);
    lv_obj_set_style_pad_hor(btn, 14, 0);
    lv_obj_set_style_pad_ver(btn, 7, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_outline_color(btn, s_pal.focus_bg, LV_STATE_FOCUS_KEY);
    lv_obj_set_style_outline_width(btn, 2, LV_STATE_FOCUS_KEY);
    lv_obj_set_style_outline_pad(btn, 1, LV_STATE_FOCUS_KEY);

    lv_obj_t *lbl = lv_label_create(btn);
    lv_label_set_text(lbl, text);
    lv_obj_set_style_text_font(lbl, f->ui_sm, 0);
    lv_obj_set_style_text_color(lbl, s_pal.text, 0);
    lv_obj_center(lbl);

    if (cb) lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, user_data);
    lv_group_t *grp = lv_group_get_default();
    if (grp) lv_group_remove_obj(btn);
    return btn;
}

lv_obj_t *g3k_ui_input(lv_obj_t *parent, const char *placeholder, bool password)
{
    const g3k_fonts_t *f = g3k_fonts_get();
    lv_obj_t *ta = lv_textarea_create(parent);
    lv_textarea_set_one_line(ta, true);
    lv_textarea_set_password_mode(ta, password);
    if (placeholder) {
        lv_textarea_set_placeholder_text(ta, placeholder);
    }
    lv_obj_set_style_bg_color(ta, s_pal.bg, 0);
    lv_obj_set_style_bg_opa(ta, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(ta, s_pal.border_strong, 0);
    lv_obj_set_style_border_color(ta, s_pal.focus_bg, LV_STATE_FOCUSED);
    lv_obj_set_style_border_width(ta, 1, 0);
    lv_obj_set_style_radius(ta, 0, 0);
    lv_obj_set_style_text_font(ta, f->mono_sm, 0);
    lv_obj_set_style_text_color(ta, s_pal.text, 0);
    lv_obj_set_style_pad_hor(ta, 10, 0);
    lv_obj_set_style_pad_ver(ta, 4, 0);
    lv_obj_set_scroll_dir(ta, LV_DIR_HOR);
    lv_obj_t *lbl = lv_textarea_get_label(ta);
    if (lbl) lv_label_set_long_mode(lbl, LV_LABEL_LONG_CLIP);
    return ta;
}

lv_obj_t *g3k_ui_dropdown(lv_obj_t *parent, const char *options)
{
    const g3k_fonts_t *f = g3k_fonts_get();
    lv_obj_t *dd = lv_dropdown_create(parent);
    if (options) lv_dropdown_set_options(dd, options);
    lv_obj_set_style_bg_color(dd, s_pal.panel_alt, 0);
    lv_obj_set_style_bg_opa(dd, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(dd, s_pal.border_strong, 0);
    lv_obj_set_style_border_width(dd, 1, 0);
    lv_obj_set_style_radius(dd, 0, 0);
    lv_obj_set_style_text_font(dd, f->ui_sm, 0);
    lv_obj_set_style_text_color(dd, s_pal.text, 0);
    lv_obj_set_style_pad_hor(dd, 10, 0);
    lv_obj_set_style_pad_ver(dd, 6, 0);
    return dd;
}

lv_obj_t *g3k_ui_section_title(lv_obj_t *parent, const char *text)
{
    const g3k_fonts_t *f = g3k_fonts_get();
    lv_obj_t *lbl = lv_label_create(parent);
    lv_label_set_text(lbl, text);
    lv_obj_set_style_text_font(lbl, f->ui_lg, 0);
    lv_obj_set_style_text_color(lbl, s_pal.text, 0);
    return lbl;
}
