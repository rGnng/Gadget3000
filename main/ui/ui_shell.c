#include "ui/ui_shell.h"
#include "ui/ui_key_icons.h"
#include "ui/ui_status_icons.h"
#include "ui/ui_launcher.h"
#include "apps/app_settings.h"
#include "apps/app_markdown.h"
#include "apps/app_serial.h"
#include "apps/app_ssh.h"
#include "apps/app_uvc.h"
#include "apps/app_files.h"
#include "apps/app_video.h"
#include "apps/app_kvm.h"
#include "apps/app_todo.h"
#include "apps/app_dict.h"
#include "apps/app_calc.h"
#include "apps/app_weather.h"
#include "apps/app_calendar.h"
#include "apps/app_netdiag.h"
#include "apps/app_timer.h"
#include "apps/app_alarm.h"
#include "apps/app_worldclock.h"
#include "apps/app_elf.h"
#include "core/sys_state.h"
#include "core/timer_svc.h"
#include "core/fonts.h"
#include "core/ime.h"
#include "core/theme.h"
#include "core/screenshot.h"
#include "hal/hal_input.h"
#include "hal/hal_power.h"
#include "hal/hal_audio.h"
#include "hal/hal_sdcard.h"

#include <stdio.h>
#include <string.h>
#include <time.h>
#include "bsp/esp-bsp.h"
#include "esp_heap_caps.h"
#include "esp_log.h"

static const char *TAG = "ui_shell";

#define MAX_CTX_ITEMS 14

static lv_obj_t *s_root       = NULL;
static lv_obj_t *s_bar        = NULL;
static lv_obj_t *s_content    = NULL;
static lv_obj_t *s_keybar     = NULL;
static lv_obj_t *s_sd_missing_pane = NULL;
static lv_obj_t *s_sd_missing_img  = NULL;
static bool      s_sd_missing_active = false;
static bool      s_sd_state_inited   = false;
static bool      s_fullscreen        = false;
static lv_obj_t *s_key_left   = NULL;
static lv_obj_t *s_key_hints  = NULL;
static lv_obj_t *s_key_right  = NULL;
static lv_obj_t *s_ime_bar    = NULL;
static lv_obj_t *s_sleep_overlay = NULL;
static lv_display_flush_cb_t s_orig_flush_cb = NULL;
static hal_pwr_state_t s_last_ui_pwr_state = HAL_PWR_AWAKE;
static uint32_t        s_last_ui_scale5    = 32U;
static lv_obj_t *s_focus_sink = NULL;

/* Status bar widgets */
static lv_obj_t *s_btn_back   = NULL;
static lv_obj_t *s_lbl_brand  = NULL;
static lv_obj_t *s_lbl_sep    = NULL;
static lv_obj_t *s_lbl_app    = NULL;
static lv_obj_t *s_lbl_clock       = NULL;
static lv_obj_t *s_lbl_bar_msg     = NULL;
static lv_timer_t *s_bar_msg_tmr   = NULL;
static lv_obj_t *s_flash_obj       = NULL;
static lv_timer_t *s_flash_tmr     = NULL;
static lv_obj_t *s_btn_tmr         = NULL;
static lv_obj_t *s_lbl_tmr         = NULL;
static lv_obj_t *s_btn_alm         = NULL;
static lv_obj_t *s_lbl_alm         = NULL;
static lv_obj_t *s_tmr_alert_scrim = NULL;
static lv_obj_t *s_tmr_alert_card  = NULL;
static lv_obj_t *s_tmr_alert_hdr   = NULL;
static lv_obj_t *s_tmr_alert_title = NULL;
static lv_obj_t *s_tmr_alert_sub   = NULL;
static lv_obj_t *s_tmr_alert_snz   = NULL;
static uint32_t  s_tmr_alert_seq   = 0;
static bool      s_tmr_alert_flash = false;
static lv_obj_t   *s_img_nc        = NULL;
static lv_timer_t *s_nc_spin_tmr   = NULL;
static uint8_t     s_nc_spin_frame = 0;
static lv_obj_t *s_btn_ime         = NULL;
static lv_obj_t *s_img_ime         = NULL;
static lv_obj_t *s_periph_box      = NULL;
static lv_obj_t *s_img_periph      = NULL;
static lv_obj_t *s_lbl_periph_plus = NULL;
static lv_obj_t *s_img_bt          = NULL;
static lv_obj_t *s_img_wifi        = NULL;
static lv_obj_t *s_bat_box         = NULL;
static lv_obj_t *s_img_bat         = NULL;
static lv_obj_t *s_lbl_bat         = NULL;

/* Modal Alt+Z panel state (Scheme A: Dual-Tab App/Settings, Settings-only, or Picker) */
typedef enum {
    CTX_MODE_DUAL = 0,     /* [ App ] [ Settings ] */
    CTX_MODE_SETTINGS,     /* Settings-only 2-column (no top tab bar) */
    CTX_MODE_PICKER,       /* Compact single-list picker (e.g. OPEN FILE) */
} ctx_mode_t;

#define CTX_ROW_H     46
#define SET_CAT_COUNT 9
static const char *const s_set_cat_names[SET_CAT_COUNT] = {
    "Network", "Date & Time", "Display", "Sound", "Peripherals",
    "Language", "Nextcloud", "Bluetooth", "About",
};
static const char s_set_cat_keys[SET_CAT_COUNT] = {
    '1', '2', '3', '4', '5', '6', '7', '8', '9',
};

static lv_obj_t  *s_ctx_scrim       = NULL;
static lv_obj_t  *s_ctx_tab_app     = NULL;
static lv_obj_t  *s_ctx_tab_app_lbl = NULL;
static lv_obj_t  *s_ctx_tab_set     = NULL;
static lv_obj_t  *s_ctx_tab_set_lbl = NULL;
static lv_obj_t  *s_ctx_app_pane    = NULL;
static lv_obj_t  *s_ctx_list        = NULL;
static lv_obj_t  *s_ctx_set_pane    = NULL;
static lv_obj_t  *s_ctx_set_cats    = NULL;
static lv_obj_t  *s_ctx_set_body    = NULL;
static lv_obj_t  *s_ctx_rows[MAX_CTX_ITEMS];
static lv_obj_t  *s_ctx_lbl_l[MAX_CTX_ITEMS];
static lv_obj_t  *s_ctx_lbl_r[MAX_CTX_ITEMS];
static lv_obj_t  *s_ctx_cat_rows[SET_CAT_COUNT];
static lv_obj_t  *s_ctx_cat_keys[SET_CAT_COUNT];
static lv_obj_t  *s_ctx_cat_lbls[SET_CAT_COUNT];
static ctx_mode_t s_ctx_mode        = CTX_MODE_DUAL;
static bool       s_ctx_on_settings = false;
static int        s_ctx_set_cat     = 0;
static int        s_ctx_set_col     = 0; /* 0=categories, 1=settings items */
static char       s_ctx_title[48];
static char       s_ctx_labels[MAX_CTX_ITEMS][48];
static char       s_ctx_rights[MAX_CTX_ITEMS][32];
static g3k_ctx_cb_t     s_ctx_cbs[MAX_CTX_ITEMS];
static g3k_ctx_adj_cb_t s_ctx_adjs[MAX_CTX_ITEMS];
static void            *s_ctx_uds[MAX_CTX_ITEMS];
static size_t     s_ctx_count       = 0;
static int        s_ctx_idx         = 0;
static void     (*s_ctx_close_cb)(void *) = NULL;
static void      *s_ctx_close_ctx         = NULL;
static bool       s_ctx_suppress_close_cb = false;
static g3k_ctx_custom_t s_ctx_custom      = {0};

/* Saved bottom keybar hints while Alt+Z panel is open */
#define MAX_SAVED_HINTS 8
static char   s_saved_hint_keys[MAX_SAVED_HINTS][24];
static char   s_saved_hint_lbls[MAX_SAVED_HINTS][32];
static size_t s_saved_hint_cnt = 0;
static bool   s_has_saved_hints = false;
static bool   s_in_ctx_hints    = false;

/* Currently rendered bottom keybar hints (for instant keyboard <-> gamepad tooltip switching) */
static char             s_cur_hint_keys[MAX_SAVED_HINTS][24];
static char             s_cur_hint_lbls[MAX_SAVED_HINTS][32];
static size_t           s_cur_hint_cnt        = 0;
static hal_input_mode_t s_rendered_input_mode = HAL_INPUT_MODE_KEYBOARD;

/* Active app state & keyboard hook */
static g3k_app_id_t s_cur_app = G3K_APP_LAUNCHER;
static hal_key_intercept_cb_t s_app_key_cb    = NULL;
static void                  *s_app_key_ctx   = NULL;
static g3k_exit_guard_cb_t    s_exit_guard_cb = NULL;
static void                  *s_exit_guard_ctx = NULL;
static hal_key_intercept_cb_t s_custom_key_cb = NULL;
static g3k_text_commit_cb_t   s_custom_cmt_cb = NULL;
static void                  *s_custom_ctx    = NULL;
static bool s_shell_ready   = false;
static bool s_is_refreshing = false;
static bool s_nav_pending   = false;
static g3k_app_id_t s_pending_app = G3K_APP_LAUNCHER;
static char s_pending_md_path[512];
static bool s_pending_has_md = false;
static bool s_pending_refresh_fonts = false;
static bool s_pending_refresh_theme = false;
static bool s_elf_defer_pending     = false;
static g3k_app_id_t s_elf_defer_app = G3K_APP_LAUNCHER;
static char s_elf_defer_path[512];
static bool s_elf_defer_has_md      = false;
static volatile bool s_elf_exclusive = false;

static const char *app_title(g3k_app_id_t id)
{
    switch (id) {
    case G3K_APP_MARKDOWN: return "Markdown & Tables";
    case G3K_APP_SERIAL:   return "Serial Console";
    case G3K_APP_SSH:      return "Secure Shell";
    case G3K_APP_TELNET:   return "Telnet";
    case G3K_APP_UVC:      return "USB Video Class";
    case G3K_APP_FILES:    return "File Manager";
    case G3K_APP_VIDEO:    return "Media Streaming";
    case G3K_APP_KVM:      return "KVM";
    case G3K_APP_TODO:     return "ToDo";
    case G3K_APP_DICT:     return "Dictionary";
    case G3K_APP_CALC:     return "Calculator";
    case G3K_APP_WEATHER:  return "Weather";
    case G3K_APP_CALENDAR:   return "Calendar";
    case G3K_APP_NETDIAG:    return "NetDiag";
    case G3K_APP_TIMER:      return "Timer";
    case G3K_APP_ALARM:      return "Alarm Clock";
    case G3K_APP_WORLDCLOCK: return "World Clock";
    case G3K_APP_ELF_APPS:   return "ELF App";
    case G3K_APP_SETTINGS: return "Settings";
    default:               return "";
    }
}

/* ==================== FOCUS MANAGEMENT ==================== */
void ui_shell_focus_input(lv_obj_t *ta)
{
    if (!ta || !lv_obj_is_valid(ta)) return;
    s_custom_key_cb = NULL;
    s_custom_cmt_cb = NULL;
    s_custom_ctx    = NULL;
    lv_group_t *g = hal_input_get_group();
    if (g) {
        if (lv_obj_get_group(ta) != g) {
            lv_group_add_obj(g, ta);
        }
        lv_group_focus_obj(ta);
        lv_group_set_editing(g, true);
    }
    lv_obj_add_state(ta, LV_STATE_FOCUSED);
}

void ui_shell_blur_input(void)
{
    s_custom_key_cb = NULL;
    s_custom_cmt_cb = NULL;
    s_custom_ctx    = NULL;
    if (g3k_ime_is_composing()) {
        g3k_ime_reset();
        ui_shell_refresh_ime_ui();
    }
    lv_group_t *g = hal_input_get_group();
    if (!g) return;
    lv_obj_t *foc = lv_group_get_focused(g);
    if (foc && foc != s_focus_sink) {
        lv_obj_remove_state(foc, LV_STATE_FOCUSED);
    }
    lv_group_set_editing(g, false);
    if (s_focus_sink && lv_obj_is_valid(s_focus_sink)) {
        lv_group_focus_obj(s_focus_sink);
    }
}

void ui_shell_set_custom_input(hal_key_intercept_cb_t key_cb,
                               g3k_text_commit_cb_t commit_cb,
                               void *ctx)
{
    s_custom_key_cb = key_cb;
    s_custom_cmt_cb = commit_cb;
    s_custom_ctx    = ctx;
}

void ui_shell_clear_custom_input(void *ctx)
{
    if (!ctx || s_custom_ctx == ctx) {
        s_custom_key_cb = NULL;
        s_custom_cmt_cb = NULL;
        s_custom_ctx    = NULL;
    }
}

bool ui_shell_is_typing(void)
{
    if (s_custom_key_cb != NULL) return true;
    lv_group_t *g = hal_input_get_group();
    if (!g) return false;
    lv_obj_t *foc = lv_group_get_focused(g);
    if (!foc || foc == s_focus_sink || !lv_obj_is_valid(foc)) return false;
    if (lv_obj_check_type(foc, &lv_textarea_class) && lv_obj_has_state(foc, LV_STATE_FOCUSED)) {
        return true;
    }
    if (lv_obj_check_type(foc, &lv_dropdown_class) && lv_dropdown_is_open(foc)) {
        return true;
    }
    return false;
}

static void deliver_ime_commit(const char *utf8)
{
    if (!utf8 || !utf8[0]) return;
    if (s_custom_cmt_cb) {
        s_custom_cmt_cb(utf8, s_custom_ctx);
        return;
    }
    lv_group_t *g = hal_input_get_group();
    if (!g) return;
    lv_obj_t *foc = lv_group_get_focused(g);
    if (foc && foc != s_focus_sink && lv_obj_is_valid(foc) &&
        lv_obj_check_type(foc, &lv_textarea_class)) {
        lv_textarea_add_text(foc, utf8);
    }
}

static void persist_ime_scheme(void)
{
    uint8_t want = (g3k_ime_get_cn_scheme() == G3K_IME_WB86) ? 1 : 0;
    bool changed = false;
    g3k_state_lock();
    if (g3k_state_get()->settings.ime_scheme != want) {
        g3k_state_get()->settings.ime_scheme = want;
        changed = true;
    }
    g3k_state_unlock();
    if (changed) {
        g3k_state_save_settings();
    }
}

static void on_ime_badge_click(lv_event_t *e)
{
    (void)e;
    g3k_ime_cycle_mode();
    persist_ime_scheme();
    hal_audio_play(HAL_SFX_NAV);
    ui_shell_refresh_ime_ui();
}

static void on_ime_cand_click(lv_event_t *e)
{
    size_t idx = (size_t)(uintptr_t)lv_event_get_user_data(e);
    g3k_ime_result_t res = g3k_ime_pick_page_item(idx);
    if (res.commit[0]) deliver_ime_commit(res.commit);
    if (res.ui_dirty) ui_shell_refresh_ime_ui();
}

static void on_ime_page_click(lv_event_t *e)
{
    int delta = (int)(intptr_t)lv_event_get_user_data(e);
    if (g3k_ime_turn_page(delta)) {
        ui_shell_refresh_ime_ui();
    }
}

void ui_shell_refresh_ime_ui(void)
{
    const g3k_fonts_t *f = g3k_fonts_get();
    g3k_ime_mode_t mode = g3k_ime_get_mode();

    if (s_img_ime && s_btn_ime) {
        const lv_image_dsc_t *icon = &g3k_st_icon_ime_en;
        if (mode == G3K_IME_PY)        icon = &g3k_st_icon_ime_py;
        else if (mode == G3K_IME_WB86) icon = &g3k_st_icon_ime_wb;
        lv_image_set_src(s_img_ime, icon);
        lv_obj_set_style_image_recolor(s_img_ime, G3K_COL_BAR_MUTED, 0);
        lv_obj_center(s_img_ime);
    }

    if (!s_ime_bar || !s_key_hints) return;

    if (!g3k_ime_is_composing()) {
        lv_obj_add_flag(s_ime_bar, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s_key_hints, LV_OBJ_FLAG_HIDDEN);
        return;
    }

    lv_obj_add_flag(s_key_hints, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(s_ime_bar, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clean(s_ime_bar);

    lv_group_t *grp = hal_input_get_group();

    /* Preedit pill (fixed 4-char width in Wubi86 & 6-char min width in Pinyin; no duplicate mode tag) */
    int32_t glyph_w = lv_font_get_glyph_width(f->mono_sm, 'w', 0);
    if (glyph_w < 8) glyph_w = 10;
    size_t min_chars = (mode == G3K_IME_WB86) ? 4 : 6;
    int32_t min_w = glyph_w * (int32_t)min_chars + 18;

    lv_obj_t *pre_box = lv_obj_create(s_ime_bar);
    lv_obj_remove_flag(pre_box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(pre_box, LV_SIZE_CONTENT, 28);
    lv_obj_set_style_min_width(pre_box, min_w, 0);
    lv_obj_set_style_bg_color(pre_box, G3K_COL_SURFACE_ALT, 0);
    lv_obj_set_style_bg_opa(pre_box, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(pre_box, G3K_COL_BORDER_STRONG, 0);
    lv_obj_set_style_border_width(pre_box, 1, 0);
    lv_obj_set_style_radius(pre_box, 0, 0);
    lv_obj_set_style_pad_hor(pre_box, 8, 0);
    lv_obj_set_style_pad_ver(pre_box, 0, 0);

    lv_obj_t *pl = lv_label_create(pre_box);
    lv_label_set_text(pl, g3k_ime_get_preedit());
    lv_obj_set_style_text_font(pl, f->mono_sm, 0);
    lv_obj_set_style_text_color(pl, G3K_COL_TEXT, 0);
    lv_obj_align(pl, LV_ALIGN_LEFT_MID, 0, 0);

    /* Candidates for current page (clean uniform monochrome, no highlight block) */
    size_t page = g3k_ime_get_page();
    size_t cnt  = g3k_ime_get_cand_count();
    size_t start = page * G3K_IME_PAGE_SIZE;

    for (size_t i = 0; i < G3K_IME_PAGE_SIZE && (start + i) < cnt; i++) {
        const g3k_ime_cand_t *c = g3k_ime_get_cand(start + i);
        if (!c) break;

        lv_obj_t *cb = lv_button_create(s_ime_bar);
        lv_obj_set_size(cb, LV_SIZE_CONTENT, 28);
        lv_obj_set_style_bg_color(cb, G3K_COL_PANEL, 0);
        lv_obj_set_style_bg_opa(cb, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(cb, 0, 0);
        lv_obj_set_style_radius(cb, 0, 0);
        lv_obj_set_style_shadow_width(cb, 0, 0);
        lv_obj_set_style_pad_hor(cb, 8, 0);
        lv_obj_set_style_pad_ver(cb, 0, 0);
        lv_obj_add_event_cb(cb, on_ime_cand_click, LV_EVENT_CLICKED, (void *)(uintptr_t)i);
        if (grp) lv_group_remove_obj(cb);

        char ctxt[64];
        snprintf(ctxt, sizeof(ctxt), "%u.%s", (unsigned)(i + 1), c->text);
        lv_obj_t *cl = lv_label_create(cb);
        lv_label_set_text(cl, ctxt);
        lv_obj_set_style_text_font(cl, f->ui_sm, 0);
        lv_obj_set_style_text_color(cl, G3K_COL_TEXT, 0);
        lv_obj_center(cl);
    }

    /* Spacer + pagination indicator */
    lv_obj_t *sp = lv_obj_create(s_ime_bar);
    lv_obj_remove_flag(sp, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(sp, 1, 1);
    lv_obj_set_flex_grow(sp, 1);
    lv_obj_set_style_bg_opa(sp, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(sp, 0, 0);

    size_t pc = g3k_ime_get_page_count();
    if (pc > 1) {
        lv_obj_t *bp = lv_button_create(s_ime_bar);
        lv_obj_set_size(bp, 24, 24);
        lv_obj_set_style_bg_color(bp, G3K_COL_SURFACE_ALT, 0);
        lv_obj_set_style_border_width(bp, 0, 0);
        lv_obj_set_style_radius(bp, 0, 0);
        lv_obj_set_style_shadow_width(bp, 0, 0);
        lv_obj_set_style_pad_all(bp, 0, 0);
        lv_obj_add_event_cb(bp, on_ime_page_click, LV_EVENT_CLICKED, (void *)(intptr_t)-1);
        if (grp) lv_group_remove_obj(bp);
        lv_obj_t *bpl = lv_label_create(bp);
        lv_label_set_text(bpl, "<");
        lv_obj_set_style_text_font(bpl, f->mono_sm, 0);
        lv_obj_set_style_text_color(bpl, G3K_COL_TEXT, 0);
        lv_obj_center(bpl);

        char pg[20];
        snprintf(pg, sizeof(pg), "%u/%u", (unsigned)(page + 1), (unsigned)pc);
        lv_obj_t *pgl = lv_label_create(s_ime_bar);
        lv_label_set_text(pgl, pg);
        lv_obj_set_style_text_font(pgl, f->mono_sm, 0);
        lv_obj_set_style_text_color(pgl, G3K_COL_TEXT_MUTED, 0);

        lv_obj_t *bn = lv_button_create(s_ime_bar);
        lv_obj_set_size(bn, 24, 24);
        lv_obj_set_style_bg_color(bn, G3K_COL_SURFACE_ALT, 0);
        lv_obj_set_style_border_width(bn, 0, 0);
        lv_obj_set_style_radius(bn, 0, 0);
        lv_obj_set_style_shadow_width(bn, 0, 0);
        lv_obj_set_style_pad_all(bn, 0, 0);
        lv_obj_add_event_cb(bn, on_ime_page_click, LV_EVENT_CLICKED, (void *)(intptr_t)+1);
        if (grp) lv_group_remove_obj(bn);
        lv_obj_t *bnl = lv_label_create(bn);
        lv_label_set_text(bnl, ">");
        lv_obj_set_style_text_font(bnl, f->mono_sm, 0);
        lv_obj_set_style_text_color(bnl, G3K_COL_TEXT, 0);
        lv_obj_center(bnl);
    }
}

void ui_shell_set_app_key_cb(hal_key_intercept_cb_t cb, void *ctx)
{
    s_app_key_cb  = cb;
    s_app_key_ctx = ctx;
}

void ui_shell_set_exit_guard(g3k_exit_guard_cb_t cb, void *ctx)
{
    s_exit_guard_cb  = cb;
    s_exit_guard_ctx = ctx;
}

/* ==================== MODAL CONTEXT MENU ('C') ==================== */
static void render_ctx_rows(void);

static void render_ctx_rows(void);
static void render_ctx_set_cats(void);
static void update_ctx_hints(void);
static void update_ctx_set_cats(void);
static void switch_ctx_tab(bool to_settings);

static void run_ctx_item(int idx)
{
    if (idx < 0 || (size_t)idx >= s_ctx_count) return;
    hal_audio_play(HAL_SFX_CONFIRM);
    g3k_ctx_cb_t cb = s_ctx_cbs[idx];
    void        *ud = s_ctx_uds[idx];
    if (cb) s_ctx_suppress_close_cb = true;
    ui_shell_close_ctx();
    s_ctx_suppress_close_cb = false;
    if (cb) cb(ud);
}

static void on_ctx_row_click(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    run_ctx_item(idx);
}

static void on_ctx_scrim_click(lv_event_t *e)
{
    if (lv_event_get_target(e) == s_ctx_scrim) {
        hal_audio_play(HAL_SFX_BACK);
        ui_shell_close_ctx();
    }
}

static void on_ctx_tab_click(lv_event_t *e)
{
    bool to_set = ((intptr_t)lv_event_get_user_data(e) != 0);
    if (to_set && !s_ctx_on_settings && s_ctx_custom.has_modal &&
        s_ctx_custom.has_modal(s_ctx_custom.ctx)) {
        return;
    }
    if (to_set != s_ctx_on_settings) {
        hal_audio_play(HAL_SFX_NAV);
        switch_ctx_tab(to_set);
    }
}

static void on_ctx_set_cat_click(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    if (idx < 0 || idx >= SET_CAT_COUNT) return;
    hal_audio_play(HAL_SFX_NAV);
    s_ctx_set_cat = idx;
    s_ctx_set_col = 1;
    app_settings_embed_set_tab(idx);
    app_settings_embed_set_focused(true);
    update_ctx_set_cats();
    update_ctx_hints();
}

static void on_ctx_settings_focus(void)
{
    s_ctx_set_col = 1;
    update_ctx_set_cats();
    update_ctx_hints();
}

static void on_ctx_settings_leave(void)
{
    s_ctx_set_col = 0;
    update_ctx_set_cats();
    update_ctx_hints();
}

static void update_ctx_rows(void)
{
    if (!s_ctx_list) return;
    const g3k_fonts_t *f = g3k_fonts_get();
    for (size_t i = 0; i < s_ctx_count; i++) {
        if (!s_ctx_rows[i]) continue;
        bool foc = ((int)i == s_ctx_idx);
        lv_obj_set_style_bg_color(s_ctx_rows[i], foc ? G3K_COL_FOCUS_BG : G3K_COL_SURFACE, 0);
        if (s_ctx_lbl_l[i]) {
            lv_obj_set_style_text_font(s_ctx_lbl_l[i], foc ? f->ui_bold_sm : f->ui_sm, 0);
            lv_obj_set_style_text_color(s_ctx_lbl_l[i], foc ? G3K_COL_FOCUS_FG : G3K_COL_TEXT, 0);
        }
        if (s_ctx_lbl_r[i]) {
            lv_label_set_text(s_ctx_lbl_r[i], s_ctx_rights[i]);
            lv_obj_set_style_text_color(s_ctx_lbl_r[i], foc ? G3K_COL_FOCUS_MUTED : G3K_COL_TEXT_MUTED, 0);
        }
        if (foc) lv_obj_scroll_to_view(s_ctx_rows[i], LV_ANIM_OFF);
    }
}

static void build_ctx_rows(void)
{
    if (!s_ctx_list) return;
    lv_obj_clean(s_ctx_list);
    memset(s_ctx_rows,  0, sizeof(s_ctx_rows));
    memset(s_ctx_lbl_l, 0, sizeof(s_ctx_lbl_l));
    memset(s_ctx_lbl_r, 0, sizeof(s_ctx_lbl_r));

    lv_group_t *g = hal_input_get_group();
    const g3k_fonts_t *f = g3k_fonts_get();
    for (size_t i = 0; i < s_ctx_count; i++) {
        bool foc = ((int)i == s_ctx_idx);
        lv_obj_t *row = g3k_ui_menu_row(s_ctx_list, s_ctx_labels[i], s_ctx_rights[i],
                                        foc, false, CTX_ROW_H, on_ctx_row_click, (void *)(intptr_t)i);
        if (g) lv_group_remove_obj(row);
        s_ctx_rows[i]  = row;
        s_ctx_lbl_l[i] = lv_obj_get_child(row, 0);
        if (lv_obj_get_child_count(row) >= 2) {
            s_ctx_lbl_r[i] = lv_obj_get_child(row, 1);
        } else if (s_ctx_adjs[i]) {
            lv_obj_t *r = lv_label_create(row);
            lv_label_set_text(r, s_ctx_rights[i]);
            lv_obj_set_style_text_font(r, f->mono_sm, 0);
            lv_obj_set_style_text_color(r, foc ? G3K_COL_FOCUS_MUTED : G3K_COL_TEXT_MUTED, 0);
            s_ctx_lbl_r[i] = r;
        }
    }
}

static void update_ctx_set_cats(void)
{
    if (!s_ctx_set_cats) return;
    const g3k_fonts_t *f = g3k_fonts_get();
    for (int i = 0; i < SET_CAT_COUNT; i++) {
        if (!s_ctx_cat_rows[i]) continue;
        bool cur = (i == s_ctx_set_cat);
        bool foc = cur && (s_ctx_set_col == 0);
        bool sel = cur && (s_ctx_set_col == 1);
        lv_obj_set_style_bg_color(s_ctx_cat_rows[i], foc ? G3K_COL_FOCUS_BG : (sel ? G3K_COL_SEL_BG : G3K_COL_SURFACE), 0);
        if (s_ctx_cat_keys[i]) {
            lv_obj_set_style_text_color(s_ctx_cat_keys[i], foc ? G3K_COL_FOCUS_MUTED : G3K_COL_TEXT_DIM, 0);
        }
        if (s_ctx_cat_lbls[i]) {
            lv_obj_set_style_text_font(s_ctx_cat_lbls[i], foc ? f->ui_bold_sm : f->ui_sm, 0);
            lv_obj_set_style_text_color(s_ctx_cat_lbls[i], foc ? G3K_COL_FOCUS_FG : G3K_COL_TEXT, 0);
        }
        if (cur) lv_obj_scroll_to_view(s_ctx_cat_rows[i], LV_ANIM_OFF);
    }
}

static void build_ctx_set_cats(void)
{
    if (!s_ctx_set_cats) return;
    const g3k_fonts_t *f = g3k_fonts_get();
    lv_group_t *g = hal_input_get_group();
    lv_obj_clean(s_ctx_set_cats);
    memset(s_ctx_cat_rows, 0, sizeof(s_ctx_cat_rows));
    memset(s_ctx_cat_keys, 0, sizeof(s_ctx_cat_keys));
    memset(s_ctx_cat_lbls, 0, sizeof(s_ctx_cat_lbls));

    for (int i = 0; i < SET_CAT_COUNT; i++) {
        bool cur = (i == s_ctx_set_cat);
        bool foc = cur && (s_ctx_set_col == 0);
        bool sel = cur && (s_ctx_set_col == 1);

        lv_obj_t *row = lv_button_create(s_ctx_set_cats);
        lv_obj_set_size(row, LV_PCT(100), CTX_ROW_H);
        lv_obj_set_style_radius(row, 0, 0);
        lv_obj_set_style_shadow_width(row, 0, 0);
        lv_obj_set_style_border_side(row, LV_BORDER_SIDE_BOTTOM, 0);
        lv_obj_set_style_border_color(row, G3K_COL_BORDER, 0);
        lv_obj_set_style_border_width(row, 1, 0);
        lv_obj_set_style_pad_hor(row, 14, 0);
        lv_obj_set_style_pad_ver(row, 0, 0);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(row, 10, 0);
        lv_obj_set_style_bg_color(row, foc ? G3K_COL_FOCUS_BG : (sel ? G3K_COL_SEL_BG : G3K_COL_SURFACE), 0);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(row, G3K_COL_SEL_BG, LV_STATE_PRESSED);
        lv_obj_add_event_cb(row, on_ctx_set_cat_click, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        if (g) lv_group_remove_obj(row);

        char kstr[2] = { s_set_cat_keys[i], '\0' };
        lv_obj_t *kl = lv_label_create(row);
        lv_label_set_text(kl, kstr);
        lv_obj_set_width(kl, 16);
        lv_obj_set_style_text_font(kl, f->mono_sm, 0);
        lv_obj_set_style_text_color(kl, foc ? G3K_COL_FOCUS_MUTED : G3K_COL_TEXT_DIM, 0);

        lv_obj_t *tl = lv_label_create(row);
        lv_label_set_text(tl, s_set_cat_names[i]);
        lv_label_set_long_mode(tl, LV_LABEL_LONG_CLIP);
        lv_obj_set_flex_grow(tl, 1);
        lv_obj_set_style_text_font(tl, foc ? f->ui_bold_sm : f->ui_sm, 0);
        lv_obj_set_style_text_color(tl, foc ? G3K_COL_FOCUS_FG : G3K_COL_TEXT, 0);

        s_ctx_cat_rows[i] = row;
        s_ctx_cat_keys[i] = kl;
        s_ctx_cat_lbls[i] = tl;
    }
}

static void update_ctx_hints(void)
{
    if (!s_ctx_scrim) return;
    s_in_ctx_hints = true;
    if (s_ctx_mode == CTX_MODE_PICKER) {
        const g3k_hint_t h[] = {
            { "Up/Down", "Select" },
            { "Enter",   "Open" },
            { "Esc",     "Close" },
        };
        ui_shell_set_hints(h, sizeof(h) / sizeof(h[0]));
    } else if (!s_ctx_on_settings) {
        if (s_ctx_custom.create != NULL) {
            const g3k_hint_t h[] = {
                { "Up/Down",    "Select" },
                { "Left/Right", "Adjust" },
                { "Enter",      "Confirm" },
                { "Tab",        "Settings" },
                { "Esc",        "Close" },
            };
            ui_shell_set_hints(h, sizeof(h) / sizeof(h[0]));
        } else {
            bool has_adj = (s_ctx_idx >= 0 && (size_t)s_ctx_idx < s_ctx_count && s_ctx_adjs[s_ctx_idx] != NULL);
            if (has_adj) {
                const g3k_hint_t h[] = {
                    { "Up/Down", "Select" },
                    { "[/]",     "Adjust" },
                    { "Tab",     "Settings" },
                    { "Esc",     "Close" },
                };
                ui_shell_set_hints(h, sizeof(h) / sizeof(h[0]));
            } else {
                const g3k_hint_t h[] = {
                    { "Up/Down", "Select" },
                    { "Enter",   "Confirm" },
                    { "Tab",     "Settings" },
                    { "Esc",     "Close" },
                };
                ui_shell_set_hints(h, sizeof(h) / sizeof(h[0]));
            }
        }
    } else if (s_ctx_set_col == 0) {
        if (s_ctx_mode == CTX_MODE_DUAL) {
            const g3k_hint_t h[] = {
                { "Up/Down", "Category" },
                { "Enter",   "Open" },
                { "Tab",     "App" },
                { "Esc",     "Close" },
            };
            ui_shell_set_hints(h, sizeof(h) / sizeof(h[0]));
        } else {
            const g3k_hint_t h[] = {
                { "Up/Down", "Category" },
                { "Enter",   "Open" },
                { "Esc",     "Close" },
            };
            ui_shell_set_hints(h, sizeof(h) / sizeof(h[0]));
        }
    } else {
        app_settings_embed_update_hints();
    }
    s_in_ctx_hints = false;
}

static void switch_ctx_tab(bool to_settings)
{
    s_ctx_on_settings = to_settings;
    if (s_ctx_tab_app && s_ctx_tab_app_lbl) {
        lv_obj_set_style_bg_color(s_ctx_tab_app, !to_settings ? G3K_COL_FOCUS_BG : G3K_COL_SURFACE_ALT, 0);
        lv_obj_set_style_text_color(s_ctx_tab_app_lbl, !to_settings ? G3K_COL_FOCUS_FG : G3K_COL_TEXT_MUTED, 0);
    }
    if (s_ctx_tab_set && s_ctx_tab_set_lbl) {
        lv_obj_set_style_bg_color(s_ctx_tab_set, to_settings ? G3K_COL_FOCUS_BG : G3K_COL_SURFACE_ALT, 0);
        lv_obj_set_style_text_color(s_ctx_tab_set_lbl, to_settings ? G3K_COL_FOCUS_FG : G3K_COL_TEXT_MUTED, 0);
    }
    if (s_ctx_app_pane) {
        if (to_settings) lv_obj_add_flag(s_ctx_app_pane, LV_OBJ_FLAG_HIDDEN);
        else             lv_obj_remove_flag(s_ctx_app_pane, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_ctx_set_pane) {
        if (to_settings) {
            if (s_ctx_set_cat >= SET_CAT_COUNT) s_ctx_set_cat = 0;
            lv_obj_remove_flag(s_ctx_set_pane, LV_OBJ_FLAG_HIDDEN);
            app_settings_embed_set_tab(s_ctx_set_cat);
            app_settings_embed_set_focused(s_ctx_set_col == 1);
            update_ctx_set_cats();
        } else {
            app_settings_embed_set_focused(false);
            lv_obj_add_flag(s_ctx_set_pane, LV_OBJ_FLAG_HIDDEN);
            update_ctx_rows();
        }
    }
    update_ctx_hints();
}

static lv_obj_t *make_ctx_tab_btn(lv_obj_t *parent, const char *label, bool to_set, lv_obj_t **out_lbl)
{
    const g3k_fonts_t *f = g3k_fonts_get();
    lv_group_t *g = hal_input_get_group();
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_set_size(btn, LV_SIZE_CONTENT, LV_PCT(100));
    lv_obj_set_style_radius(btn, 0, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_bg_color(btn, G3K_COL_SURFACE_ALT, 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_border_side(btn, LV_BORDER_SIDE_RIGHT, 0);
    lv_obj_set_style_border_color(btn, G3K_COL_BORDER, 0);
    lv_obj_set_style_border_width(btn, 1, 0);
    lv_obj_set_style_pad_hor(btn, 22, 0);
    lv_obj_set_style_pad_ver(btn, 0, 0);
    lv_obj_add_event_cb(btn, on_ctx_tab_click, LV_EVENT_CLICKED, (void *)(intptr_t)(to_set ? 1 : 0));
    if (g) lv_group_remove_obj(btn);

    lv_obj_t *lbl = lv_label_create(btn);
    lv_label_set_text(lbl, label ? label : "");
    lv_obj_set_style_text_font(lbl, f->mono_sm, 0);
    lv_obj_set_style_text_color(lbl, G3K_COL_TEXT_MUTED, 0);
    lv_obj_center(lbl);
    if (out_lbl) *out_lbl = lbl;
    return btn;
}

static void open_ctx_internal(ctx_mode_t mode, const char *title,
                              const g3k_ctx_item_t *items, size_t count,
                              const g3k_ctx_custom_t *custom)
{
    ui_shell_close_ctx();
    if (mode != CTX_MODE_SETTINGS && !custom && (!items || count == 0)) return;

    ui_shell_blur_input();
    hal_audio_play(HAL_SFX_MENU);

    s_ctx_mode        = mode;
    s_ctx_on_settings = (mode == CTX_MODE_SETTINGS);
    memset(&s_ctx_custom, 0, sizeof(s_ctx_custom));
    if (custom) s_ctx_custom = *custom;
    snprintf(s_ctx_title, sizeof(s_ctx_title), "%s", title ? title : "MENU");

    if (items && count > 0) {
        if (count > MAX_CTX_ITEMS) count = MAX_CTX_ITEMS;
        s_ctx_count = count;
        s_ctx_idx   = 0;
        for (size_t i = 0; i < count; i++) {
            snprintf(s_ctx_labels[i], sizeof(s_ctx_labels[i]), "%s", items[i].label ? items[i].label : "");
            snprintf(s_ctx_rights[i], sizeof(s_ctx_rights[i]), "%s", items[i].right ? items[i].right : "");
            s_ctx_cbs[i]  = items[i].cb;
            s_ctx_adjs[i] = items[i].adj_cb;
            s_ctx_uds[i]  = items[i].user_data;
        }
    } else {
        s_ctx_count = 0;
        s_ctx_idx   = 0;
    }

    bool is_elf = (s_cur_app == G3K_APP_ELF_APPS);
    bool is_fs  = is_elf || (s_keybar && lv_obj_has_flag(s_keybar, LV_OBJ_FLAG_HIDDEN));
    s_ctx_scrim = lv_obj_create(lv_layer_top());
    lv_obj_set_size(s_ctx_scrim, G3K_SCREEN_W, is_fs ? G3K_SCREEN_H : G3K_CONTENT_H);
    lv_obj_align(s_ctx_scrim, LV_ALIGN_TOP_LEFT, 0, is_fs ? 0 : G3K_STATUS_BAR_H);
    lv_obj_remove_flag(s_ctx_scrim, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(s_ctx_scrim, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_ctx_scrim, is_elf ? LV_OPA_TRANSP : LV_OPA_70, 0);
    lv_obj_set_style_border_width(s_ctx_scrim, 0, 0);
    lv_obj_set_style_radius(s_ctx_scrim, 0, 0);
    lv_obj_set_style_pad_all(s_ctx_scrim, 0, 0);
    lv_obj_add_event_cb(s_ctx_scrim, on_ctx_scrim_click, LV_EVENT_CLICKED, NULL);

    lv_obj_t *box = lv_obj_create(s_ctx_scrim);
    if (mode == CTX_MODE_PICKER) {
        int32_t h = (int32_t)(40 + s_ctx_count * CTX_ROW_H + 2);
        if (h > 520) h = 520;
        lv_obj_set_size(box, 420, h);
    } else {
        lv_obj_set_size(box, 900, 520);
    }
    lv_obj_center(box);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(box, G3K_COL_CTX_BG, 0);
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(box, G3K_COL_CTX_BORDER, 0);
    lv_obj_set_style_border_width(box, 1, 0);
    lv_obj_set_style_radius(box, 0, 0);
    lv_obj_set_style_pad_all(box, 0, 0);
    lv_obj_set_flex_flow(box, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(box, 0, 0);

    if (mode == CTX_MODE_PICKER) {
        g3k_ui_pane_hdr(box, s_ctx_title, "", NULL);
        s_ctx_list = lv_obj_create(box);
        lv_obj_set_size(s_ctx_list, LV_PCT(100), LV_PCT(100));
        lv_obj_set_flex_grow(s_ctx_list, 1);
        lv_obj_set_style_bg_color(s_ctx_list, G3K_COL_CTX_BG, 0);
        lv_obj_set_style_bg_opa(s_ctx_list, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(s_ctx_list, 0, 0);
        lv_obj_set_style_radius(s_ctx_list, 0, 0);
        lv_obj_set_style_pad_all(s_ctx_list, 0, 0);
        lv_obj_set_flex_flow(s_ctx_list, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_pad_row(s_ctx_list, 0, 0);
        build_ctx_rows();
        update_ctx_hints();
        return;
    }

    /* Title bar: Dual-Tab when App+Settings, clean "SETTINGS" bar when Settings-only */
    if (mode == CTX_MODE_DUAL) {
        lv_obj_t *tbar = lv_obj_create(box);
        lv_obj_remove_flag(tbar, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_size(tbar, LV_PCT(100), 40);
        lv_obj_set_style_bg_color(tbar, G3K_COL_SURFACE_ALT, 0);
        lv_obj_set_style_bg_opa(tbar, LV_OPA_COVER, 0);
        lv_obj_set_style_border_side(tbar, LV_BORDER_SIDE_BOTTOM, 0);
        lv_obj_set_style_border_color(tbar, G3K_COL_BORDER_STRONG, 0);
        lv_obj_set_style_border_width(tbar, 1, 0);
        lv_obj_set_style_radius(tbar, 0, 0);
        lv_obj_set_style_pad_all(tbar, 0, 0);
        lv_obj_set_flex_flow(tbar, LV_FLEX_FLOW_ROW);
        lv_obj_set_style_pad_column(tbar, 0, 0);

        s_ctx_tab_app = make_ctx_tab_btn(tbar, s_ctx_title, false, &s_ctx_tab_app_lbl);
        s_ctx_tab_set = make_ctx_tab_btn(tbar, "SETTINGS",  true,  &s_ctx_tab_set_lbl);

        s_ctx_app_pane = lv_obj_create(box);
        lv_obj_set_size(s_ctx_app_pane, LV_PCT(100), LV_PCT(100));
        lv_obj_set_flex_grow(s_ctx_app_pane, 1);
        lv_obj_set_style_bg_color(s_ctx_app_pane, G3K_COL_CTX_BG, 0);
        lv_obj_set_style_bg_opa(s_ctx_app_pane, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(s_ctx_app_pane, 0, 0);
        lv_obj_set_style_radius(s_ctx_app_pane, 0, 0);
        lv_obj_set_style_pad_all(s_ctx_app_pane, 0, 0);
        lv_obj_set_flex_flow(s_ctx_app_pane, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_pad_row(s_ctx_app_pane, 0, 0);
        if (s_ctx_custom.create) {
            lv_obj_remove_flag(s_ctx_app_pane, LV_OBJ_FLAG_SCROLLABLE);
            s_ctx_list = NULL;
        } else {
            s_ctx_list = s_ctx_app_pane;
        }
    } else {
        g3k_ui_pane_hdr(box, "SETTINGS", "", NULL);
    }

    /* 2-column Settings pane */
    s_ctx_set_pane = lv_obj_create(box);
    lv_obj_set_size(s_ctx_set_pane, LV_PCT(100), LV_PCT(100));
    lv_obj_set_flex_grow(s_ctx_set_pane, 1);
    lv_obj_remove_flag(s_ctx_set_pane, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(s_ctx_set_pane, G3K_COL_BG, 0);
    lv_obj_set_style_bg_opa(s_ctx_set_pane, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_ctx_set_pane, 0, 0);
    lv_obj_set_style_radius(s_ctx_set_pane, 0, 0);
    lv_obj_set_style_pad_all(s_ctx_set_pane, 0, 0);
    lv_obj_set_flex_flow(s_ctx_set_pane, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(s_ctx_set_pane, 0, 0);

    s_ctx_set_cats = g3k_ui_pane(s_ctx_set_pane, G3K_COL_SURFACE);
    lv_obj_set_size(s_ctx_set_cats, 230, LV_PCT(100));
    lv_obj_set_style_border_side(s_ctx_set_cats, LV_BORDER_SIDE_RIGHT, 0);
    lv_obj_set_style_border_color(s_ctx_set_cats, G3K_COL_BORDER, 0);
    lv_obj_set_style_border_width(s_ctx_set_cats, 1, 0);
    lv_obj_set_flex_flow(s_ctx_set_cats, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_ctx_set_cats, 0, 0);

    s_ctx_set_body = g3k_ui_pane(s_ctx_set_pane, G3K_COL_BG);
    lv_obj_set_height(s_ctx_set_body, LV_PCT(100));
    lv_obj_set_flex_grow(s_ctx_set_body, 1);
    lv_obj_remove_flag(s_ctx_set_body, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(s_ctx_set_body, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_ctx_set_body, 0, 0);

    app_settings_embed_create(s_ctx_set_body, on_ctx_settings_focus, on_ctx_settings_leave);
    if (s_ctx_custom.create && s_ctx_app_pane) {
        if (!s_ctx_custom.create(s_ctx_app_pane, s_ctx_custom.ctx)) {
            s_ctx_suppress_close_cb = true;
            ui_shell_close_ctx();
            s_ctx_suppress_close_cb = false;
            return;
        }
    } else if (s_ctx_list) {
        build_ctx_rows();
    }
    build_ctx_set_cats();
    switch_ctx_tab(mode == CTX_MODE_SETTINGS);
}

void ui_shell_open_ctx(const char *title, const g3k_ctx_item_t *items, size_t count)
{
    s_ctx_set_col = 0;
    open_ctx_internal(CTX_MODE_DUAL, title, items, count, NULL);
}

void ui_shell_open_ctx_custom(const char *title, const g3k_ctx_custom_t *custom)
{
    if (!custom || !custom->create) return;
    s_ctx_set_col = 0;
    open_ctx_internal(CTX_MODE_DUAL, title, NULL, 0, custom);
}

void ui_shell_open_settings(void)
{
    open_ctx_internal(CTX_MODE_SETTINGS, NULL, NULL, 0, NULL);
}

void ui_shell_open_picker(const char *title, const g3k_ctx_item_t *items, size_t count)
{
    open_ctx_internal(CTX_MODE_PICKER, title, items, count, NULL);
}

void ui_shell_close_ctx(void)
{
    if (s_ctx_scrim) {
        if (s_ctx_custom.destroy) {
            void (*destroy_fn)(void *) = s_ctx_custom.destroy;
            void *custom_ctx = s_ctx_custom.ctx;
            memset(&s_ctx_custom, 0, sizeof(s_ctx_custom));
            destroy_fn(custom_ctx);
        } else {
            memset(&s_ctx_custom, 0, sizeof(s_ctx_custom));
        }
        if (s_ctx_mode != CTX_MODE_PICKER) {
            app_settings_embed_destroy();
        }
        lv_obj_delete(s_ctx_scrim);
        s_ctx_scrim       = NULL;
        s_ctx_tab_app     = NULL;
        s_ctx_tab_app_lbl = NULL;
        s_ctx_tab_set     = NULL;
        s_ctx_tab_set_lbl = NULL;
        s_ctx_app_pane    = NULL;
        s_ctx_list        = NULL;
        s_ctx_set_pane    = NULL;
        s_ctx_set_cats    = NULL;
        s_ctx_set_body    = NULL;
        memset(s_ctx_rows,     0, sizeof(s_ctx_rows));
        memset(s_ctx_lbl_l,    0, sizeof(s_ctx_lbl_l));
        memset(s_ctx_lbl_r,    0, sizeof(s_ctx_lbl_r));
        memset(s_ctx_cat_rows, 0, sizeof(s_ctx_cat_rows));
        memset(s_ctx_cat_keys, 0, sizeof(s_ctx_cat_keys));
        memset(s_ctx_cat_lbls, 0, sizeof(s_ctx_cat_lbls));
        s_ctx_count       = 0;
        if (!s_is_refreshing) {
            s_ctx_set_col = 0;
        }
        if (s_has_saved_hints) {
            g3k_hint_t rh[MAX_SAVED_HINTS];
            for (size_t i = 0; i < s_saved_hint_cnt; i++) {
                rh[i].key   = s_saved_hint_keys[i];
                rh[i].label = s_saved_hint_lbls[i];
            }
            s_in_ctx_hints = true;
            ui_shell_set_hints(rh, s_saved_hint_cnt);
            s_in_ctx_hints = false;
        }
        if (!s_is_refreshing && !s_ctx_suppress_close_cb && s_ctx_close_cb) {
            void (*cb)(void *) = s_ctx_close_cb;
            void *ctx = s_ctx_close_ctx;
            cb(ctx);
        }
    }
}

void ui_shell_set_ctx_close_cb(void (*cb)(void *), void *ctx)
{
    s_ctx_close_cb  = cb;
    s_ctx_close_ctx = ctx;
}

bool ui_shell_is_ctx_open(void)
{
    return s_ctx_scrim != NULL;
}

/* ==================== BOTTOM KEYBAR HINTS ==================== */
static void render_key_hints(const g3k_hint_t *hints, size_t count, hal_input_mode_t mode)
{
    if (!s_key_hints) return;
    s_rendered_input_mode = mode;
    const g3k_fonts_t *f = g3k_fonts_get();
    lv_obj_clean(s_key_hints);

    for (size_t i = 0; i < count; i++) {
        lv_obj_t *item = lv_obj_create(s_key_hints);
        lv_obj_remove_flag(item, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_size(item, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
        lv_obj_set_style_bg_opa(item, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(item, 0, 0);
        lv_obj_set_style_pad_all(item, 0, 0);
        lv_obj_set_flex_flow(item, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(item, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(item, 7, 0);

        const lv_image_dsc_t *ico = ui_key_icon_for_mode(hints[i].key, (int)mode);
        if (ico) {
            lv_obj_t *img = lv_image_create(item);
            lv_image_set_src(img, ico);
            lv_obj_set_style_image_recolor(img, G3K_COL_TEXT, 0);
            lv_obj_set_style_image_recolor_opa(img, LV_OPA_COVER, 0);
        } else {
            lv_obj_t *cap = lv_obj_create(item);
            lv_obj_remove_flag(cap, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_set_size(cap, LV_SIZE_CONTENT, 20);
            lv_obj_set_style_bg_color(cap, G3K_COL_SURFACE_ALT, 0);
            lv_obj_set_style_bg_opa(cap, LV_OPA_COVER, 0);
            lv_obj_set_style_border_color(cap, G3K_COL_BORDER_STRONG, 0);
            lv_obj_set_style_border_width(cap, 1, 0);
            lv_obj_set_style_radius(cap, 0, 0);
            lv_obj_set_style_pad_hor(cap, 6, 0);
            lv_obj_set_style_pad_ver(cap, 0, 0);

            lv_obj_t *kl = lv_label_create(cap);
            lv_label_set_text(kl, hints[i].key ? hints[i].key : "");
            lv_obj_set_style_text_font(kl, f->mono_sm, 0);
            lv_obj_set_style_text_color(kl, G3K_COL_TEXT, 0);
            lv_obj_center(kl);
        }

        lv_obj_t *ll = lv_label_create(item);
        lv_label_set_text(ll, hints[i].label ? hints[i].label : "");
        lv_obj_set_style_text_font(ll, f->ui_xs, 0);
        lv_obj_set_style_text_color(ll, G3K_COL_TEXT_MUTED, 0);
    }
}

static void sync_hint_input_mode(void)
{
    if (!s_key_hints || s_cur_hint_cnt == 0) return;
    hal_input_mode_t cur = hal_input_get_mode();
    if (cur == s_rendered_input_mode) return;
    g3k_hint_t rh[MAX_SAVED_HINTS];
    for (size_t i = 0; i < s_cur_hint_cnt; i++) {
        rh[i].key   = s_cur_hint_keys[i];
        rh[i].label = s_cur_hint_lbls[i];
    }
    render_key_hints(rh, s_cur_hint_cnt, cur);
}

void ui_shell_set_hints(const g3k_hint_t *hints, size_t count)
{
    if (!s_key_hints) return;
    size_t n = count < MAX_SAVED_HINTS ? count : MAX_SAVED_HINTS;
    for (size_t i = 0; i < n; i++) {
        snprintf(s_cur_hint_keys[i], sizeof(s_cur_hint_keys[i]), "%s", hints[i].key ? hints[i].key : "");
        snprintf(s_cur_hint_lbls[i], sizeof(s_cur_hint_lbls[i]), "%s", hints[i].label ? hints[i].label : "");
    }
    s_cur_hint_cnt = n;
    if (!s_in_ctx_hints && !s_ctx_scrim) {
        memcpy(s_saved_hint_keys, s_cur_hint_keys, sizeof(s_saved_hint_keys));
        memcpy(s_saved_hint_lbls, s_cur_hint_lbls, sizeof(s_saved_hint_lbls));
        s_saved_hint_cnt  = n;
        s_has_saved_hints = true;
    }
    render_key_hints(hints, count, hal_input_get_mode());
}

void ui_shell_set_status_right(const char *text)
{
    if (!s_key_right) return;
    lv_label_set_text(s_key_right, text ? text : "");
}

static bool s_top_title_overridden = false;

static void shell_get_hostname(char *out, size_t sz)
{
    g3k_state_lock();
    snprintf(out, sz, "%s", g3k_state_get()->settings.hostname);
    g3k_state_unlock();
    if (!out[0]) snprintf(out, sz, "GADGET3000");
}

void ui_shell_refresh_hostname(void)
{
    if (!s_lbl_brand || s_top_title_overridden) return;
    char host[32];
    shell_get_hostname(host, sizeof(host));
    lv_label_set_text(s_lbl_brand, host);
}

void ui_shell_set_top_title(const char *primary, const char *secondary)
{
    if (!s_lbl_brand || !s_lbl_sep || !s_lbl_app) return;
    if (!primary || !primary[0]) {
        s_top_title_overridden = false;
        char host[32];
        shell_get_hostname(host, sizeof(host));
        lv_label_set_text(s_lbl_brand, host);
        if (s_cur_app == G3K_APP_LAUNCHER) {
            lv_obj_add_flag(s_lbl_sep, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(s_lbl_app, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_label_set_text(s_lbl_app, app_title(s_cur_app));
            lv_obj_remove_flag(s_lbl_sep, LV_OBJ_FLAG_HIDDEN);
            lv_obj_remove_flag(s_lbl_app, LV_OBJ_FLAG_HIDDEN);
        }
        return;
    }
    s_top_title_overridden = true;
    lv_label_set_text(s_lbl_brand, primary);
    if (secondary && secondary[0]) {
        lv_label_set_text(s_lbl_app, secondary);
        lv_obj_remove_flag(s_lbl_sep, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s_lbl_app, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(s_lbl_sep, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_lbl_app, LV_OBJ_FLAG_HIDDEN);
    }
}

void ui_shell_set_fullscreen(bool fullscreen)
{
    s_fullscreen = fullscreen;
    if (!s_bar || !s_keybar || !s_content) return;
    if (s_sd_missing_active) {
        /* Keep top bar visible and hide content + bottom tooltip while SD is missing */
        lv_obj_remove_flag(s_bar, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_content, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_keybar, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    if (fullscreen) {
        lv_obj_add_flag(s_bar, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_keybar, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_size(s_content, G3K_SCREEN_W, G3K_SCREEN_H);
        lv_obj_align(s_content, LV_ALIGN_TOP_LEFT, 0, 0);
    } else {
        lv_obj_remove_flag(s_bar, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s_keybar, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_size(s_content, G3K_SCREEN_W, G3K_CONTENT_H);
        lv_obj_align(s_content, LV_ALIGN_TOP_LEFT, 0, G3K_STATUS_BAR_H);
    }
}

bool ui_shell_is_fullscreen(void)
{
    return s_fullscreen;
}

static void close_tmr_alert_overlay(void);

/* ==================== GLOBAL KEYBOARD ROUTING ==================== */
static bool shell_key_intercept(uint32_t lv_key, uint8_t mod, uint8_t hid, void *ctx)
{
    (void)ctx;
    sync_hint_input_mode();
    bool ctrl  = (mod & (HAL_MOD_LCTRL  | HAL_MOD_RCTRL))  != 0;
    bool shift = (mod & (HAL_MOD_LSHIFT | HAL_MOD_RSHIFT)) != 0;
    bool alt   = (mod & (HAL_MOD_LALT   | HAL_MOD_RALT))   != 0;

    /* 0a. Global screenshot shortcut: Alt+P or PrintScreen (works across all apps & modals).
     *     Ignore auto-repeat so holding the shortcut captures a single frame (Audit A17). */
    if (HAL_IS_SCREENSHOT_KEY(lv_key, mod, hid)) {
        if (!hal_input_is_key_repeat()) {
            g3k_screenshot_take_async();
        }
        return true;
    }

    /* 0b. Global Timer / RTC Alarm ringing overlay intercepts keys first */
    if (s_tmr_alert_scrim) {
        g3k_timer_alert_t al;
        bool act = g3k_timer_svc_get_alert(&al);
        if (!act) {
            close_tmr_alert_overlay();
        } else {
            if (al.is_alarm && !ctrl && !alt && (lv_key == 's' || lv_key == 'S')) {
                g3k_timer_svc_snooze(5);
                close_tmr_alert_overlay();
                return true;
            }
            if (lv_key == LV_KEY_ENTER || lv_key == LV_KEY_ESC || lv_key == ' ') {
                g3k_timer_svc_dismiss();
                close_tmr_alert_overlay();
                return true;
            }
            return true; /* Swallow other keys while ringing modal is up */
        }
    }

    /* 0. Global IME switch shortcuts:
     *    Ctrl + Space         -> toggle Chinese <-> English (A <-> 拼/五)
     *    Ctrl+Shift+Space / Alt+Space -> switch Pinyin <-> Wubi86 (拼 <-> 五) */
    if (hid == 0x2C || lv_key == ' ') {
        if (ctrl && !shift && !alt) {
            g3k_ime_toggle_cn_en();
            hal_audio_play(HAL_SFX_NAV);
            ui_shell_refresh_ime_ui();
            return true;
        }
        if ((ctrl && shift) || (alt && !ctrl)) {
            g3k_ime_toggle_scheme();
            persist_ime_scheme();
            hal_audio_play(HAL_SFX_NAV);
            ui_shell_refresh_ime_ui();
            return true;
        }
    }

    /* 1. Modal Alt+Z panel intercepts keys when open (yields to Settings or custom text-edit modal) */
    bool custom_modal = (!s_ctx_on_settings && s_ctx_custom.has_modal &&
                         s_ctx_custom.has_modal(s_ctx_custom.ctx));
    if (s_ctx_scrim && !app_settings_embed_has_modal() && !custom_modal) {
        if (HAL_IS_MENU_KEY(lv_key, mod, hid)) {
            hal_audio_play(HAL_SFX_BACK);
            ui_shell_close_ctx();
            return true;
        }
        if (HAL_IS_QUIT_KEY(lv_key, mod, hid)) {
            hal_audio_play(HAL_SFX_BACK);
            ui_shell_close_ctx();
            if (s_cur_app != G3K_APP_LAUNCHER &&
                !(s_exit_guard_cb && s_exit_guard_cb(s_exit_guard_ctx))) {
                ui_shell_open_app(G3K_APP_LAUNCHER);
            }
            return true;
        }
        if (s_ctx_mode == CTX_MODE_DUAL &&
            (hid == 0x2B || lv_key == LV_KEY_NEXT || lv_key == LV_KEY_PREV || lv_key == '\t')) {
            hal_audio_play(HAL_SFX_NAV);
            switch_ctx_tab(!s_ctx_on_settings);
            return true;
        }
        if (s_ctx_on_settings && s_ctx_mode != CTX_MODE_PICKER) {
            if (s_ctx_set_col == 1) {
                return app_settings_embed_handle_key(lv_key, mod, hid);
            }
            /* Left column: 9 Settings categories */
            if (lv_key == LV_KEY_ESC) {
                hal_audio_play(HAL_SFX_BACK);
                ui_shell_close_ctx();
                return true;
            }
            if (lv_key == LV_KEY_DOWN) {
                s_ctx_set_cat = (s_ctx_set_cat + 1) % SET_CAT_COUNT;
                hal_audio_play(HAL_SFX_NAV);
                app_settings_embed_set_tab(s_ctx_set_cat);
                update_ctx_set_cats();
                return true;
            }
            if (lv_key == LV_KEY_UP) {
                s_ctx_set_cat = (s_ctx_set_cat + SET_CAT_COUNT - 1) % SET_CAT_COUNT;
                hal_audio_play(HAL_SFX_NAV);
                app_settings_embed_set_tab(s_ctx_set_cat);
                update_ctx_set_cats();
                return true;
            }
            if (lv_key == LV_KEY_RIGHT || lv_key == LV_KEY_ENTER) {
                hal_audio_play(HAL_SFX_NAV);
                s_ctx_set_col = 1;
                app_settings_embed_set_tab(s_ctx_set_cat);
                app_settings_embed_set_focused(true);
                update_ctx_set_cats();
                update_ctx_hints();
                return true;
            }
            if (!ctrl && !alt && lv_key >= '1' && lv_key <= '9') {
                int target = (int)(lv_key - '1');
                hal_audio_play(HAL_SFX_NAV);
                s_ctx_set_cat = target;
                s_ctx_set_col = 1;
                app_settings_embed_set_tab(target);
                app_settings_embed_set_focused(true);
                update_ctx_set_cats();
                update_ctx_hints();
                return true;
            }
            return true;
        }

        /* App tab (custom embedded view or standard list) / Picker list */
        if (s_ctx_custom.handle_key) {
            return s_ctx_custom.handle_key(lv_key, mod, hid, s_ctx_custom.ctx);
        }
        if (lv_key == LV_KEY_ESC) {
            hal_audio_play(HAL_SFX_BACK);
            ui_shell_close_ctx();
        } else if (lv_key == LV_KEY_DOWN && s_ctx_count > 0) {
            s_ctx_idx = (s_ctx_idx + 1) % (int)s_ctx_count;
            hal_audio_play(HAL_SFX_NAV);
            update_ctx_rows();
            update_ctx_hints();
        } else if (lv_key == LV_KEY_UP && s_ctx_count > 0) {
            s_ctx_idx = (s_ctx_idx - 1 + (int)s_ctx_count) % (int)s_ctx_count;
            hal_audio_play(HAL_SFX_NAV);
            update_ctx_rows();
            update_ctx_hints();
        } else if ((lv_key == '[' || lv_key == ']') && s_ctx_count > 0 && s_ctx_adjs[s_ctx_idx]) {
            int delta = (lv_key == ']') ? 1 : -1;
            s_ctx_adjs[s_ctx_idx](delta, s_ctx_rights[s_ctx_idx], sizeof(s_ctx_rights[0]), s_ctx_uds[s_ctx_idx]);
            hal_audio_play(HAL_SFX_NAV);
            update_ctx_rows();
        } else if (lv_key == LV_KEY_ENTER) {
            run_ctx_item(s_ctx_idx);
        }
        return true;
    }

    /* 1b. While SD card is missing/abnormal, hide menu & block app navigation (Alt+Z Settings still allowed) */
    if (s_sd_missing_active) {
        if (HAL_IS_MENU_KEY(lv_key, mod, hid)) {
            hal_audio_play(HAL_SFX_MENU);
            s_ctx_set_col = 0;
            ui_shell_open_settings();
        }
        return true;
    }

    /* 2. Alt + Q exits current app back to Home (unless blocked by exit guard) */
    if (HAL_IS_QUIT_KEY(lv_key, mod, hid) && s_cur_app != G3K_APP_LAUNCHER) {
        if (g3k_ime_is_composing()) {
            g3k_ime_reset();
            ui_shell_refresh_ime_ui();
        }
        if (s_exit_guard_cb && s_exit_guard_cb(s_exit_guard_ctx)) {
            return true;
        }
        hal_audio_play(HAL_SFX_BACK);
        ui_shell_open_app(G3K_APP_LAUNCHER);
        return true;
    }

    /* 4. If user is typing in custom editor or textarea/dropdown:
     *    route through IME first, allow Alt+Z (menu) and Ctrl+S/Cmd+S (save). */
    if (ui_shell_is_typing()) {
        if (lv_key == HAL_KEY_VOL_UP || lv_key == HAL_KEY_VOL_DOWN || lv_key == HAL_KEY_MUTE) {
            return true;
        }
        bool save_mod = (mod & (HAL_MOD_LCTRL | HAL_MOD_RCTRL | HAL_MOD_LGUI | HAL_MOD_RGUI)) != 0;
        bool is_save  = save_mod && (hid == 0x16 || lv_key == 0x13);
        if (HAL_IS_MENU_KEY(lv_key, mod, hid) || is_save) {
            if (g3k_ime_is_composing()) {
                g3k_ime_reset();
                ui_shell_refresh_ime_ui();
            }
            /* Fall through to active app handler */
        } else if (lv_key == LV_KEY_ESC && !g3k_ime_is_composing()) {
            if (s_custom_key_cb && s_custom_key_cb(lv_key, mod, hid, s_custom_ctx)) {
                return true;
            }
            hal_audio_play(HAL_SFX_BACK);
            ui_shell_blur_input();
            return true;
        } else if (s_custom_key_cb && !s_custom_cmt_cb) {
            return s_custom_key_cb(lv_key, mod, hid, s_custom_ctx);
        } else {
            g3k_ime_result_t ir = g3k_ime_process_key(lv_key, mod, hid);
            if (ir.commit[0]) deliver_ime_commit(ir.commit);
            if (ir.ui_dirty)  ui_shell_refresh_ime_ui();
            if (ir.handled)   return true;

            if (s_custom_key_cb) {
                return s_custom_key_cb(lv_key, mod, hid, s_custom_ctx);
            }
            return false;
        }
    }

    /* 5. Active app menu-driven keyboard handler */
    if (s_app_key_cb && s_app_key_cb(lv_key, mod, hid, s_app_key_ctx)) {
        return true;
    }

    /* 5b. Media volume/mute keys are passthrough-only for ELF apps; never control system audio */
    if (lv_key == HAL_KEY_VOL_UP || lv_key == HAL_KEY_VOL_DOWN || lv_key == HAL_KEY_MUTE) {
        return true;
    }

    /* 6. ESC exits back to Home for all apps except those handling ESC directly */
    if (lv_key == LV_KEY_ESC &&
        s_cur_app != G3K_APP_LAUNCHER &&
        s_cur_app != G3K_APP_MARKDOWN &&
        s_cur_app != G3K_APP_SERIAL &&
        s_cur_app != G3K_APP_SSH &&
        s_cur_app != G3K_APP_TELNET &&
        s_cur_app != G3K_APP_KVM &&
        s_cur_app != G3K_APP_DICT &&
        s_cur_app != G3K_APP_CALC &&
        s_cur_app != G3K_APP_TIMER &&
        s_cur_app != G3K_APP_ALARM &&
        s_cur_app != G3K_APP_WORLDCLOCK &&
        s_cur_app != G3K_APP_ELF_APPS) {
        if (s_exit_guard_cb && s_exit_guard_cb(s_exit_guard_ctx)) {
            return true;
        }
        hal_audio_play(HAL_SFX_BACK);
        ui_shell_open_app(G3K_APP_LAUNCHER);
        return true;
    }

    return false;
}

/* ==================== APP LIFECYCLE ==================== */
static void on_back_click(lv_event_t *e)
{
    (void)e;
    if (s_sd_missing_active) return;
    if (s_cur_app != G3K_APP_LAUNCHER) {
        if (s_exit_guard_cb && s_exit_guard_cb(s_exit_guard_ctx)) {
            return;
        }
        hal_audio_play(HAL_SFX_BACK);
        ui_shell_open_app(G3K_APP_LAUNCHER);
    }
}

static void destroy_current_app(void)
{
    s_app_key_cb     = NULL;
    s_app_key_ctx    = NULL;
    s_exit_guard_cb  = NULL;
    s_exit_guard_ctx = NULL;
    ui_shell_close_ctx();
    ui_shell_blur_input();
    ui_shell_set_fullscreen(false);
    ui_shell_set_status_right("");

    switch (s_cur_app) {
    case G3K_APP_LAUNCHER: ui_launcher_destroy(); break;
    case G3K_APP_MARKDOWN: app_markdown_destroy(); break;
    case G3K_APP_SERIAL:   app_serial_destroy(); break;
    case G3K_APP_SSH:      app_ssh_destroy(); break;
    case G3K_APP_TELNET:   app_telnet_destroy(); break;
    case G3K_APP_UVC:      app_uvc_destroy(); break;
    case G3K_APP_FILES:    app_files_destroy(); break;
    case G3K_APP_VIDEO:    app_video_destroy(); break;
    case G3K_APP_KVM:      app_kvm_destroy(); break;
    case G3K_APP_TODO:     app_todo_destroy(); break;
    case G3K_APP_DICT:     app_dict_destroy(); break;
    case G3K_APP_CALC:     app_calc_destroy(); break;
    case G3K_APP_WEATHER:  app_weather_destroy(); break;
    case G3K_APP_CALENDAR:   app_calendar_destroy(); break;
    case G3K_APP_NETDIAG:    app_netdiag_destroy(); break;
    case G3K_APP_TIMER:      app_timer_destroy(); break;
    case G3K_APP_ALARM:      app_alarm_destroy(); break;
    case G3K_APP_WORLDCLOCK: app_worldclock_destroy(); break;
    case G3K_APP_ELF_APPS:   app_elf_destroy(); break;
    default: break;
    }

    ui_shell_set_status_right("");
    lv_obj_clean(s_content);
    lv_image_cache_drop(NULL);
}

static void log_mem_stats(const char *where)
{
    size_t sram  = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    size_t psram = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    lv_mem_monitor_t mon = {0};
    lv_mem_monitor(&mon);
    ESP_LOGI(TAG, "[%s] app=%d | free SRAM=%u KB PSRAM=%u KB | LVGL used=%u%% frag=%u%%",
             where, (int)s_cur_app, (unsigned)(sram / 1024), (unsigned)(psram / 1024),
             (unsigned)mon.used_pct, (unsigned)mon.frag_pct);
}

static void update_breadcrumb(g3k_app_id_t app_id)
{
    s_top_title_overridden = false;
    char host[32];
    shell_get_hostname(host, sizeof(host));
    lv_label_set_text(s_lbl_brand, host);
    if (app_id == G3K_APP_LAUNCHER) {
        lv_obj_add_flag(s_lbl_sep, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_lbl_app, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_label_set_text(s_lbl_app, app_title(app_id));
        lv_obj_remove_flag(s_lbl_sep, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s_lbl_app, LV_OBJ_FLAG_HIDDEN);
    }
}

static void apply_shell_styles(void);
static void sync_sd_missing_state(bool sd_ok, bool force);

static void open_app_now(g3k_app_id_t app_id, const char *md_path)
{
    if (app_id == G3K_APP_SETTINGS) {
        s_ctx_set_col = 0;
        ui_shell_open_settings();
        return;
    }
    destroy_current_app();
    if (s_cur_app == G3K_APP_MARKDOWN) {
        /* Only replace fonts once the document and all of its widgets have closed. */
        g3k_state_lock();
        int delta = g3k_state_get()->settings.font_delta;
        g3k_theme_id_t theme = g3k_state_get()->settings.theme;
        g3k_state_unlock();
        bool fonts = delta != g3k_fonts_get_delta();
        if (fonts) g3k_fonts_set_delta(delta);
        if (fonts || theme != g3k_theme_get()) {
            g3k_theme_set(theme);
            apply_shell_styles();
            if (fonts) g3k_fonts_release_old();
        }
    }
    s_cur_app = app_id;
    hal_power_set_idle_inhibit(s_cur_app != G3K_APP_LAUNCHER);
    update_breadcrumb(app_id);

    hal_input_set_intercept(shell_key_intercept, NULL);

    switch (app_id) {
    case G3K_APP_LAUNCHER: ui_launcher_create(s_content); break;
    case G3K_APP_MARKDOWN: app_markdown_create(s_content, md_path); break;
    case G3K_APP_SERIAL:   app_serial_create(s_content); break;
    case G3K_APP_SSH:      app_ssh_create(s_content); break;
    case G3K_APP_TELNET:   app_telnet_create(s_content); break;
    case G3K_APP_UVC:      app_uvc_create(s_content); break;
    case G3K_APP_FILES:    app_files_create(s_content); break;
    case G3K_APP_VIDEO:    app_video_create(s_content); break;
    case G3K_APP_KVM:      app_kvm_create(s_content); break;
    case G3K_APP_TODO:     app_todo_create(s_content); break;
    case G3K_APP_DICT:     app_dict_create(s_content); break;
    case G3K_APP_CALC:     app_calc_create(s_content); break;
    case G3K_APP_WEATHER:  app_weather_create(s_content); break;
    case G3K_APP_CALENDAR:   app_calendar_create(s_content); break;
    case G3K_APP_NETDIAG:    app_netdiag_create(s_content); break;
    case G3K_APP_TIMER:      app_timer_create(s_content); break;
    case G3K_APP_ALARM:      app_alarm_create(s_content); break;
    case G3K_APP_WORLDCLOCK: app_worldclock_create(s_content); break;
    case G3K_APP_ELF_APPS:   app_elf_create(s_content, md_path); break;
    default:
        ui_launcher_create(s_content);
        s_cur_app = G3K_APP_LAUNCHER;
        hal_power_set_idle_inhibit(false);
        break;
    }

    if (!s_custom_key_cb) {
        ui_shell_blur_input();
    }
    sync_sd_missing_state(hal_sdcard_is_mounted(), true);
    log_mem_stats("switch");
}

static void nav_async_cb(void *arg)
{
    (void)arg;
    s_nav_pending = false;
    bool ref_f = s_pending_refresh_fonts;
    bool ref_t = s_pending_refresh_theme;
    g3k_app_id_t target = s_pending_app;
    char md_copy[sizeof(s_pending_md_path)] = {0};
    bool has_md = s_pending_has_md;
    if (has_md) snprintf(md_copy, sizeof(md_copy), "%s", s_pending_md_path);

    s_pending_refresh_fonts = false;
    s_pending_refresh_theme = false;
    s_pending_has_md = false;

    if (ref_f || ref_t) {
        bool reopen_set = (s_ctx_scrim != NULL && s_ctx_mode != CTX_MODE_PICKER && s_ctx_on_settings);
        int  saved_cat  = s_ctx_set_cat;
        int  saved_col  = s_ctx_set_col;
        s_is_refreshing = true;
        apply_shell_styles();
        if (s_cur_app != G3K_APP_MARKDOWN && !(s_cur_app == G3K_APP_ELF_APPS && app_elf_has_live_task())) {
            open_app_now(s_cur_app, NULL);
        }
        s_is_refreshing = false;
        if (ref_f) {
            /* Safe to destroy old TinyTTF instances now that every widget uses new fonts */
            g3k_fonts_release_old();
        }
        if (reopen_set) {
            s_ctx_set_cat = saved_cat;
            s_ctx_set_col = saved_col;
            ui_shell_open_settings();
        }
        return;
    }

    if (target == G3K_APP_ELF_APPS && s_cur_app == G3K_APP_MARKDOWN && app_markdown_busy()) {
        ui_shell_toast("Close document first");
        return;
    }

    /* Never destroy a running ELF synchronously inside LVGL's lock: its own teardown
     * needs bsp_display_lock() for ui_deinit()/lvgl_leave(). Signal stop and defer switch. */
    if (s_cur_app == G3K_APP_ELF_APPS && app_elf_has_live_task()) {
        s_elf_defer_pending = true;
        s_elf_defer_app     = target;
        s_elf_defer_has_md  = has_md;
        if (has_md) snprintf(s_elf_defer_path, sizeof(s_elf_defer_path), "%s", md_copy);
        else        s_elf_defer_path[0] = '\0';
        app_elf_request_stop();
        return;
    }

    open_app_now(target, has_md ? md_copy : NULL);
}

static void elf_exited_async_cb(void *arg)
{
    bool normal_exit = false;
    if (!app_elf_consume_exit((uint32_t)(uintptr_t)arg, &normal_exit)) return;
    if (s_elf_defer_pending) {
        s_elf_defer_pending = false;
        g3k_app_id_t target = s_elf_defer_app;
        bool has_md         = s_elf_defer_has_md;
        char path_copy[sizeof(s_elf_defer_path)] = {0};
        if (has_md) snprintf(path_copy, sizeof(path_copy), "%s", s_elf_defer_path);
        s_elf_defer_has_md  = false;
        s_elf_defer_path[0] = '\0';
        open_app_now(target, has_md ? path_copy : NULL);
    } else if (normal_exit && s_cur_app == G3K_APP_ELF_APPS) {
        open_app_now(G3K_APP_LAUNCHER, NULL);
    }
}

void ui_shell_on_elf_exited(uint32_t id)
{
    /* Called with the display locked. Completion survives an allocation failure. */
    if (lv_async_call(elf_exited_async_cb, (void *)(uintptr_t)id) != LV_RESULT_OK) {
        ESP_LOGW(TAG, "ELF exit will be consumed by status timer");
    }
}

void ui_shell_open_app(g3k_app_id_t app_id)
{
    if (!s_shell_ready) {
        open_app_now(app_id, NULL);
        return;
    }
    s_pending_app = app_id;
    s_pending_has_md = false;
    s_pending_refresh_fonts = false;
    s_pending_refresh_theme = false;
    if (!s_nav_pending) {
        s_nav_pending = true;
        lv_async_call(nav_async_cb, NULL);
    }
}

void ui_shell_open_markdown_file(const char *filepath)
{
    bool has_path = (filepath && filepath[0]);
    if (has_path && strlen(filepath) >= sizeof(s_pending_md_path)) {
        ui_shell_toast("Path too long");
        return;
    }
    s_pending_app = G3K_APP_MARKDOWN;
    s_pending_has_md = has_path;
    if (has_path) {
        memcpy(s_pending_md_path, filepath, strlen(filepath) + 1);
    } else {
        s_pending_md_path[0] = '\0';
    }
    s_pending_refresh_fonts = false;
    s_pending_refresh_theme = false;
    if (!s_nav_pending) {
        s_nav_pending = true;
        lv_async_call(nav_async_cb, NULL);
    }
}

bool ui_shell_open_elf_app(const char *elf_path)
{
    if (s_cur_app == G3K_APP_MARKDOWN && app_markdown_busy()) return false;
    bool has_path = (elf_path && elf_path[0]);
    if (has_path && strlen(elf_path) >= sizeof(s_pending_md_path)) {
        ui_shell_toast("Path too long");
        return false;
    }
    s_pending_app = G3K_APP_ELF_APPS;
    s_pending_has_md = has_path;
    if (has_path) {
        memcpy(s_pending_md_path, elf_path, strlen(elf_path) + 1);
    } else {
        s_pending_md_path[0] = '\0';
    }
    s_pending_refresh_fonts = false;
    s_pending_refresh_theme = false;
    if (!s_nav_pending) {
        s_nav_pending = true;
        if (lv_async_call(nav_async_cb, NULL) != LV_RESULT_OK) {
            s_nav_pending = false;
            return false;
        }
    }
    return true;
}

bool ui_shell_is_refreshing(void)
{
    return s_is_refreshing;
}

g3k_app_id_t ui_shell_current_app(void)
{
    return s_cur_app;
}

static void apply_shell_styles(void)
{
    const g3k_fonts_t *f = g3k_fonts_get();
    if (s_root) {
        lv_obj_set_style_bg_color(s_root, G3K_COL_BG, 0);
    }
    if (s_bar) {
        lv_obj_set_style_bg_color(s_bar, G3K_COL_BAR, 0);
        lv_obj_set_style_border_color(s_bar, G3K_COL_BORDER, 0);
    }
    if (s_lbl_brand) {
        lv_obj_set_style_text_font(s_lbl_brand, f->ui_bold_sm, 0);
        lv_obj_set_style_text_color(s_lbl_brand, G3K_COL_BAR_MUTED, 0);
    }
    if (s_lbl_sep) {
        lv_obj_set_style_text_font(s_lbl_sep, f->mono_sm, 0);
        lv_obj_set_style_text_color(s_lbl_sep, G3K_COL_BAR_MUTED, 0);
    }
    if (s_lbl_app) {
        lv_obj_set_style_text_font(s_lbl_app, f->ui_sm, 0);
        lv_obj_set_style_text_color(s_lbl_app, G3K_COL_BAR_MUTED, 0);
    }
    if (s_lbl_clock) {
        lv_obj_set_style_text_font(s_lbl_clock, f->ui_bold_md, 0);
        lv_obj_set_style_text_color(s_lbl_clock, G3K_COL_BAR_MUTED, 0);
    }
    if (s_lbl_bar_msg) {
        lv_obj_set_style_text_font(s_lbl_bar_msg, f->ui_bold_sm, 0);
        lv_obj_set_style_text_color(s_lbl_bar_msg, G3K_COL_BAR_TEXT, 0);
    }
    if (s_lbl_tmr) {
        lv_obj_set_style_text_font(s_lbl_tmr, f->mono_sm, 0);
    }
    if (s_lbl_alm) {
        lv_obj_set_style_text_font(s_lbl_alm, f->mono_sm, 0);
    }
    if (s_lbl_periph_plus) {
        lv_obj_set_style_text_font(s_lbl_periph_plus, f->mono_sm, 0);
        lv_obj_set_style_text_color(s_lbl_periph_plus, G3K_COL_BAR_MUTED, 0);
    }
    if (s_img_periph) lv_obj_set_style_image_recolor(s_img_periph, G3K_COL_BAR_MUTED, 0);
    if (s_lbl_bat)    lv_obj_set_style_text_font(s_lbl_bat, f->mono_md, 0);
    if (s_content)    lv_obj_set_style_bg_color(s_content, G3K_COL_BG, 0);
    if (s_sd_missing_pane) lv_obj_set_style_bg_color(s_sd_missing_pane, G3K_COL_BG, 0);
    if (s_sd_missing_img)  lv_obj_set_style_image_recolor(s_sd_missing_img, G3K_COL_TEXT_MUTED, 0);
    if (s_keybar) {
        lv_obj_set_style_bg_color(s_keybar, G3K_COL_PANEL, 0);
        lv_obj_set_style_border_color(s_keybar, G3K_COL_BORDER, 0);
    }
    if (s_key_right) {
        lv_obj_set_style_text_font(s_key_right, f->mono_sm, 0);
        lv_obj_set_style_text_color(s_key_right, G3K_COL_TEXT_MUTED, 0);
    }
    ui_shell_refresh_ime_ui();
}

void ui_shell_refresh_fonts(void)
{
    s_pending_refresh_fonts = true;
    if (!s_nav_pending) {
        s_nav_pending = true;
        lv_async_call(nav_async_cb, NULL);
    }
}

void ui_shell_refresh_theme(void)
{
    s_pending_refresh_theme = true;
    if (!s_nav_pending) {
        s_nav_pending = true;
        lv_async_call(nav_async_cb, NULL);
    }
}

void ui_shell_invalidate_display(void)
{
    s_last_ui_scale5 = hal_power_get_contrast_scale5();
    if (s_root) lv_obj_invalidate(s_root);
    lv_obj_invalidate(lv_layer_top());
}

static void nc_spin_timer_cb(lv_timer_t *t)
{
    (void)t;
    if (s_elf_exclusive || s_cur_app == G3K_APP_ELF_APPS) return;
    if (!s_img_nc) return;
    s_nc_spin_frame = (uint8_t)((s_nc_spin_frame + 1) % G3K_IOS_SPIN_FRAMES);
    lv_image_set_src(s_img_nc, &g3k_st_icon_ios_spin[s_nc_spin_frame]);
}

static void nc_spin_set_active(bool active)
{
    if (active) {
        if (!s_nc_spin_tmr) {
            s_nc_spin_tmr = lv_timer_create(nc_spin_timer_cb, 85, NULL);
        }
    } else if (s_nc_spin_tmr) {
        lv_timer_delete(s_nc_spin_tmr);
        s_nc_spin_tmr = NULL;
    }
}

/* Zero-branch RGB565 channel multiply (scale5 in 1..31 -> scale5 / 32).
 * Packing R/G/B into 0x07E0F81F leaves >= 5 zero bits above each channel, so
 * a single 32-bit multiply scales all three channels in parallel with no overflow. */
static inline uint16_t scale_rgb565_px(uint16_t p, uint32_t scale5)
{
    uint32_t c = ((uint32_t)p | ((uint32_t)p << 16)) & 0x07E0F81FU;
    c = ((c * scale5) >> 5) & 0x07E0F81FU;
    return (uint16_t)(c | (c >> 16));
}

static inline uint32_t scale_rgb565_pair(uint32_t pair, uint32_t scale5)
{
    uint32_t lo = pair & 0xFFFFU;
    uint32_t hi = pair >> 16;
    uint32_t c0 = (lo | (lo << 16)) & 0x07E0F81FU;
    uint32_t c1 = (hi | (hi << 16)) & 0x07E0F81FU;
    c0 = ((c0 * scale5) >> 5) & 0x07E0F81FU;
    c1 = ((c1 * scale5) >> 5) & 0x07E0F81FU;
    uint32_t r0 = (c0 | (c0 >> 16)) & 0xFFFFU;
    uint32_t r1 = (c1 | (c1 >> 16)) & 0xFFFFU;
    return r0 | (r1 << 16);
}

static inline uint16_t rgb565_to_dim_mono(uint16_t p, uint32_t dim_mul5)
{
    uint32_t r  = (p >> 11) & 0x1FU;
    uint32_t g  = (p >> 5)  & 0x3FU;
    uint32_t b  =  p        & 0x1FU;
    /* Rec.601 luma (0..63), then scaled by dim_mul5 / 32 for flicker-free 50% PWM dim */
    uint32_t y6 = ((r * 38U + g * 38U + b * 15U) >> 6);
    y6 = (y6 * dim_mul5) >> 5;
    uint32_t y5 = y6 >> 1;
    return (uint16_t)((y5 << 11) | (y6 << 5) | y5);
}

static inline uint32_t dim_mono_pair(uint32_t pair, uint32_t dim_mul5)
{
    uint32_t r0 = rgb565_to_dim_mono((uint16_t)(pair & 0xFFFFU), dim_mul5);
    uint32_t r1 = rgb565_to_dim_mono((uint16_t)(pair >> 16),     dim_mul5);
    return r0 | (r1 << 16);
}

static void scale_rgb565_span(uint16_t *px, size_t n, uint32_t scale5)
{
    size_t i = 0;
    if ((((uintptr_t)px) & 3U) == 0 && n >= 2) {
        uint32_t *p32     = (uint32_t *)px;
        size_t    n32     = n >> 1;
        uint32_t  last_in = 0;
        uint32_t  last_out = 0;
        for (size_t j = 0; j < n32; j++) {
            uint32_t v = p32[j];
            if (v == last_in) {
                if (last_out != v) p32[j] = last_out;
                continue;
            }
            last_in  = v;
            last_out = scale_rgb565_pair(v, scale5);
            p32[j]   = last_out;
        }
        i = n32 << 1;
    }
    for (; i < n; i++) {
        uint16_t v = px[i];
        if (v != 0) px[i] = scale_rgb565_px(v, scale5);
    }
}

static void dim_mono_span(uint16_t *px, size_t n, uint32_t dim_mul5)
{
    size_t i = 0;
    if ((((uintptr_t)px) & 3U) == 0 && n >= 2) {
        uint32_t *p32      = (uint32_t *)px;
        size_t    n32      = n >> 1;
        uint32_t  last_in  = 0;
        uint32_t  last_out = 0;
        for (size_t j = 0; j < n32; j++) {
            uint32_t v = p32[j];
            if (v == last_in) {
                if (last_out != v) p32[j] = last_out;
                continue;
            }
            last_in  = v;
            last_out = dim_mono_pair(v, dim_mul5);
            p32[j]   = last_out;
        }
        i = n32 << 1;
    }
    for (; i < n; i++) {
        uint16_t v = px[i];
        if (v != 0) px[i] = rgb565_to_dim_mono(v, dim_mul5);
    }
}

static void dim_mono_flush_cb(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map)
{
    /* Hard gate: while an ELF app owns the DPI framebuffer, LVGL must NEVER flush
     * status bar, toasts, overlays, or any other pixels into the DPI buffer. */
    if (s_elf_exclusive) {
        lv_display_flush_ready(disp);
        return;
    }

    bool     is_dim = (hal_power_get_state() == HAL_PWR_DIMMED);
    uint32_t scale5 = hal_power_get_contrast_scale5();

    /* Fast path: when awake and brightness >= 50% (scale5 == 32), literally zero pixel work */
    if ((is_dim || scale5 < 32U) && area && px_map) {
        lv_display_render_mode_t mode = lv_display_get_render_mode(disp);
        uint16_t *px = (uint16_t *)px_map;
        uint32_t dim_mul5 = (scale5 < 16U) ? 6U : 8U;

        if (mode == LV_DISPLAY_RENDER_MODE_DIRECT) {
            int32_t stride = lv_display_get_horizontal_resolution(disp);
            size_t  w      = (size_t)(area->x2 - area->x1 + 1);
            for (int32_t y = area->y1; y <= area->y2; y++) {
                uint16_t *row = px + (size_t)y * (size_t)stride + (size_t)area->x1;
                if (is_dim) dim_mono_span(row, w, dim_mul5);
                else        scale_rgb565_span(row, w, scale5);
            }
        } else {
            size_t w = (size_t)(area->x2 - area->x1 + 1);
            size_t h = (size_t)(area->y2 - area->y1 + 1);
            size_t n = (mode == LV_DISPLAY_RENDER_MODE_FULL)
                       ? (size_t)lv_display_get_horizontal_resolution(disp) *
                         (size_t)lv_display_get_vertical_resolution(disp)
                       : (w * h);
            if (is_dim) dim_mono_span(px, n, dim_mul5);
            else        scale_rgb565_span(px, n, scale5);
        }
    }
    if (s_orig_flush_cb) {
        s_orig_flush_cb(disp, area, px_map);
    }
}

static void sync_sleep_overlay(hal_pwr_state_t st)
{
    if (s_sleep_overlay) {
        if (st == HAL_PWR_SLEEP) lv_obj_remove_flag(s_sleep_overlay, LV_OBJ_FLAG_HIDDEN);
        else                     lv_obj_add_flag(s_sleep_overlay, LV_OBJ_FLAG_HIDDEN);
    }
    uint32_t cur_scale5 = hal_power_get_contrast_scale5();
    bool state_changed = (st != s_last_ui_pwr_state);
    bool scale_changed = (cur_scale5 != s_last_ui_scale5);
    if (state_changed || scale_changed) {
        bool need_redraw = scale_changed ||
                           (st == HAL_PWR_DIMMED) || (s_last_ui_pwr_state == HAL_PWR_DIMMED);
        s_last_ui_pwr_state = st;
        s_last_ui_scale5    = cur_scale5;
        if (need_redraw) {
            if (s_root) lv_obj_invalidate(s_root);
            lv_obj_invalidate(lv_layer_top());
        }
    }
}

static void on_pwr_state_changed(hal_pwr_state_t st)
{
    if (!s_sleep_overlay || s_elf_exclusive) return;
    if (bsp_display_lock(80)) {
        sync_sleep_overlay(st);
        bsp_display_unlock();
    }
}

static void on_sleep_overlay_press(lv_event_t *e)
{
    (void)e;
    hal_power_wake_if_asleep();
    sync_sleep_overlay(HAL_PWR_AWAKE);
}

static void on_pointer_activity(lv_event_t *e)
{
    (void)e;
    if (hal_power_get_state() != HAL_PWR_SLEEP) {
        hal_power_note_activity();
    }
}

static void sync_sd_missing_state(bool sd_ok, bool force)
{
    bool want_missing = !sd_ok;
    if (!force && s_sd_state_inited && want_missing == s_sd_missing_active) {
        return;
    }
    s_sd_state_inited   = true;
    s_sd_missing_active = want_missing;

    if (!s_sd_missing_pane || !s_content || !s_keybar || !s_bar) return;

    if (want_missing) {
        ui_shell_blur_input();
        lv_obj_remove_flag(s_bar, LV_OBJ_FLAG_HIDDEN);
        if (s_lbl_sep) lv_obj_add_flag(s_lbl_sep, LV_OBJ_FLAG_HIDDEN);
        if (s_lbl_app) lv_obj_add_flag(s_lbl_app, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_content, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_keybar, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s_sd_missing_pane, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(s_sd_missing_pane);
    } else {
        lv_obj_add_flag(s_sd_missing_pane, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s_content, LV_OBJ_FLAG_HIDDEN);
        ui_shell_set_fullscreen(s_fullscreen);
        update_breadcrumb(s_cur_app);
    }
}

/* ==================== STATUS BAR LIVE UPDATE ==================== */
static void status_icon(lv_obj_t *obj, const lv_image_dsc_t *src, lv_color_t color, lv_opa_t opa)
{
    if (lv_image_get_src(obj) != src) lv_image_set_src(obj, src);
    if (!lv_color_eq(lv_obj_get_style_image_recolor(obj, 0), color))
        lv_obj_set_style_image_recolor(obj, color, 0);
    if (lv_obj_get_style_image_opa(obj, 0) != opa) lv_obj_set_style_image_opa(obj, opa, 0);
}

static void on_status_tmr_click(lv_event_t *e)
{
    (void)e;
    if (s_sd_missing_active) return;
    hal_audio_play(HAL_SFX_NAV);
    g3k_timer_snap_t sn;
    g3k_timer_svc_get_snap(&sn);
    app_timer_set_next_tab((app_timer_tab_t)sn.mode);
    ui_shell_open_app(G3K_APP_TIMER);
}

static void on_status_alm_click(lv_event_t *e)
{
    (void)e;
    if (s_sd_missing_active) return;
    hal_audio_play(HAL_SFX_NAV);
    ui_shell_open_app(G3K_APP_ALARM);
}

static void close_tmr_alert_overlay(void)
{
    if (s_tmr_alert_scrim) {
        lv_obj_delete(s_tmr_alert_scrim);
        s_tmr_alert_scrim = NULL;
    }
    s_tmr_alert_card = s_tmr_alert_hdr = s_tmr_alert_title = s_tmr_alert_sub = s_tmr_alert_snz = NULL;
}

static void on_tmr_alert_dismiss_click(lv_event_t *e)
{
    (void)e;
    g3k_timer_svc_dismiss();
    close_tmr_alert_overlay();
}

static void on_tmr_alert_snooze_click(lv_event_t *e)
{
    (void)e;
    g3k_timer_svc_snooze(5);
    close_tmr_alert_overlay();
}

static void sync_timer_alert_overlay(void)
{
    g3k_timer_alert_t al;
    bool active = g3k_timer_svc_get_alert(&al);
    if (!active) {
        close_tmr_alert_overlay();
        return;
    }

    if (!s_tmr_alert_scrim || s_tmr_alert_seq != al.seq) {
        close_tmr_alert_overlay();
        s_tmr_alert_seq = al.seq;
        const g3k_fonts_t *f = g3k_fonts_get();
        lv_group_t *grp = hal_input_get_group();

        s_tmr_alert_scrim = lv_obj_create(lv_layer_top());
        lv_obj_set_size(s_tmr_alert_scrim, G3K_SCREEN_W, G3K_SCREEN_H);
        lv_obj_align(s_tmr_alert_scrim, LV_ALIGN_TOP_LEFT, 0, 0);
        lv_obj_remove_flag(s_tmr_alert_scrim, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_style_bg_color(s_tmr_alert_scrim, lv_color_black(), 0);
        lv_obj_set_style_bg_opa(s_tmr_alert_scrim, LV_OPA_60, 0);
        lv_obj_set_style_border_width(s_tmr_alert_scrim, 0, 0);
        lv_obj_set_style_radius(s_tmr_alert_scrim, 0, 0);

        s_tmr_alert_card = lv_obj_create(s_tmr_alert_scrim);
        lv_obj_set_size(s_tmr_alert_card, 560, 260);
        lv_obj_center(s_tmr_alert_card);
        lv_obj_remove_flag(s_tmr_alert_card, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_style_bg_color(s_tmr_alert_card, G3K_COL_CTX_BG, 0);
        lv_obj_set_style_bg_opa(s_tmr_alert_card, LV_OPA_COVER, 0);
        lv_obj_set_style_border_color(s_tmr_alert_card, G3K_COL_DANGER, 0);
        lv_obj_set_style_border_width(s_tmr_alert_card, 3, 0);
        lv_obj_set_style_radius(s_tmr_alert_card, 0, 0);
        lv_obj_set_style_pad_all(s_tmr_alert_card, 0, 0);
        lv_obj_set_flex_flow(s_tmr_alert_card, LV_FLEX_FLOW_COLUMN);

        s_tmr_alert_hdr = lv_obj_create(s_tmr_alert_card);
        lv_obj_set_size(s_tmr_alert_hdr, LV_PCT(100), 44);
        lv_obj_remove_flag(s_tmr_alert_hdr, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_style_bg_color(s_tmr_alert_hdr, G3K_COL_DANGER, 0);
        lv_obj_set_style_bg_opa(s_tmr_alert_hdr, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(s_tmr_alert_hdr, 0, 0);
        lv_obj_set_style_radius(s_tmr_alert_hdr, 0, 0);
        lv_obj_set_style_pad_hor(s_tmr_alert_hdr, 18, 0);
        lv_obj_set_flex_flow(s_tmr_alert_hdr, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(s_tmr_alert_hdr, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

        lv_obj_t *hl = lv_label_create(s_tmr_alert_hdr);
        lv_label_set_text(hl, al.is_alarm ? "ALARM" : "TIMER");
        lv_obj_set_style_text_font(hl, f->mono_md, 0);
        lv_obj_set_style_text_color(hl, lv_color_white(), 0);

        lv_obj_t *body = lv_obj_create(s_tmr_alert_card);
        lv_obj_set_size(body, LV_PCT(100), LV_SIZE_CONTENT);
        lv_obj_set_flex_grow(body, 1);
        lv_obj_remove_flag(body, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_style_bg_opa(body, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(body, 0, 0);
        lv_obj_set_style_pad_all(body, 22, 0);
        lv_obj_set_flex_flow(body, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_flex_align(body, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

        s_tmr_alert_title = lv_label_create(body);
        lv_label_set_text(s_tmr_alert_title, al.title);
        lv_obj_set_width(s_tmr_alert_title, LV_PCT(100));
        lv_label_set_long_mode(s_tmr_alert_title, LV_LABEL_LONG_DOT);
        lv_obj_set_style_text_align(s_tmr_alert_title, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_font(s_tmr_alert_title, f->ui_xl, 0);
        lv_obj_set_style_text_color(s_tmr_alert_title, G3K_COL_TEXT, 0);

        s_tmr_alert_sub = lv_label_create(body);
        lv_label_set_text(s_tmr_alert_sub, al.subtitle);
        lv_obj_set_width(s_tmr_alert_sub, LV_PCT(100));
        lv_label_set_long_mode(s_tmr_alert_sub, LV_LABEL_LONG_DOT);
        lv_obj_set_style_text_align(s_tmr_alert_sub, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_font(s_tmr_alert_sub, f->ui_md, 0);
        lv_obj_set_style_text_color(s_tmr_alert_sub, G3K_COL_TEXT_MUTED, 0);
        if (!al.subtitle[0]) lv_obj_add_flag(s_tmr_alert_sub, LV_OBJ_FLAG_HIDDEN);

        lv_obj_t *btns = lv_obj_create(body);
        lv_obj_set_size(btns, LV_PCT(100), 46);
        lv_obj_remove_flag(btns, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_style_bg_opa(btns, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(btns, 0, 0);
        lv_obj_set_style_pad_all(btns, 0, 0);
        lv_obj_set_flex_flow(btns, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(btns, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(btns, 16, 0);

        lv_obj_t *bdis = g3k_ui_btn(btns, "Dismiss", G3K_COL_DANGER, on_tmr_alert_dismiss_click, NULL);
        lv_obj_set_height(bdis, 42);
        if (grp) lv_group_remove_obj(bdis);

        s_tmr_alert_snz = NULL;
        if (al.is_alarm) {
            s_tmr_alert_snz = g3k_ui_btn_outline(btns, "Snooze 5m", on_tmr_alert_snooze_click, NULL);
            lv_obj_set_height(s_tmr_alert_snz, 42);
            if (grp) lv_group_remove_obj(s_tmr_alert_snz);
        }
    }

    s_tmr_alert_flash = !s_tmr_alert_flash;
    lv_color_t hc = s_tmr_alert_flash ? G3K_COL_DANGER : G3K_COL_WARN;
    if (s_tmr_alert_card) lv_obj_set_style_border_color(s_tmr_alert_card, hc, 0);
    if (s_tmr_alert_hdr)  lv_obj_set_style_bg_color(s_tmr_alert_hdr, hc, 0);
}

static void status_timer_cb(lv_timer_t *t)
{
    if (t && s_cur_app == G3K_APP_ELF_APPS) elf_exited_async_cb(NULL);

    /* Never refresh status bar or touch LVGL while an ELF app owns the display */
    if (s_elf_exclusive || s_cur_app == G3K_APP_ELF_APPS) {
        nc_spin_set_active(false);
        return;
    }

    /* Status bar live update */
    hal_pwr_state_t pwr_st = hal_power_get_state();
    sync_sleep_overlay(pwr_st);
    if (pwr_st == HAL_PWR_SLEEP) {
        nc_spin_set_active(false);
        return;
    }
    sync_sd_missing_state(hal_sdcard_is_mounted(), false);

    time_t now = 0;
    struct tm tm_now = {0};
    time(&now);
    localtime_r(&now, &tm_now);

    g3k_state_lock();
    const g3k_state_t *st = g3k_state_get();
    bool use_24h             = st->settings.use_24h;
    g3k_nc_status_t nc_stat  = st->nextcloud.status;
    bool nc_auto             = st->nextcloud.auto_sync;
    g3k_peripherals_t periph = st->periph;
    bool bt_connected        = st->bt.connected;
    bool wifi_connected      = st->wifi.connected;
    bool usb_net_attached    = st->usb_net.attached;
    bool usb_net_connected   = st->usb_net.connected;
    g3k_battery_state_t bat  = st->battery;
    g3k_state_unlock();

    char clk[16];
    if (use_24h) {
        snprintf(clk, sizeof(clk), "%02d:%02d", tm_now.tm_hour, tm_now.tm_min);
    } else {
        int h = tm_now.tm_hour % 12;
        if (h == 0) h = 12;
        snprintf(clk, sizeof(clk), "%d:%02d %s", h, tm_now.tm_min, tm_now.tm_hour >= 12 ? "PM" : "AM");
    }
    if (strcmp(lv_label_get_text(s_lbl_clock), clk)) lv_label_set_text(s_lbl_clock, clk);

    /* Global Timer & RTC Alarm status bar indicators + ringing overlay */
    sync_timer_alert_overlay();

    if (s_btn_tmr && s_lbl_tmr) {
        char tbadge[28];
        g3k_timer_state_t tstate = G3K_TMR_READY;
        g3k_timer_svc_format_badge(tbadge, sizeof(tbadge), &tstate);
        bool show_tmr = (tstate != G3K_TMR_READY && tbadge[0] != '\0');
        lv_obj_set_hidden(s_btn_tmr, !show_tmr);
        if (show_tmr) {
            if (strcmp(lv_label_get_text(s_lbl_tmr), tbadge)) lv_label_set_text(s_lbl_tmr, tbadge);
            lv_color_t tc = G3K_COL_ACCENT;
            if (tstate == G3K_TMR_PAUSED)       tc = G3K_COL_WARN;
            else if (tstate == G3K_TMR_RINGING) tc = s_tmr_alert_flash ? G3K_COL_DANGER : G3K_COL_WARN;
            lv_obj_set_style_border_color(s_btn_tmr, tc, 0);
            lv_obj_set_style_text_color(s_lbl_tmr, tc, 0);
        }
    }

    if (s_btn_alm && s_lbl_alm) {
        g3k_next_alarm_t na;
        bool has_alm = g3k_timer_svc_get_next_alarm(&na);
        lv_obj_set_hidden(s_btn_alm, !has_alm);
        if (has_alm) {
            char ab[20];
            snprintf(ab, sizeof(ab), "%s %02u:%02u", na.is_snooze ? "SNZ" : "ALM",
                     (unsigned)na.hour, (unsigned)na.minute);
            if (strcmp(lv_label_get_text(s_lbl_alm), ab)) lv_label_set_text(s_lbl_alm, ab);
            lv_color_t ac = na.is_snooze ? G3K_COL_WARN : G3K_COL_BAR_MUTED;
            lv_obj_set_style_border_color(s_btn_alm, na.is_snooze ? G3K_COL_WARN : G3K_COL_BORDER_STRONG, 0);
            lv_obj_set_style_text_color(s_lbl_alm, ac, 0);
        }
    }

    nc_spin_set_active(nc_stat == G3K_NC_SYNCING);
    bool show_nc = true;
    switch (nc_stat) {
    case G3K_NC_SYNCING:
        status_icon(s_img_nc, &g3k_st_icon_ios_spin[s_nc_spin_frame], G3K_COL_BAR_MUTED, LV_OPA_COVER);
        break;
    case G3K_NC_SYNCED:
    case G3K_NC_IDLE:
        status_icon(s_img_nc, &g3k_st_icon_cloud, G3K_COL_BAR_MUTED, nc_auto ? LV_OPA_COVER : LV_OPA_40);
        break;
    case G3K_NC_ERROR:
        status_icon(s_img_nc, &g3k_st_icon_cloud_x, G3K_COL_DANGER, LV_OPA_COVER);
        break;
    default:
        show_nc = false;
        break;
    }
    lv_obj_set_hidden(s_img_nc, !show_nc);

    int pcount = g3k_state_periph_total_count(&periph);
    lv_obj_set_hidden(s_periph_box, pcount <= 0);
    if (pcount > 0) {
        const lv_image_dsc_t *picon = &g3k_st_icon_usb_plug;
        if (periph.periph_mask & G3K_PERIPH_KEYBOARD)        picon = &g3k_st_icon_keyboard;
        else if (periph.periph_mask & G3K_PERIPH_SCANNER)    picon = &g3k_st_icon_scanner;
        else if (periph.periph_mask & G3K_PERIPH_MOUSE)      picon = &g3k_st_icon_mouse;
        else if (periph.periph_mask & G3K_PERIPH_GAMEPAD)    picon = &g3k_st_icon_gamepad;
        else if (periph.periph_mask & G3K_PERIPH_USB_SERIAL) picon = &g3k_st_icon_usb_plug;

        status_icon(s_img_periph, picon, G3K_COL_BAR_MUTED, LV_OPA_COVER);
        lv_obj_set_hidden(s_lbl_periph_plus, pcount <= 1);
    }

    status_icon(s_img_bt, &g3k_st_icon_bluetooth, G3K_COL_BAR_MUTED, bt_connected ? LV_OPA_COVER : LV_OPA_40);
    if (usb_net_connected) {
        status_icon(s_img_wifi, &g3k_st_icon_usb_net, G3K_COL_BAR_MUTED, LV_OPA_COVER);
    } else if (usb_net_attached && !wifi_connected) {
        status_icon(s_img_wifi, &g3k_st_icon_usb_net, G3K_COL_BAR_MUTED, LV_OPA_40);
    } else {
        status_icon(s_img_wifi, wifi_connected ? &g3k_st_icon_wifi : &g3k_st_icon_wifi_off,
                    G3K_COL_BAR_MUTED, wifi_connected ? LV_OPA_COVER : LV_OPA_40);
    }

    /* Battery / USB Power (36x20 V2 iOS proportional icon + percentage; red only on low battery) */
    char btxt[16];
    lv_color_t bcol = G3K_COL_BAR_MUTED;
    const lv_image_dsc_t *bicon = &g3k_st_icon_bat_100;
    if (!bat.present) {
        bicon = &g3k_st_icon_plug;
        snprintf(btxt, sizeof(btxt), "USB");
        bcol = G3K_COL_BAR_MUTED;
    } else {
        int pct = bat.percent;
        if (bat.charging) {
            if (pct <= 40)      bicon = &g3k_st_icon_bat_chg_low;
            else if (pct <= 80) bicon = &g3k_st_icon_bat_chg_mid;
            else                bicon = &g3k_st_icon_bat_chg_full;
        } else if (pct <= 20) {
            bicon = &g3k_st_icon_bat_low;
            bcol = G3K_COL_DANGER;
        } else if (pct <= 40) {
            bicon = &g3k_st_icon_bat_25;
        } else if (pct <= 65) {
            bicon = &g3k_st_icon_bat_50;
        } else if (pct <= 88) {
            bicon = &g3k_st_icon_bat_75;
        } else {
            bicon = &g3k_st_icon_bat_100;
        }
        snprintf(btxt, sizeof(btxt), "%d%%", pct);
    }
    status_icon(s_img_bat, bicon, bcol, LV_OPA_COVER);
    if (strcmp(lv_label_get_text(s_lbl_bat), btxt)) lv_label_set_text(s_lbl_bat, btxt);
    if (!lv_color_eq(lv_obj_get_style_text_color(s_lbl_bat, 0), bcol))
        lv_obj_set_style_text_color(s_lbl_bat, bcol, 0);
}

void ui_shell_apply_touch_enabled(bool enabled)
{
    lv_indev_t *tp = bsp_display_get_input_dev();
    if (tp) {
        lv_indev_enable(tp, enabled);
    }
}

void ui_shell_set_elf_exclusive(bool active)
{
    s_elf_exclusive = active;
    lv_display_t *disp = lv_display_get_default();
    lv_timer_t *rt = disp ? lv_display_get_refr_timer(disp) : NULL;
    if (active) {
        nc_spin_set_active(false);
        if (rt) lv_timer_pause(rt);
    } else {
        if (rt) lv_timer_resume(rt);
        status_timer_cb(NULL);
        ui_shell_invalidate_display();
    }
}

/* ==================== TITLE-BAR NOTICE & EDGE FLASH ==================== */
static void bar_msg_hide_cb(lv_timer_t *t)
{
    (void)t;
    s_bar_msg_tmr = NULL;
    if (s_lbl_bar_msg) lv_obj_add_flag(s_lbl_bar_msg, LV_OBJ_FLAG_HIDDEN);
    if (s_lbl_clock)   lv_obj_remove_flag(s_lbl_clock, LV_OBJ_FLAG_HIDDEN);
}

void ui_shell_toast(const char *text)
{
    if (!s_root || !s_lbl_bar_msg || !text || !text[0] ||
        s_elf_exclusive || s_cur_app == G3K_APP_ELF_APPS) return;

    lv_label_set_text(s_lbl_bar_msg, text);
    if (s_lbl_clock) lv_obj_add_flag(s_lbl_clock, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(s_lbl_bar_msg, LV_OBJ_FLAG_HIDDEN);

    if (s_bar_msg_tmr) {
        lv_timer_reset(s_bar_msg_tmr);
    } else {
        s_bar_msg_tmr = lv_timer_create(bar_msg_hide_cb, 2000, NULL);
        if (s_bar_msg_tmr) lv_timer_set_repeat_count(s_bar_msg_tmr, 1);
    }
}

static void flash_edge_hide_cb(lv_timer_t *t)
{
    (void)t;
    s_flash_tmr = NULL;
    if (s_flash_obj && lv_obj_is_valid(s_flash_obj)) {
        lv_obj_delete(s_flash_obj);
    }
    s_flash_obj = NULL;
}

void ui_shell_flash_edge(void)
{
    if (!s_root || s_elf_exclusive || s_cur_app == G3K_APP_ELF_APPS) return;
    if (!s_flash_obj || !lv_obj_is_valid(s_flash_obj)) {
        s_flash_obj = lv_obj_create(lv_layer_top());
        lv_obj_set_size(s_flash_obj, G3K_SCREEN_W, G3K_SCREEN_H);
        lv_obj_align(s_flash_obj, LV_ALIGN_TOP_LEFT, 0, 0);
        lv_obj_remove_flag(s_flash_obj, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_bg_opa(s_flash_obj, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_color(s_flash_obj, G3K_COL_TEXT, 0);
        lv_obj_set_style_border_opa(s_flash_obj, LV_OPA_80, 0);
        lv_obj_set_style_border_width(s_flash_obj, 3, 0);
        lv_obj_set_style_radius(s_flash_obj, 0, 0);
        lv_obj_set_style_pad_all(s_flash_obj, 0, 0);
    }
    if (s_flash_tmr) {
        lv_timer_reset(s_flash_tmr);
    } else {
        s_flash_tmr = lv_timer_create(flash_edge_hide_cb, 90, NULL);
        if (s_flash_tmr) lv_timer_set_repeat_count(s_flash_tmr, 1);
    }
}

/* ==================== INIT ==================== */
void ui_shell_init(void)
{
    const g3k_fonts_t *f = g3k_fonts_get();

    s_root = lv_screen_active();
    lv_obj_set_style_bg_color(s_root, G3K_COL_BG, 0);
    lv_obj_set_style_bg_opa(s_root, LV_OPA_COVER, 0);
    lv_obj_remove_flag(s_root, LV_OBJ_FLAG_SCROLLABLE);

    /* Invisible neutral focus sink so textareas never steal menu navigation */
    s_focus_sink = lv_obj_create(s_root);
    lv_obj_set_size(s_focus_sink, 1, 1);
    lv_obj_set_pos(s_focus_sink, -10, -10);
    lv_obj_set_style_bg_opa(s_focus_sink, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_focus_sink, 0, 0);
    lv_group_t *grp = hal_input_get_group();
    if (grp) {
        lv_group_add_obj(grp, s_focus_sink);
        lv_group_focus_obj(s_focus_sink);
    }

    /* ---------- Top Status Bar (44px) ---------- */
    s_bar = lv_obj_create(s_root);
    lv_obj_set_size(s_bar, G3K_SCREEN_W, G3K_STATUS_BAR_H);
    lv_obj_align(s_bar, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_remove_flag(s_bar, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(s_bar, G3K_COL_BAR, 0);
    lv_obj_set_style_bg_opa(s_bar, LV_OPA_COVER, 0);
    lv_obj_set_style_border_side(s_bar, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_color(s_bar, G3K_COL_BORDER, 0);
    lv_obj_set_style_border_width(s_bar, 1, 0);
    lv_obj_set_style_radius(s_bar, 0, 0);
    lv_obj_set_style_pad_hor(s_bar, 16, 0);
    lv_obj_set_style_pad_ver(s_bar, 0, 0);

    /* Left: Breadcrumb (GADGET3000 / App) */
    s_btn_back = lv_button_create(s_bar);
    lv_obj_set_style_bg_opa(s_btn_back, LV_OPA_TRANSP, 0);
    lv_obj_set_style_shadow_width(s_btn_back, 0, 0);
    lv_obj_set_style_radius(s_btn_back, 0, 0);
    lv_obj_set_style_pad_all(s_btn_back, 0, 0);
    lv_obj_align(s_btn_back, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_set_flex_flow(s_btn_back, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(s_btn_back, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(s_btn_back, 10, 0);
    lv_obj_add_event_cb(s_btn_back, on_back_click, LV_EVENT_CLICKED, NULL);
    if (grp) lv_group_remove_obj(s_btn_back);

    s_lbl_brand = lv_label_create(s_btn_back);
    {
        char host[32];
        shell_get_hostname(host, sizeof(host));
        lv_label_set_text(s_lbl_brand, host);
    }

    s_lbl_sep = lv_label_create(s_btn_back);
    lv_label_set_text(s_lbl_sep, "/");
    lv_obj_add_flag(s_lbl_sep, LV_OBJ_FLAG_HIDDEN);

    s_lbl_app = lv_label_create(s_btn_back);
    lv_label_set_text(s_lbl_app, "");
    lv_obj_add_flag(s_lbl_app, LV_OBJ_FLAG_HIDDEN);

    /* Center: Clock + transient centered title-bar notice (swaps cleanly in place) */
    s_lbl_clock = lv_label_create(s_bar);
    lv_label_set_text(s_lbl_clock, "12:00");
    lv_obj_align(s_lbl_clock, LV_ALIGN_CENTER, 0, 0);

    s_lbl_bar_msg = lv_label_create(s_bar);
    lv_label_set_text(s_lbl_bar_msg, "");
    lv_label_set_long_mode(s_lbl_bar_msg, LV_LABEL_LONG_DOT);
    lv_obj_set_style_max_width(s_lbl_bar_msg, 460, 0);
    lv_obj_set_style_text_align(s_lbl_bar_msg, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_lbl_bar_msg, LV_ALIGN_CENTER, 0, 0);
    lv_obj_add_flag(s_lbl_bar_msg, LV_OBJ_FLAG_HIDDEN);

    /* Right: Status cluster (V2 solid Apple/iOS 24-26px icons + 36x20 battery) */
    lv_obj_t *right = lv_obj_create(s_bar);
    lv_obj_remove_flag(right, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(right, LV_SIZE_CONTENT, G3K_STATUS_BAR_H - 4);
    lv_obj_align(right, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_obj_set_style_bg_opa(right, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(right, 0, 0);
    lv_obj_set_style_pad_all(right, 0, 0);
    lv_obj_set_flex_flow(right, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(right, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(right, 15, 0);

    /* Global active Timer pill (clickable -> opens Timer app on active tab) */
    s_btn_tmr = lv_button_create(right);
    lv_obj_set_size(s_btn_tmr, LV_SIZE_CONTENT, 28);
    lv_obj_remove_flag(s_btn_tmr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_opa(s_btn_tmr, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_color(s_btn_tmr, G3K_COL_ACCENT, 0);
    lv_obj_set_style_border_width(s_btn_tmr, 1, 0);
    lv_obj_set_style_radius(s_btn_tmr, 0, 0);
    lv_obj_set_style_pad_hor(s_btn_tmr, 8, 0);
    lv_obj_set_style_pad_ver(s_btn_tmr, 0, 0);
    lv_obj_set_style_shadow_width(s_btn_tmr, 0, 0);
    lv_obj_add_event_cb(s_btn_tmr, on_status_tmr_click, LV_EVENT_CLICKED, NULL);
    lv_obj_add_flag(s_btn_tmr, LV_OBJ_FLAG_HIDDEN);
    if (grp) lv_group_remove_obj(s_btn_tmr);

    s_lbl_tmr = lv_label_create(s_btn_tmr);
    lv_label_set_text(s_lbl_tmr, "");
    lv_obj_center(s_lbl_tmr);

    /* Global armed RTC Alarm pill (clickable -> opens Timer app on Alarm tab) */
    s_btn_alm = lv_button_create(right);
    lv_obj_set_size(s_btn_alm, LV_SIZE_CONTENT, 28);
    lv_obj_remove_flag(s_btn_alm, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_opa(s_btn_alm, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_color(s_btn_alm, G3K_COL_BORDER_STRONG, 0);
    lv_obj_set_style_border_width(s_btn_alm, 1, 0);
    lv_obj_set_style_radius(s_btn_alm, 0, 0);
    lv_obj_set_style_pad_hor(s_btn_alm, 8, 0);
    lv_obj_set_style_pad_ver(s_btn_alm, 0, 0);
    lv_obj_set_style_shadow_width(s_btn_alm, 0, 0);
    lv_obj_add_event_cb(s_btn_alm, on_status_alm_click, LV_EVENT_CLICKED, NULL);
    lv_obj_add_flag(s_btn_alm, LV_OBJ_FLAG_HIDDEN);
    if (grp) lv_group_remove_obj(s_btn_alm);

    s_lbl_alm = lv_label_create(s_btn_alm);
    lv_label_set_text(s_lbl_alm, "");
    lv_obj_center(s_lbl_alm);

    s_img_nc = lv_image_create(right);
    lv_image_set_src(s_img_nc, &g3k_st_icon_cloud);
    lv_obj_set_style_image_recolor(s_img_nc, G3K_COL_BAR_MUTED, 0);
    lv_obj_set_style_image_recolor_opa(s_img_nc, LV_OPA_COVER, 0);
    lv_obj_add_flag(s_img_nc, LV_OBJ_FLAG_HIDDEN);

    /* Top-right IME mode indicator: A / 拼 / 五 (pixel-centered 26x24 solid inverted A8 badge) */
    s_btn_ime = lv_button_create(right);
    lv_obj_set_size(s_btn_ime, 26, 24);
    lv_obj_remove_flag(s_btn_ime, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_opa(s_btn_ime, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_btn_ime, 0, 0);
    lv_obj_set_style_radius(s_btn_ime, 0, 0);
    lv_obj_set_style_pad_all(s_btn_ime, 0, 0);
    lv_obj_set_style_shadow_width(s_btn_ime, 0, 0);
    lv_obj_add_event_cb(s_btn_ime, on_ime_badge_click, LV_EVENT_CLICKED, NULL);
    if (grp) lv_group_remove_obj(s_btn_ime);

    s_img_ime = lv_image_create(s_btn_ime);
    lv_image_set_src(s_img_ime, &g3k_st_icon_ime_en);
    lv_obj_set_style_image_recolor(s_img_ime, G3K_COL_BAR_MUTED, 0);
    lv_obj_set_style_image_recolor_opa(s_img_ime, LV_OPA_COVER, 0);
    lv_obj_center(s_img_ime);

    /* Peripherals icon + optional '+' */
    s_periph_box = lv_obj_create(right);
    lv_obj_remove_flag(s_periph_box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(s_periph_box, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(s_periph_box, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_periph_box, 0, 0);
    lv_obj_set_style_pad_all(s_periph_box, 0, 0);
    lv_obj_set_flex_flow(s_periph_box, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(s_periph_box, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(s_periph_box, 2, 0);
    lv_obj_add_flag(s_periph_box, LV_OBJ_FLAG_HIDDEN);

    s_img_periph = lv_image_create(s_periph_box);
    lv_image_set_src(s_img_periph, &g3k_st_icon_usb_plug);
    lv_obj_set_style_image_recolor(s_img_periph, G3K_COL_BAR_MUTED, 0);
    lv_obj_set_style_image_recolor_opa(s_img_periph, LV_OPA_COVER, 0);

    s_lbl_periph_plus = lv_label_create(s_periph_box);
    lv_label_set_text(s_lbl_periph_plus, "+");
    lv_obj_add_flag(s_lbl_periph_plus, LV_OBJ_FLAG_HIDDEN);

    s_img_bt = lv_image_create(right);
    lv_image_set_src(s_img_bt, &g3k_st_icon_bluetooth);
    lv_obj_set_style_image_recolor(s_img_bt, G3K_COL_BAR_MUTED, 0);
    lv_obj_set_style_image_recolor_opa(s_img_bt, LV_OPA_COVER, 0);
    lv_obj_set_style_image_opa(s_img_bt, LV_OPA_40, 0);

    s_img_wifi = lv_image_create(right);
    lv_image_set_src(s_img_wifi, &g3k_st_icon_wifi_off);
    lv_obj_set_style_image_recolor(s_img_wifi, G3K_COL_BAR_MUTED, 0);
    lv_obj_set_style_image_recolor_opa(s_img_wifi, LV_OPA_COVER, 0);
    lv_obj_set_style_image_opa(s_img_wifi, LV_OPA_40, 0);

    /* Battery icon + percentage */
    s_bat_box = lv_obj_create(right);
    lv_obj_remove_flag(s_bat_box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(s_bat_box, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(s_bat_box, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_bat_box, 0, 0);
    lv_obj_set_style_pad_all(s_bat_box, 0, 0);
    lv_obj_set_flex_flow(s_bat_box, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(s_bat_box, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(s_bat_box, 7, 0);

    s_img_bat = lv_image_create(s_bat_box);
    lv_image_set_src(s_img_bat, &g3k_st_icon_bat_100);
    lv_obj_set_style_image_recolor(s_img_bat, G3K_COL_BAR_MUTED, 0);
    lv_obj_set_style_image_recolor_opa(s_img_bat, LV_OPA_COVER, 0);

    s_lbl_bat = lv_label_create(s_bat_box);
    lv_label_set_text(s_lbl_bat, "100%");

    /* ---------- Content Container ---------- */
    s_content = lv_obj_create(s_root);
    lv_obj_set_size(s_content, G3K_SCREEN_W, G3K_CONTENT_H);
    lv_obj_align(s_content, LV_ALIGN_TOP_LEFT, 0, G3K_STATUS_BAR_H);
    lv_obj_remove_flag(s_content, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(s_content, G3K_COL_BG, 0);
    lv_obj_set_style_bg_opa(s_content, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_content, 0, 0);
    lv_obj_set_style_radius(s_content, 0, 0);
    lv_obj_set_style_pad_all(s_content, 0, 0);

    /* ---------- Bottom Keybar (34px) ---------- */
    s_keybar = lv_obj_create(s_root);
    lv_obj_set_size(s_keybar, G3K_SCREEN_W, G3K_KEYBAR_H);
    lv_obj_align(s_keybar, LV_ALIGN_BOTTOM_LEFT, 0, 0);
    lv_obj_remove_flag(s_keybar, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(s_keybar, G3K_COL_PANEL, 0);
    lv_obj_set_style_bg_opa(s_keybar, LV_OPA_COVER, 0);
    lv_obj_set_style_border_side(s_keybar, LV_BORDER_SIDE_TOP, 0);
    lv_obj_set_style_border_color(s_keybar, G3K_COL_BORDER, 0);
    lv_obj_set_style_border_width(s_keybar, 1, 0);
    lv_obj_set_style_radius(s_keybar, 0, 0);
    lv_obj_set_style_pad_hor(s_keybar, 16, 0);
    lv_obj_set_style_pad_ver(s_keybar, 0, 0);
    lv_obj_set_flex_flow(s_keybar, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(s_keybar, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(s_keybar, 16, 0);

    /* Left flex container: swaps between tooltip hints and IME candidate bar without covering right status */
    s_key_left = lv_obj_create(s_keybar);
    lv_obj_remove_flag(s_key_left, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(s_key_left, LV_SIZE_CONTENT, LV_PCT(100));
    lv_obj_set_flex_grow(s_key_left, 1);
    lv_obj_set_style_bg_opa(s_key_left, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_key_left, 0, 0);
    lv_obj_set_style_pad_all(s_key_left, 0, 0);
    lv_obj_set_flex_flow(s_key_left, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(s_key_left, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    s_key_hints = lv_obj_create(s_key_left);
    lv_obj_remove_flag(s_key_hints, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(s_key_hints, LV_SIZE_CONTENT, LV_PCT(100));
    lv_obj_set_style_bg_opa(s_key_hints, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_key_hints, 0, 0);
    lv_obj_set_style_pad_all(s_key_hints, 0, 0);
    lv_obj_set_flex_flow(s_key_hints, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(s_key_hints, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(s_key_hints, 18, 0);

    /* IME candidate bar inside s_key_left (never covers s_key_right!) */
    s_ime_bar = lv_obj_create(s_key_left);
    lv_obj_remove_flag(s_ime_bar, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(s_ime_bar, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_opa(s_ime_bar, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_ime_bar, 0, 0);
    lv_obj_set_style_pad_all(s_ime_bar, 0, 0);
    lv_obj_set_flex_flow(s_ime_bar, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(s_ime_bar, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(s_ime_bar, 8, 0);
    lv_obj_add_flag(s_ime_bar, LV_OBJ_FLAG_HIDDEN);

    s_key_right = lv_label_create(s_keybar);
    lv_label_set_text(s_key_right, "");
    lv_obj_set_style_text_font(s_key_right, f->mono_sm, 0);

    /* ---------- SD Missing / Abnormal Overlay (covers menu + bottom tooltip) ---------- */
    s_sd_missing_pane = lv_obj_create(s_root);
    lv_obj_set_size(s_sd_missing_pane, G3K_SCREEN_W, G3K_SCREEN_H - G3K_STATUS_BAR_H);
    lv_obj_align(s_sd_missing_pane, LV_ALIGN_TOP_LEFT, 0, G3K_STATUS_BAR_H);
    lv_obj_remove_flag(s_sd_missing_pane, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(s_sd_missing_pane, G3K_COL_BG, 0);
    lv_obj_set_style_bg_opa(s_sd_missing_pane, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_sd_missing_pane, 0, 0);
    lv_obj_set_style_radius(s_sd_missing_pane, 0, 0);
    lv_obj_set_style_pad_all(s_sd_missing_pane, 0, 0);
    lv_obj_add_flag(s_sd_missing_pane, LV_OBJ_FLAG_HIDDEN);

    s_sd_missing_img = lv_image_create(s_sd_missing_pane);
    lv_image_set_src(s_sd_missing_img, &g3k_st_icon_sd_missing);
    lv_obj_set_style_image_recolor(s_sd_missing_img, G3K_COL_TEXT_MUTED, 0);
    lv_obj_set_style_image_recolor_opa(s_sd_missing_img, LV_OPA_COVER, 0);
    lv_obj_center(s_sd_missing_img);

    apply_shell_styles();

    s_last_ui_scale5 = hal_power_get_contrast_scale5();
    lv_timer_create(status_timer_cb, 500, NULL);
    status_timer_cb(NULL);

    /* Transparent full-screen wake shield (active only in SLEEP so first touch wakes cleanly) */
    s_sleep_overlay = lv_obj_create(lv_layer_sys());
    lv_obj_set_size(s_sleep_overlay, G3K_SCREEN_W, G3K_SCREEN_H);
    lv_obj_align(s_sleep_overlay, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_remove_flag(s_sleep_overlay, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_opa(s_sleep_overlay, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_sleep_overlay, 0, 0);
    lv_obj_set_style_radius(s_sleep_overlay, 0, 0);
    lv_obj_set_style_pad_all(s_sleep_overlay, 0, 0);
    lv_obj_add_event_cb(s_sleep_overlay, on_sleep_overlay_press, LV_EVENT_PRESSED, NULL);
    lv_obj_add_flag(s_sleep_overlay, LV_OBJ_FLAG_HIDDEN);
    if (grp) lv_group_remove_obj(s_sleep_overlay);

    /* Apply persisted touchscreen enable/disable setting */
    g3k_state_lock();
    bool touch_en = g3k_state_get()->settings.touch_enabled;
    g3k_state_unlock();
    ui_shell_apply_touch_enabled(touch_en);

    /* Reset idle timer & wake from DIMMED on any touch/pointer tap */
    lv_indev_t *ind = lv_indev_get_next(NULL);
    while (ind) {
        if (lv_indev_get_type(ind) == LV_INDEV_TYPE_POINTER) {
            lv_indev_add_event_cb(ind, on_pointer_activity, LV_EVENT_PRESSED, NULL);
        }
        ind = lv_indev_get_next(ind);
    }
    /* Wrap display flush callback so HAL_PWR_DIMMED renders darkened monochrome */
    lv_display_t *disp = lv_display_get_default();
    if (disp && !s_orig_flush_cb) {
        s_orig_flush_cb = lv_display_get_flush_cb(disp);
        if (s_orig_flush_cb) {
            lv_display_set_flush_cb(disp, dim_mono_flush_cb);
        }
    }

    hal_power_set_state_cb(on_pwr_state_changed);

    ui_shell_open_app(G3K_APP_LAUNCHER);
    s_shell_ready = true;
}
