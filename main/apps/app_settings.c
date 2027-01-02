#include "apps/app_settings.h"
#include "ui/ui_shell.h"
#include "core/sys_state.h"
#include "core/fonts.h"
#include "core/ime.h"
#include "core/theme.h"
#include "core/nextcloud.h"
#include "core/nc_push.h"
#include "hal/hal_wifi.h"
#include "hal/tusb_usbnet_host.h"
#include "hal/hal_bt.h"
#include "hal/hal_sdcard.h"
#include "hal/hal_power.h"
#include "hal/hal_audio.h"
#include "hal/hal_launcher.h"
#include "hal/hal_input.h"
#include "app_config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <time.h>
#include "bsp/esp-bsp.h"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_system.h"
#include "esp_timer.h"

typedef enum {
    SET_TAB_NETWORK = 0,
    SET_TAB_DATETIME,
    SET_TAB_DISPLAY,
    SET_TAB_SOUND,
    SET_TAB_USBC,
    SET_TAB_LANGUAGE,
    SET_TAB_NEXTCLOUD,
    SET_TAB_BLUETOOTH,
    SET_TAB_ABOUT,
    SET_TAB_COUNT,
} settings_tab_t;

typedef enum {
    EDIT_NONE = 0,
    EDIT_HOSTNAME,
    EDIT_WIFI_ADD_SSID,
    EDIT_WIFI_CONNECT_PASS,
    EDIT_DT_DATE,
    EDIT_DT_TIME,
    EDIT_NC_URL,
    EDIT_NC_USER,
    EDIT_NC_PASS,
    EDIT_NC_DIR,
} set_edit_field_t;

static settings_tab_t s_tab      = SET_TAB_NETWORK;
static int            s_idx      = 0;
static int            s_about_armed = -1; /* -1=none, 0=Reboot, 1=Recovery */
static bool           s_focused  = false;
static void         (*s_on_focus_cb)(void) = NULL;
static void         (*s_on_leave_cb)(void) = NULL;

static lv_obj_t   *s_body       = NULL;
static lv_timer_t *s_poll_timer = NULL;

static lv_obj_t *s_live_time_lbl  = NULL;
static lv_obj_t *s_live_wifi_lbl  = NULL;
static lv_obj_t *s_live_nc_lbl      = NULL;
static lv_obj_t *s_live_nc_push_lbl = NULL;
static lv_obj_t *s_live_bt_lbl    = NULL;
static lv_obj_t *s_live_mem_lbl   = NULL;
static lv_obj_t *s_live_sd_lbl    = NULL;
static lv_obj_t *s_live_bat_lbl   = NULL;
static lv_obj_t *s_live_up_lbl    = NULL;

static hal_wifi_ap_t   s_wifi_aps[HAL_WIFI_MAX_APS];
static size_t          s_wifi_ap_n       = 0;
static g3k_wifi_cred_t s_wifi_saved[G3K_MAX_SAVED_WIFI];
static size_t          s_wifi_saved_n    = 0;
static bool            s_wifi_scanning   = false;
static bool            s_last_wifi_conn  = false;
static bool            s_last_wifi_usb_p = false;
static char            s_last_wifi_ssid[64];
static g3k_usb_net_state_t s_last_usb_net;
typedef struct {
    char    mac[24];
    char    name[48];
    uint8_t addr_type;
    bool    is_hid;
    bool    connected;
    int     battery;
} bt_paired_item_t;

static hal_bt_device_t  s_bt_devs[HAL_BT_MAX_DEVICES];
static size_t           s_bt_dev_n        = 0;
static bt_paired_item_t s_bt_paired[4];
static size_t           s_bt_paired_n     = 0;
static bool             s_bt_was_scanning = false;
static bool             s_last_bt_conn    = false;
static bool             s_last_bt_hid     = false;
static int              s_last_bt_bat     = -1;
static bool             s_last_hp_state   = false;
static char            s_pending_ssid[64];

static lv_obj_t        *s_edit_scrim = NULL;
static lv_obj_t        *s_edit_ta    = NULL;
static lv_obj_t        *s_edit_err   = NULL;
static set_edit_field_t s_edit_field = EDIT_NONE;

static const char *s_tz_labels[] = {
    "UTC", "CST (UTC+8)", "JST (UTC+9)", "EST (UTC-5)", "PST (UTC-8)", "CET (UTC+1)"
};
static const char *s_tz_values[] = {
    "UTC0", "CST-8", "JST-9", "EST5EDT", "PST8PDT", "CET-1CEST"
};
#define TZ_COUNT (sizeof(s_tz_values) / sizeof(s_tz_values[0]))

#define PWR_DIM_MAX_MIN 120
#define PWR_SLP_MAX_MIN 240
#define PWR_OFF_MAX_MIN 480

static void render_panel(void);
static void open_edit_modal(set_edit_field_t field);
static void close_edit_modal(void);

/* ==================== ITEM COUNTS ==================== */
static int net_usb_cnt(void)    { return s_last_usb_net.attached ? 1 : 0; }
static int net_wifi_idx(void)   { return 0; }
static int net_host_idx(void)   { return 1; }
static int net_saved_base(void) { return 2; }
static int net_add_idx(void)    { return net_saved_base() + (int)s_wifi_saved_n; }
static int net_scan_idx(void)   { return net_add_idx() + 1; }
static int net_usb_idx(void)    { return net_scan_idx() + 1 + (int)s_wifi_ap_n; }

static int item_count(settings_tab_t tab)
{
    switch (tab) {
    case SET_TAB_NETWORK:   return net_usb_cnt() + 4 + (int)s_wifi_saved_n + (int)s_wifi_ap_n;
    case SET_TAB_DATETIME:  return 6;
    case SET_TAB_DISPLAY:   return 7;
    case SET_TAB_SOUND:     return 3;
    case SET_TAB_USBC:      return 1;
    case SET_TAB_LANGUAGE:  return 1;
    case SET_TAB_NEXTCLOUD: return 6;
    case SET_TAB_BLUETOOTH: return 2 + (int)s_bt_paired_n + (int)s_bt_dev_n;
    case SET_TAB_ABOUT:     return 2;
    default:                return 0;
    }
}

static bool item_is_toggle(settings_tab_t tab, int idx)
{
    switch (tab) {
    case SET_TAB_NETWORK:   return idx == net_wifi_idx();
    case SET_TAB_DATETIME:  return idx <= 1;
    case SET_TAB_DISPLAY:   return idx == 6;
    case SET_TAB_SOUND:     return idx == 0;
    case SET_TAB_USBC:      return idx == 0;
    case SET_TAB_LANGUAGE:  return idx == 0;
    case SET_TAB_NEXTCLOUD: return idx == 0;
    case SET_TAB_BLUETOOTH: return idx == 0;
    default:                return false;
    }
}

static bool item_is_adjustable(settings_tab_t tab, int idx)
{
    switch (tab) {
    case SET_TAB_DATETIME:  return idx == 2;
    case SET_TAB_DISPLAY:   return idx <= 5;
    case SET_TAB_SOUND:     return idx == 1;
    default:                return false;
    }
}

/* ==================== UI PRIMITIVES ==================== */
/* Match item_count's two variable-length tabs. Headers and info rows are skipped. */
static lv_obj_t *s_options[LV_MAX(5 + G3K_MAX_SAVED_WIFI + HAL_WIFI_MAX_APS,
                                 2 + LV_ARRAYLEN(s_bt_paired) + HAL_BT_MAX_DEVICES)];

static void style_option(int index, bool focused)
{
    if (!s_body || index < 0 || (size_t)index >= LV_ARRAYLEN(s_options)) return;
    lv_obj_t *row = s_options[index];
    if (!row) return;
    const g3k_fonts_t *f = g3k_fonts_get();
    lv_obj_t *key = lv_obj_get_child(row, 0);
    lv_obj_set_style_bg_color(row, focused ? G3K_COL_FOCUS_BG : G3K_COL_SURFACE, 0);
    lv_obj_set_style_text_font(key, focused ? f->ui_bold_sm : f->ui_sm, 0);
    lv_obj_set_style_text_color(key, focused ? G3K_COL_FOCUS_FG : G3K_COL_TEXT, 0);
    if (lv_obj_get_child_count(row) > 1) {
        lv_obj_set_style_text_color(lv_obj_get_child(row, 1),
                                    focused ? G3K_COL_FOCUS_MUTED : G3K_COL_TEXT_MUTED, 0);
    }
    if (focused) lv_obj_scroll_to_view(row, LV_ANIM_OFF);
}

static lv_obj_t *make_opt_row(lv_obj_t *parent, const char *key, const char *val,
                              bool focused, lv_event_cb_t cb, void *ud, lv_obj_t **out_val)
{
    lv_obj_t *row = g3k_ui_menu_row(parent, key, val, focused, false, 52, cb, ud);
    size_t index = (uintptr_t)ud;
    if (index < LV_ARRAYLEN(s_options)) s_options[index] = row;
    lv_group_t *g = hal_input_get_group();
    if (g) lv_group_remove_obj(row);
    if (out_val) {
        uint32_t cc = lv_obj_get_child_count(row);
        if (cc >= 2) {
            *out_val = lv_obj_get_child(row, (int32_t)(cc - 1));
        } else {
            const g3k_fonts_t *f = g3k_fonts_get();
            lv_obj_t *r = lv_label_create(row);
            lv_label_set_text(r, "");
            lv_obj_set_style_text_font(r, f->mono_sm, 0);
            lv_obj_set_style_text_color(r, focused ? G3K_COL_FOCUS_MUTED : G3K_COL_TEXT_MUTED, 0);
            *out_val = r;
        }
    }
    if (focused) lv_obj_scroll_to_view(row, LV_ANIM_OFF);
    return row;
}

static lv_obj_t *make_sec_hdr(lv_obj_t *parent, const char *title)
{
    const g3k_fonts_t *f = g3k_fonts_get();
    lv_obj_t *box = lv_obj_create(parent);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(box, LV_PCT(100), 30);
    lv_obj_set_style_bg_color(box, G3K_COL_SURFACE_ALT, 0);
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
    lv_obj_set_style_border_side(box, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_color(box, G3K_COL_BORDER, 0);
    lv_obj_set_style_border_width(box, 1, 0);
    lv_obj_set_style_radius(box, 0, 0);
    lv_obj_set_style_pad_hor(box, 16, 0);
    lv_obj_set_style_pad_ver(box, 0, 0);
    lv_obj_set_flex_flow(box, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(box, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    lv_obj_t *l = lv_label_create(box);
    lv_label_set_text(l, title ? title : "");
    lv_obj_set_style_text_font(l, f->ui_xs, 0);
    lv_obj_set_style_text_color(l, G3K_COL_TEXT_MUTED, 0);
    return box;
}

static lv_obj_t *make_info_row(lv_obj_t *parent, const char *k, const char *v,
                               lv_color_t val_col, lv_obj_t **out_val)
{
    const g3k_fonts_t *f = g3k_fonts_get();
    lv_obj_t *row = lv_obj_create(parent);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(row, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_min_height(row, 42, 0);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_side(row, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_color(row, G3K_COL_BORDER, 0);
    lv_obj_set_style_border_width(row, 1, 0);
    lv_obj_set_style_radius(row, 0, 0);
    lv_obj_set_style_pad_hor(row, 16, 0);
    lv_obj_set_style_pad_ver(row, 8, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, 12, 0);

    lv_obj_t *kl = lv_label_create(row);
    lv_label_set_text(kl, k ? k : "");
    lv_obj_set_style_text_font(kl, f->ui_sm, 0);
    lv_obj_set_style_text_color(kl, G3K_COL_TEXT_MUTED, 0);

    lv_obj_t *vl = lv_label_create(row);
    lv_label_set_text(vl, v ? v : "");
    lv_obj_set_style_text_font(vl, f->mono_sm, 0);
    lv_obj_set_style_text_color(vl, val_col, 0);
    lv_obj_set_style_text_align(vl, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_set_flex_grow(vl, 1);
    lv_label_set_long_mode(vl, LV_LABEL_LONG_WRAP);

    if (out_val) *out_val = vl;
    return row;
}

static void fmt_short_val(const char *s, char *out, size_t sz, const char *empty_str)
{
    if (!s || !s[0]) { snprintf(out, sz, "%s", empty_str); return; }
    size_t n = strlen(s);
    if (n < sz) snprintf(out, sz, "%s", s);
    else        snprintf(out, sz, "%.*s...", (int)(sz - 4), s);
}

/* ==================== SETTING MUTATORS ==================== */
static void toggle_wifi(void)
{
    g3k_state_lock();
    bool en = g3k_state_get()->wifi.enabled;
    g3k_state_unlock();
    hal_wifi_set_enabled(!en);
    render_panel();
}

static void do_wifi_scan(void)
{
    if (hal_wifi_scan_start() == ESP_OK) {
        s_wifi_scanning = true;
        render_panel();
    } else {
        hal_audio_play(HAL_SFX_ERROR);
    }
}

static void toggle_ntp(void)
{
    g3k_state_lock();
    bool next = !g3k_state_get()->settings.ntp_enabled;
    g3k_state_get()->settings.ntp_enabled = next;
    g3k_state_unlock();
    g3k_state_save_settings();
    if (next) hal_wifi_sync_ntp();
    render_panel();
}

static void toggle_24h(void)
{
    g3k_state_lock();
    g3k_state_get()->settings.use_24h = !g3k_state_get()->settings.use_24h;
    g3k_state_unlock();
    g3k_state_save_settings();
    render_panel();
}

static void adjust_tz(int delta)
{
    g3k_state_lock();
    int cur = 0;
    for (size_t i = 0; i < TZ_COUNT; i++) {
        if (strcmp(g3k_state_get()->settings.timezone, s_tz_values[i]) == 0) { cur = (int)i; break; }
    }
    int idx = (cur + delta + (int)TZ_COUNT) % (int)TZ_COUNT;
    strncpy(g3k_state_get()->settings.timezone, s_tz_values[idx], sizeof(g3k_state_get()->settings.timezone) - 1);
    g3k_state_unlock();
    hal_rtc_apply_timezone(s_tz_values[idx]);
    g3k_state_save_settings();
    render_panel();
}

static void cycle_theme(void)
{
    g3k_state_lock();
    g3k_theme_id_t next = g3k_state_get()->settings.theme == G3K_THEME_GRAY ? G3K_THEME_AQUA : G3K_THEME_GRAY;
    g3k_state_get()->settings.theme = (uint8_t)next;
    g3k_state_unlock();
    g3k_state_save_settings();
    if (ui_shell_current_app() == G3K_APP_MARKDOWN) {
        ui_shell_toast("Applies when editor closes");
        render_panel();
        return;
    }
    g3k_theme_set(next);
    ui_shell_refresh_theme();
}

static void cycle_font_size(void)
{
    g3k_state_lock();
    int cur = g3k_state_get()->settings.font_delta;
    int next = (cur >= 12) ? 9 : 12;
    g3k_state_get()->settings.font_delta = next;
    g3k_state_unlock();
    g3k_state_save_settings();
    if (ui_shell_current_app() == G3K_APP_MARKDOWN) {
        ui_shell_toast("Applies when editor closes");
        render_panel();
        return;
    }
    g3k_fonts_set_delta(next);
    g3k_theme_set(g3k_theme_get());
    ui_shell_refresh_fonts();
}

static void set_brightness_val(int br)
{
    if (br < 10)  br = 10;
    if (br > 100) br = 100;
    g3k_state_lock();
    g3k_state_get()->settings.brightness = br;
    g3k_state_unlock();
    if (hal_power_apply_brightness(br)) {
        ui_shell_invalidate_display();
    }
    g3k_state_save_settings();
    render_panel();
}

static void adjust_brightness(int delta)
{
    g3k_state_lock();
    int br = g3k_state_get()->settings.brightness;
    g3k_state_unlock();
    set_brightness_val(br + delta);
}

static uint16_t step_min_1(uint16_t cur, uint16_t max_val, int delta, bool wrap)
{
    int next = (int)cur + delta;
    if (wrap) {
        if (next > (int)max_val) next = 0;
        else if (next < 0)       next = (int)max_val;
    } else {
        if (next < 0)            next = 0;
        if (next > (int)max_val) next = (int)max_val;
    }
    return (uint16_t)next;
}

static void fmt_min_opt(uint16_t m, char *out, size_t sz)
{
    if (m == 0)                        snprintf(out, sz, "Off");
    else if (m >= 60 && (m % 60) == 0) snprintf(out, sz, "%uh", (unsigned)(m / 60));
    else if (m > 60)                   snprintf(out, sz, "%uh %um", (unsigned)(m / 60), (unsigned)(m % 60));
    else                               snprintf(out, sz, "%um", (unsigned)m);
}

static void adjust_power_timer(int which, int delta, bool wrap)
{
    g3k_state_lock();
    g3k_sys_settings_t *ss = &g3k_state_get()->settings;
    if (which == 0)      ss->dim_after_min      = step_min_1(ss->dim_after_min,      PWR_DIM_MAX_MIN, delta, wrap);
    else if (which == 1) ss->sleep_after_min    = step_min_1(ss->sleep_after_min,    PWR_SLP_MAX_MIN, delta, wrap);
    else if (which == 2) ss->poweroff_after_min = step_min_1(ss->poweroff_after_min, PWR_OFF_MAX_MIN, delta, wrap);
    g3k_state_unlock();
    g3k_state_save_settings();
    hal_power_note_activity();
    render_panel();
}

static void step_brightness(void)
{
    g3k_state_lock();
    int br = g3k_state_get()->settings.brightness;
    g3k_state_unlock();
    set_brightness_val(br >= 100 ? 10 : br + 10);
}

static void toggle_sound_enabled(void)
{
    g3k_state_lock();
    bool next = !g3k_state_get()->settings.sound_enabled;
    int vol   = g3k_state_get()->settings.sound_volume;
    g3k_state_get()->settings.sound_enabled = next;
    g3k_state_unlock();
    g3k_state_save_settings();
    hal_audio_apply_settings(next, vol);
    if (next) hal_audio_play(HAL_SFX_CONFIRM);
    render_panel();
}

static void set_sound_volume(int vol)
{
    if (vol > 100) vol = 100;
    if (vol < 0)   vol = 0;
    g3k_state_lock();
    bool en = g3k_state_get()->settings.sound_enabled;
    g3k_state_get()->settings.sound_volume = vol;
    g3k_state_unlock();
    g3k_state_save_settings();
    hal_audio_apply_settings(en, vol);
    if (en && vol > 0) hal_audio_play(HAL_SFX_NAV);
    render_panel();
}

static void step_sound_volume(void)
{
    g3k_state_lock();
    int vol = g3k_state_get()->settings.sound_volume;
    g3k_state_unlock();
    set_sound_volume(vol >= 100 ? 0 : vol + 10);
}

static void adjust_sound_volume(int delta)
{
    g3k_state_lock();
    int vol = g3k_state_get()->settings.sound_volume;
    g3k_state_unlock();
    set_sound_volume(vol + delta);
}

static void toggle_touch_enabled(void)
{
    g3k_state_lock();
    bool en = !g3k_state_get()->settings.touch_enabled;
    g3k_state_get()->settings.touch_enabled = en;
    g3k_state_unlock();
    g3k_state_save_settings();
    ui_shell_apply_touch_enabled(en);
    render_panel();
}

static void toggle_usbc_mode(void)
{
    g3k_state_lock();
    uint8_t next = (g3k_state_get()->settings.usbc_mode == G3K_USBC_OTG_HOST)
                   ? G3K_USBC_SERIAL_JTAG : G3K_USBC_OTG_HOST;
    g3k_state_get()->settings.usbc_mode = next;
    g3k_state_unlock();
    g3k_state_save_settings();
    ui_shell_toast("Reboot to apply");
    render_panel();
}

static void toggle_ime_scheme(void)
{
    g3k_ime_toggle_scheme();
    bool wb = (g3k_ime_get_cn_scheme() == G3K_IME_WB86);
    g3k_state_lock();
    g3k_state_get()->settings.ime_scheme = wb ? 1 : 0;
    g3k_state_unlock();
    g3k_state_save_settings();
    ui_shell_refresh_ime_ui();
    render_panel();
}

static void toggle_nc_auto_sync(void)
{
    g3k_state_lock();
    bool next = !g3k_state_get()->nextcloud.auto_sync;
    g3k_state_get()->nextcloud.auto_sync = next;
    g3k_state_unlock();
    g3k_state_save_nextcloud();
    if (next) {
        g3k_nextcloud_notify_dirty();
        g3k_nextcloud_notify_remote_change();
    } else {
        g3k_nc_push_poke();
    }
    render_panel();
}

static void toggle_bluetooth(void)
{
    g3k_state_lock();
    bool en = g3k_state_get()->bt.enabled;
    g3k_state_unlock();
    hal_bt_set_enabled(!en);
    render_panel();
}

static void start_bt_scan(void)
{
    if (!hal_bt_is_enabled()) hal_bt_set_enabled(true);
    if (hal_bt_scan_start() == ESP_OK) {
        s_bt_was_scanning = true;
        render_panel();
    } else {
        hal_audio_play(HAL_SFX_ERROR);
        ui_shell_toast("BT init failed");
    }
}

/* ==================== MODAL TEXT EDITOR ==================== */
static void close_edit_modal(void)
{
    if (s_edit_scrim) {
        ui_shell_clear_custom_input(s_edit_scrim);
        lv_obj_delete(s_edit_scrim);
        s_edit_scrim = NULL;
        s_edit_ta    = NULL;
        s_edit_err   = NULL;
    }
    s_edit_field = EDIT_NONE;
    if (s_focused) app_settings_embed_update_hints();
}

static void set_edit_err(const char *msg)
{
    if (s_edit_err) lv_label_set_text(s_edit_err, msg ? msg : "");
}

static void confirm_edit_modal(void)
{
    if (!s_edit_ta) { close_edit_modal(); return; }
    char val[160] = {0};
    snprintf(val, sizeof(val), "%s", lv_textarea_get_text(s_edit_ta));

    set_edit_field_t field = s_edit_field;

    switch (field) {
    case EDIT_HOSTNAME: {
        char *p = val;
        while (*p && isspace((unsigned char)*p)) p++;
        size_t len = strlen(p);
        while (len > 0 && isspace((unsigned char)p[len - 1])) p[--len] = '\0';
        if (len == 0) {
            snprintf(val, sizeof(val), "GADGET3000");
            p = val;
            len = strlen(p);
        }
        bool ok = (len <= 31);
        for (size_t i = 0; i < len && ok; i++) {
            unsigned char c = (unsigned char)p[i];
            if (!(isalnum(c) || c == '-' || c == '_')) ok = false;
        }
        if (!ok) {
            hal_audio_play(HAL_SFX_ERROR);
            set_edit_err("A-Z, 0-9, - _ (max 31)");
            return;
        }
        close_edit_modal();
        g3k_state_lock();
        snprintf(g3k_state_get()->settings.hostname, sizeof(g3k_state_get()->settings.hostname), "%s", p);
        g3k_state_unlock();
        g3k_state_save_settings();
        hal_wifi_set_hostname(p);
        ui_shell_refresh_hostname();
        hal_audio_play(HAL_SFX_CONFIRM);
        break;
    }
    case EDIT_WIFI_ADD_SSID:
        if (!val[0]) {
            hal_audio_play(HAL_SFX_ERROR);
            set_edit_err("SSID required");
            return;
        }
        close_edit_modal();
        snprintf(s_pending_ssid, sizeof(s_pending_ssid), "%.63s", val);
        open_edit_modal(EDIT_WIFI_CONNECT_PASS);
        return;
    case EDIT_WIFI_CONNECT_PASS:
        close_edit_modal();
        hal_audio_play(HAL_SFX_CONFIRM);
        hal_wifi_connect(s_pending_ssid, val);
        break;
    case EDIT_DT_DATE: {
        int y = 0, mo = 0, d = 0;
        if (sscanf(val, "%d-%d-%d", &y, &mo, &d) == 3 &&
            y >= 2000 && y <= 2099 && mo >= 1 && mo <= 12 && d >= 1 && d <= 31) {
            close_edit_modal();
            time_t now = 0; struct tm t = {0};
            time(&now); localtime_r(&now, &t);
            t.tm_year = y - 1900;
            t.tm_mon  = mo - 1;
            t.tm_mday = d;
            hal_rtc_write(&t);
            hal_audio_play(HAL_SFX_CONFIRM);
        } else {
            hal_audio_play(HAL_SFX_ERROR);
            set_edit_err("Format: YYYY-MM-DD");
            return;
        }
        break;
    }
    case EDIT_DT_TIME: {
        int hh = 0, mm = 0;
        if (sscanf(val, "%d:%d", &hh, &mm) == 2 &&
            hh >= 0 && hh <= 23 && mm >= 0 && mm <= 59) {
            close_edit_modal();
            time_t now = 0; struct tm t = {0};
            time(&now); localtime_r(&now, &t);
            t.tm_hour = hh;
            t.tm_min  = mm;
            t.tm_sec  = 0;
            hal_rtc_write(&t);
            hal_audio_play(HAL_SFX_CONFIRM);
        } else {
            hal_audio_play(HAL_SFX_ERROR);
            set_edit_err("Format: HH:MM");
            return;
        }
        break;
    }
    case EDIT_NC_URL:
        close_edit_modal();
        g3k_state_lock();
        snprintf(g3k_state_get()->nextcloud.url, sizeof(g3k_state_get()->nextcloud.url), "%s", val);
        if (val[0] && g3k_state_get()->nextcloud.status == G3K_NC_UNCONFIGURED) {
            g3k_state_get()->nextcloud.status = G3K_NC_IDLE;
        }
        g3k_state_unlock();
        g3k_state_save_nextcloud();
        g3k_nextcloud_notify_remote_change();
        g3k_nc_push_poke();
        hal_audio_play(HAL_SFX_CONFIRM);
        break;
    case EDIT_NC_USER:
        close_edit_modal();
        g3k_state_lock();
        snprintf(g3k_state_get()->nextcloud.username, sizeof(g3k_state_get()->nextcloud.username), "%s", val);
        g3k_state_unlock();
        g3k_state_save_nextcloud();
        g3k_nextcloud_notify_remote_change();
        g3k_nc_push_poke();
        hal_audio_play(HAL_SFX_CONFIRM);
        break;
    case EDIT_NC_PASS:
        close_edit_modal();
        g3k_state_lock();
        snprintf(g3k_state_get()->nextcloud.password, sizeof(g3k_state_get()->nextcloud.password), "%s", val);
        g3k_state_unlock();
        g3k_state_save_nextcloud();
        g3k_nextcloud_notify_remote_change();
        g3k_nc_push_poke();
        hal_audio_play(HAL_SFX_CONFIRM);
        break;
    case EDIT_NC_DIR:
        close_edit_modal();
        g3k_state_lock();
        snprintf(g3k_state_get()->nextcloud.remote_dir, sizeof(g3k_state_get()->nextcloud.remote_dir), "%s", val);
        g3k_state_unlock();
        g3k_state_save_nextcloud();
        g3k_nextcloud_notify_remote_change();
        g3k_nc_push_poke();
        hal_audio_play(HAL_SFX_CONFIRM);
        break;
    default:
        close_edit_modal();
        break;
    }

    render_panel();
}

static bool edit_modal_key_cb(uint32_t lv_key, uint8_t mod, uint8_t hid, void *ctx)
{
    (void)hid; (void)ctx;
    if (!s_edit_ta) return true;
    bool ctrl = (mod & (HAL_MOD_LCTRL | HAL_MOD_RCTRL)) != 0;
    bool alt  = (mod & (HAL_MOD_LALT  | HAL_MOD_RALT))  != 0;
    bool gui  = (mod & (HAL_MOD_LGUI  | HAL_MOD_RGUI))  != 0;

    if (lv_key == LV_KEY_ESC)       { hal_audio_play(HAL_SFX_BACK); close_edit_modal(); return true; }
    if (lv_key == LV_KEY_ENTER)     { confirm_edit_modal(); return true; }
    if (lv_key == LV_KEY_BACKSPACE) { set_edit_err(""); lv_textarea_delete_char(s_edit_ta); return true; }
    if (lv_key == LV_KEY_DEL)       { set_edit_err(""); lv_textarea_delete_char_forward(s_edit_ta); return true; }
    if (lv_key == LV_KEY_LEFT)      { lv_textarea_cursor_left(s_edit_ta); return true; }
    if (lv_key == LV_KEY_RIGHT)     { lv_textarea_cursor_right(s_edit_ta); return true; }
    if (lv_key == LV_KEY_HOME)      { lv_textarea_set_cursor_pos(s_edit_ta, 0); return true; }
    if (lv_key == LV_KEY_END)       { lv_textarea_set_cursor_pos(s_edit_ta, LV_TEXTAREA_CURSOR_LAST); return true; }
    if (ctrl && (lv_key == 'u' || lv_key == 'U' || lv_key == 0x15)) {
        set_edit_err("");
        lv_textarea_set_text(s_edit_ta, "");
        return true;
    }
    if (!ctrl && !alt && !gui && lv_key >= 0x20 && lv_key < 0x7F) {
        set_edit_err("");
        lv_textarea_add_char(s_edit_ta, lv_key);
        return true;
    }
    return true;
}

static void edit_modal_commit_cb(const char *utf8, void *ctx)
{
    (void)ctx;
    if (s_edit_ta && utf8 && utf8[0]) {
        set_edit_err("");
        lv_textarea_add_text(s_edit_ta, utf8);
    }
}

static void on_edit_scrim_click(lv_event_t *e)
{
    if (lv_event_get_target(e) == s_edit_scrim) {
        hal_audio_play(HAL_SFX_BACK);
        close_edit_modal();
    }
}

static void on_edit_cancel_btn(lv_event_t *e) { (void)e; hal_audio_play(HAL_SFX_BACK); close_edit_modal(); }
static void on_edit_ok_btn(lv_event_t *e)     { (void)e; confirm_edit_modal(); }

static void open_edit_modal(set_edit_field_t field)
{
    close_edit_modal();
    ui_shell_blur_input();
    hal_audio_play(HAL_SFX_MENU);
    s_edit_field = field;

    char init_val[160] = {0};
    char title[80]     = "EDIT";
    const char *ph     = "";
    bool is_pw         = false;

    g3k_state_lock();
    g3k_state_t *st = g3k_state_get();
    const char *hdr_right = "";
    const char *ok_lbl    = "Save";
    switch (field) {
    case EDIT_HOSTNAME:
        snprintf(title, sizeof(title), "HOSTNAME");
        ph = "GADGET3000";
        snprintf(init_val, sizeof(init_val), "%s", st->settings.hostname[0] ? st->settings.hostname : "GADGET3000");
        break;
    case EDIT_WIFI_ADD_SSID:
        snprintf(title, sizeof(title), "ADD WI-FI");
        ph = "SSID";
        ok_lbl = "Next";
        break;
    case EDIT_WIFI_CONNECT_PASS:
        snprintf(title, sizeof(title), "PASSWORD");
        hdr_right = s_pending_ssid;
        ph = "Password (optional)";
        ok_lbl = "Connect";
        is_pw = true;
        g3k_state_wifi_find_saved(s_pending_ssid, init_val, sizeof(init_val));
        break;
    case EDIT_DT_DATE: {
        snprintf(title, sizeof(title), "DATE");
        ph = "YYYY-MM-DD";
        time_t now = 0; struct tm tm_now = {0};
        time(&now); localtime_r(&now, &tm_now);
        snprintf(init_val, sizeof(init_val), "%04d-%02d-%02d",
                 tm_now.tm_year + 1900, tm_now.tm_mon + 1, tm_now.tm_mday);
        break;
    }
    case EDIT_DT_TIME: {
        snprintf(title, sizeof(title), "TIME");
        ph = "HH:MM";
        time_t now = 0; struct tm tm_now = {0};
        time(&now); localtime_r(&now, &tm_now);
        snprintf(init_val, sizeof(init_val), "%02d:%02d", tm_now.tm_hour, tm_now.tm_min);
        break;
    }
    case EDIT_NC_URL:
        snprintf(title, sizeof(title), "SERVER");
        ph = "https://cloud.example.com";
        snprintf(init_val, sizeof(init_val), "%s", st->nextcloud.url);
        break;
    case EDIT_NC_USER:
        snprintf(title, sizeof(title), "USERNAME");
        ph = "Username";
        snprintf(init_val, sizeof(init_val), "%s", st->nextcloud.username);
        break;
    case EDIT_NC_PASS:
        snprintf(title, sizeof(title), "PASSWORD");
        ph = "Password";
        is_pw = true;
        snprintf(init_val, sizeof(init_val), "%s", st->nextcloud.password);
        break;
    case EDIT_NC_DIR:
        snprintf(title, sizeof(title), "FOLDER");
        ph = "/Gadget3000";
        snprintf(init_val, sizeof(init_val), "%s", st->nextcloud.remote_dir);
        break;
    default:
        break;
    }
    g3k_state_unlock();

    const g3k_fonts_t *f = g3k_fonts_get();
    bool fs = ui_shell_is_fullscreen();

    s_edit_scrim = lv_obj_create(lv_layer_top());
    lv_obj_set_size(s_edit_scrim, G3K_SCREEN_W, fs ? G3K_SCREEN_H : G3K_CONTENT_H);
    lv_obj_align(s_edit_scrim, LV_ALIGN_TOP_LEFT, 0, fs ? 0 : G3K_STATUS_BAR_H);
    lv_obj_remove_flag(s_edit_scrim, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(s_edit_scrim, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_edit_scrim, LV_OPA_60, 0);
    lv_obj_set_style_border_width(s_edit_scrim, 0, 0);
    lv_obj_set_style_radius(s_edit_scrim, 0, 0);
    lv_obj_set_style_pad_all(s_edit_scrim, 0, 0);
    lv_obj_add_event_cb(s_edit_scrim, on_edit_scrim_click, LV_EVENT_CLICKED, NULL);

    lv_obj_t *dlg = lv_obj_create(s_edit_scrim);
    lv_obj_set_size(dlg, 600, LV_SIZE_CONTENT);
    lv_obj_center(dlg);
    lv_obj_remove_flag(dlg, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(dlg, G3K_COL_CTX_BG, 0);
    lv_obj_set_style_bg_opa(dlg, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(dlg, G3K_COL_CTX_BORDER, 0);
    lv_obj_set_style_border_width(dlg, 1, 0);
    lv_obj_set_style_radius(dlg, 0, 0);
    lv_obj_set_style_pad_all(dlg, 0, 0);
    lv_obj_set_flex_flow(dlg, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(dlg, 0, 0);

    g3k_ui_pane_hdr(dlg, title, hdr_right, NULL);

    lv_obj_t *body = lv_obj_create(dlg);
    lv_obj_remove_flag(body, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(body, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(body, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(body, 0, 0);
    lv_obj_set_style_pad_all(body, 18, 0);
    lv_obj_set_flex_flow(body, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(body, 14, 0);

    s_edit_ta = g3k_ui_input(body, ph, is_pw);
    lv_obj_set_width(s_edit_ta, LV_PCT(100));
    lv_obj_set_style_text_font(s_edit_ta, f->mono_md, 0);
    lv_textarea_set_text(s_edit_ta, init_val);
    lv_textarea_set_cursor_pos(s_edit_ta, LV_TEXTAREA_CURSOR_LAST);
    lv_obj_add_state(s_edit_ta, LV_STATE_FOCUSED);

    lv_obj_t *btns = lv_obj_create(body);
    lv_obj_remove_flag(btns, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(btns, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(btns, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(btns, 0, 0);
    lv_obj_set_style_pad_all(btns, 0, 0);
    lv_obj_set_flex_flow(btns, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(btns, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(btns, 10, 0);

    /* Inline error slot on left of footer row: zero extra height, zero jitter, zero scrollbar */
    s_edit_err = lv_label_create(btns);
    lv_obj_remove_flag(s_edit_err, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_grow(s_edit_err, 1);
    lv_obj_set_height(s_edit_err, LV_SIZE_CONTENT);
    lv_label_set_long_mode(s_edit_err, LV_LABEL_LONG_CLIP);
    lv_label_set_text(s_edit_err, "");
    lv_obj_set_style_text_font(s_edit_err, f->mono_sm, 0);
    lv_obj_set_style_text_color(s_edit_err, G3K_COL_DANGER, 0);

    g3k_ui_btn_outline(btns, "Cancel", on_edit_cancel_btn, NULL);
    g3k_ui_btn(btns, ok_lbl, G3K_COL_FOCUS_BG, on_edit_ok_btn, NULL);

    ui_shell_set_custom_input(edit_modal_key_cb, edit_modal_commit_cb, s_edit_scrim);

    const g3k_hint_t mhints[] = {
        { "Enter", ok_lbl },
        { "Esc",   "Cancel" },
    };
    ui_shell_set_hints(mhints, sizeof(mhints) / sizeof(mhints[0]));
}

/* ==================== ITEM ACTIVATION & ADJUSTMENT ==================== */
static void activate_item(int idx)
{
    switch (s_tab) {
    case SET_TAB_NETWORK: {
        int wifi_idx  = net_wifi_idx();
        int host_idx  = net_host_idx();
        int saved_b   = net_saved_base();
        int add_idx   = net_add_idx();
        int scan_idx  = net_scan_idx();
        int usb_idx   = net_usb_idx();
        if (idx == wifi_idx) {
            hal_audio_play(HAL_SFX_NAV);
            toggle_wifi();
        } else if (idx == host_idx) {
            open_edit_modal(EDIT_HOSTNAME);
        } else if (idx >= saved_b && idx < add_idx) {
            const g3k_wifi_cred_t *c = &s_wifi_saved[idx - saved_b];
            if (!c->ssid[0]) return;
            hal_audio_play(HAL_SFX_CONFIRM);
            hal_wifi_connect(c->ssid, c->password);
            render_panel();
        } else if (idx == add_idx) {
            open_edit_modal(EDIT_WIFI_ADD_SSID);
        } else if (idx == scan_idx) {
            hal_audio_play(HAL_SFX_CONFIRM);
            do_wifi_scan();
        } else if (idx > scan_idx && (size_t)(idx - scan_idx - 1) < s_wifi_ap_n) {
            const hal_wifi_ap_t *ap = &s_wifi_aps[idx - scan_idx - 1];
            if (!ap->ssid[0]) return;
            snprintf(s_pending_ssid, sizeof(s_pending_ssid), "%s", ap->ssid);
            if (ap->auth_open) {
                hal_audio_play(HAL_SFX_CONFIRM);
                hal_wifi_connect(ap->ssid, "");
                render_panel();
            } else {
                open_edit_modal(EDIT_WIFI_CONNECT_PASS);
            }
        } else if (s_last_usb_net.attached && idx == usb_idx) {
            hal_audio_play(HAL_SFX_CONFIRM);
            tusb_usbnet_reconnect();
            render_panel();
        }
        break;
    }
    case SET_TAB_DATETIME:
        if (idx == 0)      { hal_audio_play(HAL_SFX_NAV); toggle_ntp(); }
        else if (idx == 1) { hal_audio_play(HAL_SFX_NAV); toggle_24h(); }
        else if (idx == 2) { hal_audio_play(HAL_SFX_NAV); adjust_tz(1); }
        else if (idx == 3) { hal_audio_play(HAL_SFX_CONFIRM); hal_wifi_sync_ntp(); }
        else if (idx == 4) { open_edit_modal(EDIT_DT_DATE); }
        else if (idx == 5) { open_edit_modal(EDIT_DT_TIME); }
        break;
    case SET_TAB_DISPLAY:
        if (idx == 0)      { hal_audio_play(HAL_SFX_NAV); cycle_theme(); }
        else if (idx == 1) { hal_audio_play(HAL_SFX_NAV); cycle_font_size(); }
        else if (idx == 2) { hal_audio_play(HAL_SFX_NAV); step_brightness(); }
        else if (idx == 3) { hal_audio_play(HAL_SFX_NAV); adjust_power_timer(0, 1, true); }
        else if (idx == 4) { hal_audio_play(HAL_SFX_NAV); adjust_power_timer(1, 1, true); }
        else if (idx == 5) { hal_audio_play(HAL_SFX_NAV); adjust_power_timer(2, 1, true); }
        else if (idx == 6) { hal_audio_play(HAL_SFX_NAV); toggle_touch_enabled(); }
        break;
    case SET_TAB_SOUND:
        if (idx == 0)      { toggle_sound_enabled(); }
        else if (idx == 1) { step_sound_volume(); }
        else if (idx == 2) { hal_audio_play(HAL_SFX_CONFIRM); }
        break;
    case SET_TAB_USBC:
        if (idx == 0)      { hal_audio_play(HAL_SFX_NAV); toggle_usbc_mode(); }
        break;
    case SET_TAB_LANGUAGE:
        if (idx == 0)      { hal_audio_play(HAL_SFX_CONFIRM); toggle_ime_scheme(); }
        break;
    case SET_TAB_NEXTCLOUD:
        if (idx == 0)      { hal_audio_play(HAL_SFX_NAV); toggle_nc_auto_sync(); }
        else if (idx == 1) { open_edit_modal(EDIT_NC_URL); }
        else if (idx == 2) { open_edit_modal(EDIT_NC_USER); }
        else if (idx == 3) { open_edit_modal(EDIT_NC_PASS); }
        else if (idx == 4) { open_edit_modal(EDIT_NC_DIR); }
        else if (idx == 5) { hal_audio_play(HAL_SFX_CONFIRM); g3k_nextcloud_sync_async(); render_panel(); }
        break;
    case SET_TAB_BLUETOOTH: {
        int scan_idx = 1 + (int)s_bt_paired_n;
        if (idx == 0) {
            hal_audio_play(HAL_SFX_NAV);
            toggle_bluetooth();
        } else if (idx >= 1 && idx < scan_idx) {
            const bt_paired_item_t *p = &s_bt_paired[idx - 1];
            if (p->connected) {
                hal_audio_play(HAL_SFX_BACK);
                if (p->is_hid) hal_bt_hid_disconnect();
                else           hal_bt_disconnect();
            } else {
                hal_audio_play(HAL_SFX_CONFIRM);
                if (p->is_hid) hal_bt_hid_connect_addr(p->mac, p->addr_type, p->name);
                else           hal_bt_connect_addr(p->mac, p->addr_type, p->name);
            }
            render_panel();
        } else if (idx == scan_idx) {
            hal_audio_play(HAL_SFX_CONFIRM);
            start_bt_scan();
        } else if (idx > scan_idx && (size_t)(idx - scan_idx - 1) < s_bt_dev_n) {
            const hal_bt_device_t *dev = &s_bt_devs[idx - scan_idx - 1];
            if (!dev->has_hid) {
                char mac[24];
                snprintf(mac, sizeof(mac), "%02X:%02X:%02X:%02X:%02X:%02X",
                         dev->addr[5], dev->addr[4], dev->addr[3],
                         dev->addr[2], dev->addr[1], dev->addr[0]);
                g3k_state_lock();
                snprintf(g3k_state_get()->settings.serial_ble_mac,
                         sizeof(g3k_state_get()->settings.serial_ble_mac), "%s", mac);
                g3k_state_get()->settings.serial_ble_atype = dev->addr_type;
                snprintf(g3k_state_get()->settings.serial_ble_name,
                         sizeof(g3k_state_get()->settings.serial_ble_name), "%s", dev->name);
                g3k_state_unlock();
                g3k_state_save_settings();
            }
            hal_audio_play(HAL_SFX_CONFIRM);
            hal_bt_connect(dev);
            render_panel();
        }
        break;
    }
    case SET_TAB_ABOUT:
        if (idx == 0 || idx == 1) {
            if (s_about_armed != idx) {
                s_about_armed = idx;
                hal_audio_play(HAL_SFX_NAV);
                render_panel();
                return;
            }
            s_about_armed = -1;
            hal_audio_play(HAL_SFX_CONFIRM);
            if (idx == 0) {
                g3k_state_flush_sd();
                hal_system_restart(true);
            } else {
                hal_ota_enter_stub();
            }
        }
        break;
    default:
        break;
    }
}

static bool adjust_item(int delta)
{
    switch (s_tab) {
    case SET_TAB_NETWORK:
        if (s_idx == net_wifi_idx()) { hal_audio_play(HAL_SFX_NAV); toggle_wifi(); return true; }
        break;
    case SET_TAB_DATETIME:
        if (s_idx == 0) { hal_audio_play(HAL_SFX_NAV); toggle_ntp(); return true; }
        if (s_idx == 1) { hal_audio_play(HAL_SFX_NAV); toggle_24h(); return true; }
        if (s_idx == 2) { hal_audio_play(HAL_SFX_NAV); adjust_tz(delta); return true; }
        break;
    case SET_TAB_DISPLAY:
        if (s_idx == 0) { hal_audio_play(HAL_SFX_NAV); cycle_theme(); return true; }
        if (s_idx == 1) {
            g3k_state_lock();
            int cur = g3k_state_get()->settings.font_delta;
            g3k_state_unlock();
            int want = (delta > 0) ? 12 : 9;
            if ((want >= 12) != (cur >= 12)) { hal_audio_play(HAL_SFX_NAV); cycle_font_size(); }
            return true;
        }
        if (s_idx == 2) { hal_audio_play(HAL_SFX_NAV); adjust_brightness(delta * 10); return true; }
        if (s_idx == 3) { hal_audio_play(HAL_SFX_NAV); adjust_power_timer(0, delta, false); return true; }
        if (s_idx == 4) { hal_audio_play(HAL_SFX_NAV); adjust_power_timer(1, delta, false); return true; }
        if (s_idx == 5) { hal_audio_play(HAL_SFX_NAV); adjust_power_timer(2, delta, false); return true; }
        if (s_idx == 6) { hal_audio_play(HAL_SFX_NAV); toggle_touch_enabled(); return true; }
        break;
    case SET_TAB_SOUND:
        if (s_idx == 0) { toggle_sound_enabled(); return true; }
        if (s_idx == 1) { adjust_sound_volume(delta * 10); return true; }
        break;
    case SET_TAB_USBC:
        if (s_idx == 0) { hal_audio_play(HAL_SFX_NAV); toggle_usbc_mode(); return true; }
        break;
    case SET_TAB_LANGUAGE:
        if (s_idx == 0) { hal_audio_play(HAL_SFX_NAV); toggle_ime_scheme(); return true; }
        break;
    case SET_TAB_NEXTCLOUD:
        if (s_idx == 0) { hal_audio_play(HAL_SFX_NAV); toggle_nc_auto_sync(); return true; }
        break;
    case SET_TAB_BLUETOOTH:
        if (s_idx == 0) { hal_audio_play(HAL_SFX_NAV); toggle_bluetooth(); return true; }
        break;
    default:
        break;
    }
    return false;
}

static void on_row_click(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    if (s_focused) style_option(s_idx, false);
    s_idx = idx;
    if (!s_focused) {
        s_focused = true;
        if (s_on_focus_cb) s_on_focus_cb();
    }
    style_option(s_idx, true);
    app_settings_embed_update_hints();
    activate_item(idx);
}

/* ==================== RENDERING ==================== */
static void fmt_wifi_val(const g3k_wifi_state_t *w, char *out, size_t sz)
{
    if (hal_wifi_is_usb_paused()) snprintf(out, sz, "Paused (USB)");
    else if (w->connected)        snprintf(out, sz, "%s (%d dBm)", w->ip_str, (int)w->rssi);
    else                          snprintf(out, sz, "%s", w->enabled ? "On" : "Off");
}

static void fmt_bt_val(const g3k_bt_state_t *bt, char *out, size_t sz)
{
    if (bt->hid_connected && bt->peer_name[0]) {
        snprintf(out, sz, "%.12s + %.12s", bt->hid_name[0] ? bt->hid_name : "HID", bt->peer_name);
    } else if (bt->hid_connected) {
        if (bt->hid_battery >= 0) {
            snprintf(out, sz, "%.20s (%d%%)", bt->hid_name[0] ? bt->hid_name : "Remote", bt->hid_battery);
        } else {
            snprintf(out, sz, "%.28s", bt->hid_name[0] ? bt->hid_name : "Remote");
        }
    } else if (bt->connected && bt->peer_name[0]) {
        snprintf(out, sz, "%.28s", bt->peer_name);
    } else {
        snprintf(out, sz, "%s", bt->enabled ? "On" : "Off");
    }
}

static void fmt_time_val(bool use_24h, char *out, size_t sz)
{
    time_t now = 0; struct tm tm_now = {0};
    time(&now); localtime_r(&now, &tm_now);
    if (use_24h) {
        snprintf(out, sz, "%02d:%02d:%02d", tm_now.tm_hour, tm_now.tm_min, tm_now.tm_sec);
    } else {
        int h12 = tm_now.tm_hour % 12;
        if (h12 == 0) h12 = 12;
        snprintf(out, sz, "%02d:%02d:%02d %s", h12, tm_now.tm_min, tm_now.tm_sec,
                 tm_now.tm_hour >= 12 ? "PM" : "AM");
    }
}

static void fmt_sd_val(const g3k_sdcard_state_t *sd, char *out, size_t sz)
{
    if (sd->mounted && sd->total_mb > 0) {
        uint64_t used = sd->total_mb > sd->free_mb ? (sd->total_mb - sd->free_mb) : 0;
        int pct = (int)((used * 100) / sd->total_mb);
        snprintf(out, sz, "%llu / %llu MB (%d%%)",
                 (unsigned long long)used, (unsigned long long)sd->total_mb, pct);
    } else if (sd->mounted) {
        snprintf(out, sz, "Mounted");
    } else {
        snprintf(out, sz, "Offline");
    }
}

static void refresh_bt_lists(void)
{
    g3k_state_lock();
    g3k_bt_state_t bt = g3k_state_get()->bt;
    g3k_sys_settings_t ss = g3k_state_get()->settings;
    g3k_state_unlock();

    s_bt_paired_n = 0;
    if (ss.remote_ble_mac[0]) {
        bt_paired_item_t *p = &s_bt_paired[s_bt_paired_n++];
        memset(p, 0, sizeof(*p));
        snprintf(p->mac, sizeof(p->mac), "%s", ss.remote_ble_mac);
        const char *nm = (bt.hid_connected && bt.hid_name[0]) ? bt.hid_name : ss.remote_ble_name;
        snprintf(p->name, sizeof(p->name), "%s", nm[0] ? nm : ss.remote_ble_mac);
        p->addr_type = ss.remote_ble_atype;
        p->is_hid    = true;
        p->connected = bt.hid_connected;
        p->battery   = bt.hid_connected ? bt.hid_battery : -1;
    }
    if (ss.serial_ble_mac[0]) {
        bool dup = false;
        for (size_t i = 0; i < s_bt_paired_n; i++) {
            if (strcasecmp(s_bt_paired[i].mac, ss.serial_ble_mac) == 0) { dup = true; break; }
        }
        if (!dup && s_bt_paired_n < 4) {
            bt_paired_item_t *p = &s_bt_paired[s_bt_paired_n++];
            memset(p, 0, sizeof(*p));
            snprintf(p->mac, sizeof(p->mac), "%s", ss.serial_ble_mac);
            const char *nm = (bt.connected && bt.peer_name[0] &&
                              strcasecmp(bt.peer_addr, ss.serial_ble_mac) == 0)
                             ? bt.peer_name : ss.serial_ble_name;
            snprintf(p->name, sizeof(p->name), "%s", nm[0] ? nm : ss.serial_ble_mac);
            p->addr_type = ss.serial_ble_atype;
            p->is_hid    = false;
            p->connected = bt.connected && strcasecmp(bt.peer_addr, ss.serial_ble_mac) == 0;
            p->battery   = -1;
        }
    }

    /* Filter scanned devices to exclude already-paired MACs */
    hal_bt_device_t all[HAL_BT_MAX_DEVICES];
    size_t raw_n = hal_bt_get_devices(all, HAL_BT_MAX_DEVICES);
    s_bt_dev_n = 0;
    for (size_t i = 0; i < raw_n && s_bt_dev_n < HAL_BT_MAX_DEVICES; i++) {
        char mac[24];
        snprintf(mac, sizeof(mac), "%02X:%02X:%02X:%02X:%02X:%02X",
                 all[i].addr[5], all[i].addr[4], all[i].addr[3],
                 all[i].addr[2], all[i].addr[1], all[i].addr[0]);
        bool paired = false;
        for (size_t j = 0; j < s_bt_paired_n; j++) {
            if (strcasecmp(s_bt_paired[j].mac, mac) == 0) { paired = true; break; }
        }
        if (!paired) {
            s_bt_devs[s_bt_dev_n++] = all[i];
        }
    }
}

static void render_panel(void)
{
    if (!s_body) return;
    lv_obj_clean(s_body);
    memset(s_options, 0, sizeof(s_options));

    s_live_time_lbl = NULL;
    s_live_wifi_lbl = s_live_nc_lbl = s_live_nc_push_lbl = s_live_bt_lbl = NULL;
    s_live_mem_lbl  = s_live_sd_lbl  = s_live_bat_lbl = s_live_up_lbl = NULL;

    if (s_tab == SET_TAB_NETWORK) {
        g3k_state_lock();
        s_last_usb_net = g3k_state_get()->usb_net;
        s_wifi_saved_n = g3k_state_get()->wifi.saved_count;
        if (s_wifi_saved_n > G3K_MAX_SAVED_WIFI) s_wifi_saved_n = G3K_MAX_SAVED_WIFI;
        if (s_wifi_saved_n > 0) {
            memcpy(s_wifi_saved, g3k_state_get()->wifi.saved,
                   s_wifi_saved_n * sizeof(g3k_wifi_cred_t));
        }
        g3k_state_unlock();
        s_wifi_ap_n = hal_wifi_get_scan_results(s_wifi_aps, HAL_WIFI_MAX_APS);
    } else if (s_tab == SET_TAB_BLUETOOTH) {
        refresh_bt_lists();
    }

    int cnt = item_count(s_tab);
    if (s_idx >= cnt) s_idx = cnt > 0 ? cnt - 1 : 0;
    if (s_idx < 0) s_idx = 0;

    bool foc = s_focused;

    switch (s_tab) {
    case SET_TAB_NETWORK: {
        g3k_state_lock();
        g3k_wifi_state_t w = g3k_state_get()->wifi;
        g3k_usb_net_state_t u = g3k_state_get()->usb_net;
        char host[32];
        snprintf(host, sizeof(host), "%s",
                 g3k_state_get()->settings.hostname[0] ? g3k_state_get()->settings.hostname : "GADGET3000");
        g3k_state_unlock();

        s_last_usb_net    = u;
        s_last_wifi_conn  = w.connected;
        s_last_wifi_usb_p = hal_wifi_is_usb_paused();
        snprintf(s_last_wifi_ssid, sizeof(s_last_wifi_ssid), "%s", w.ssid);

        int wifi_idx = net_wifi_idx();
        int host_idx = net_host_idx();
        int saved_b  = net_saved_base();
        int add_idx  = net_add_idx();
        int scan_idx = net_scan_idx();
        int usb_idx  = net_usb_idx();

        char w_val[40];
        fmt_wifi_val(&w, w_val, sizeof(w_val));

        /* Top Wi-Fi power switch + Hostname */
        make_opt_row(s_body, "Wi-Fi", w_val, foc && s_idx == wifi_idx, on_row_click, (void *)(intptr_t)wifi_idx, &s_live_wifi_lbl);
        make_opt_row(s_body, "Hostname", host, foc && s_idx == host_idx, on_row_click, (void *)(intptr_t)host_idx, NULL);

        /* Section 1: SAVED */
        char shdr[32];
        if (s_wifi_saved_n > 0) snprintf(shdr, sizeof(shdr), "SAVED (%u)", (unsigned)s_wifi_saved_n);
        else                    snprintf(shdr, sizeof(shdr), "SAVED");
        make_sec_hdr(s_body, shdr);

        for (size_t i = 0; i < s_wifi_saved_n; i++) {
            const char *tag = "";
            if (w.connected && strcmp(w.ssid, s_wifi_saved[i].ssid) == 0) {
                tag = "Connected";
            }
            int ridx = saved_b + (int)i;
            make_opt_row(s_body, s_wifi_saved[i].ssid, tag,
                         foc && s_idx == ridx, on_row_click, (void *)(intptr_t)ridx, NULL);
        }

        make_opt_row(s_body, "+ Add Network", "",
                     foc && s_idx == add_idx, on_row_click, (void *)(intptr_t)add_idx, NULL);

        /* Section 2: NETWORKS (manual only — never auto-scans) */
        char nhdr[32];
        if (s_wifi_ap_n > 0) snprintf(nhdr, sizeof(nhdr), "NETWORKS (%u)", (unsigned)s_wifi_ap_n);
        else                 snprintf(nhdr, sizeof(nhdr), "NETWORKS");
        make_sec_hdr(s_body, nhdr);

        make_opt_row(s_body, "Scan", s_wifi_scanning ? "Scanning..." : "",
                     foc && s_idx == scan_idx, on_row_click, (void *)(intptr_t)scan_idx, NULL);

        for (size_t i = 0; i < s_wifi_ap_n; i++) {
            const char *nm = s_wifi_aps[i].ssid;
            bool is_conn  = w.connected && strcmp(w.ssid, nm) == 0;
            bool is_saved = false;
            for (size_t j = 0; j < s_wifi_saved_n; j++) {
                if (strcmp(s_wifi_saved[j].ssid, nm) == 0) { is_saved = true; break; }
            }
            char rssi[36];
            if (is_conn)                     snprintf(rssi, sizeof(rssi), "Connected  %d dBm", (int)s_wifi_aps[i].rssi);
            else if (is_saved)               snprintf(rssi, sizeof(rssi), "Saved  %d dBm", (int)s_wifi_aps[i].rssi);
            else if (s_wifi_aps[i].auth_open) snprintf(rssi, sizeof(rssi), "Open  %d dBm", (int)s_wifi_aps[i].rssi);
            else                             snprintf(rssi, sizeof(rssi), "%d dBm", (int)s_wifi_aps[i].rssi);

            int ridx = scan_idx + 1 + (int)i;
            make_opt_row(s_body, nm, rssi, foc && s_idx == ridx, on_row_click, (void *)(intptr_t)ridx, NULL);
        }

        /* Section 3: USB (iPhone usbmux+ipheth / USB CDC-ECM) */
        make_sec_hdr(s_body, "USB");
        if (!u.attached) {
            make_info_row(s_body, "Status", "Not connected", G3K_COL_TEXT_MUTED, NULL);
        } else {
            const char *kind_lbl = (u.kind == G3K_USB_NET_IPHONE) ? "iPhone USB" : "USB CDC-ECM";
            const char *st_txt   = u.status_msg[0] ? u.status_msg : (u.connected ? "Connected" : "Connecting...");
            make_opt_row(s_body, kind_lbl, st_txt, foc && s_idx == usb_idx, on_row_click, (void *)(intptr_t)usb_idx, NULL);
            if (u.ip_str[0])  make_info_row(s_body, "IPv4",    u.ip_str,  G3K_COL_TEXT,       NULL);
            if (u.gw_str[0])  make_info_row(s_body, "Gateway", u.gw_str,  G3K_COL_TEXT_MUTED, NULL);
            if (u.dns_str[0]) make_info_row(s_body, "DNS",     u.dns_str, G3K_COL_TEXT_MUTED, NULL);
            if (u.mac_str[0]) make_info_row(s_body, "MAC",     u.mac_str, G3K_COL_TEXT_MUTED, NULL);
            if (u.kind == G3K_USB_NET_IPHONE) {
                make_info_row(s_body, "Pairing", u.paired ? "Saved" : "Not paired", G3K_COL_TEXT_MUTED, NULL);
            }
        }
        break;
    }

    case SET_TAB_DATETIME: {
        g3k_state_lock();
        g3k_sys_settings_t ss = g3k_state_get()->settings;
        g3k_state_unlock();

        time_t now = 0; struct tm tm_now = {0};
        time(&now); localtime_r(&now, &tm_now);
        char dstr[40], tstr[40];
        snprintf(dstr, sizeof(dstr), "%04d-%02d-%02d", tm_now.tm_year + 1900, tm_now.tm_mon + 1, tm_now.tm_mday);
        fmt_time_val(ss.use_24h, tstr, sizeof(tstr));

        const char *tz_lbl = ss.timezone;
        for (size_t i = 0; i < TZ_COUNT; i++) {
            if (strcmp(ss.timezone, s_tz_values[i]) == 0) { tz_lbl = s_tz_labels[i]; break; }
        }

        make_opt_row(s_body, "NTP",      ss.ntp_enabled ? "On" : "Off", foc && s_idx == 0, on_row_click, (void *)0, NULL);
        make_opt_row(s_body, "24-Hour",  ss.use_24h ? "On" : "Off",     foc && s_idx == 1, on_row_click, (void *)1, NULL);
        make_opt_row(s_body, "Timezone", tz_lbl,                        foc && s_idx == 2, on_row_click, (void *)2, NULL);
        make_opt_row(s_body, "Sync Now", "",                            foc && s_idx == 3, on_row_click, (void *)3, NULL);
        make_opt_row(s_body, "Date",     dstr,                          foc && s_idx == 4, on_row_click, (void *)4, NULL);
        make_opt_row(s_body, "Time",     tstr,                          foc && s_idx == 5, on_row_click, (void *)5, &s_live_time_lbl);
        break;
    }

    case SET_TAB_DISPLAY: {
        g3k_state_lock();
        int      theme = g3k_state_get()->settings.theme;
        int      fdelta = g3k_state_get()->settings.font_delta;
        int      bright = g3k_state_get()->settings.brightness;
        bool     touch_en = g3k_state_get()->settings.touch_enabled;
        uint16_t dim_m  = g3k_state_get()->settings.dim_after_min;
        uint16_t slp_m  = g3k_state_get()->settings.sleep_after_min;
        uint16_t off_m  = g3k_state_get()->settings.poweroff_after_min;
        g3k_state_unlock();

        char br[16], dim_s[16], slp_s[16], off_s[16];
        snprintf(br, sizeof(br), "%d%%", bright);
        fmt_min_opt(dim_m, dim_s, sizeof(dim_s));
        fmt_min_opt(slp_m, slp_s, sizeof(slp_s));
        fmt_min_opt(off_m, off_s, sizeof(off_s));

        make_opt_row(s_body, "Theme",          theme == G3K_THEME_GRAY ? "Gray" : "Aqua", foc && s_idx == 0, on_row_click, (void *)0, NULL);
        make_opt_row(s_body, "Font Size",      fdelta >= 12 ? "Large" : "Normal",                   foc && s_idx == 1, on_row_click, (void *)1, NULL);
        make_opt_row(s_body, "Brightness",     br,                                                  foc && s_idx == 2, on_row_click, (void *)2, NULL);
        make_opt_row(s_body, "Dim After",      dim_s,                                               foc && s_idx == 3, on_row_click, (void *)3, NULL);
        make_opt_row(s_body, "Sleep After",    slp_s,                                               foc && s_idx == 4, on_row_click, (void *)4, NULL);
        make_opt_row(s_body, "Turn Off After", off_s,                                               foc && s_idx == 5, on_row_click, (void *)5, NULL);
        make_opt_row(s_body, "Touchscreen",    touch_en ? "On" : "Off",                             foc && s_idx == 6, on_row_click, (void *)6, NULL);
        break;
    }

    case SET_TAB_SOUND: {
        g3k_state_lock();
        bool sen = g3k_state_get()->settings.sound_enabled;
        int  svl = g3k_state_get()->settings.sound_volume;
        g3k_state_unlock();

        bool hp = hal_audio_headphones_connected();
        s_last_hp_state = hp;
        char vol[16];
        snprintf(vol, sizeof(vol), "%d%%", svl);

        make_opt_row(s_body, "UI Sound", sen ? "On" : "Off", foc && s_idx == 0, on_row_click, (void *)0, NULL);
        make_opt_row(s_body, "Volume",   vol,                foc && s_idx == 1, on_row_click, (void *)1, NULL);
        make_opt_row(s_body, "Test",     "",                 foc && s_idx == 2, on_row_click, (void *)2, NULL);
        make_info_row(s_body, "Output", hp ? "Headphones" : "Speaker", G3K_COL_TEXT_MUTED, NULL);
        break;
    }

    case SET_TAB_USBC: {
        g3k_state_lock();
        uint8_t umode = g3k_state_get()->settings.usbc_mode;
        g3k_peripherals_t periph = g3k_state_get()->periph;
        g3k_state_unlock();

        make_opt_row(s_body, "USB-C Mode",
                     umode == G3K_USBC_OTG_HOST ? "OTG Host" : "Serial/JTAG",
                     foc && s_idx == 0, on_row_click, (void *)0, NULL);

        int total = g3k_state_periph_total_count(&periph) + (periph.tab5_kbd_attached ? 1 : 0);
        if (total == 0) {
            make_info_row(s_body, "Peripherals", "None", G3K_COL_TEXT_MUTED, NULL);
        } else {
            char phdr[32], num[16];
            snprintf(phdr, sizeof(phdr), "PERIPHERALS (%d)", total);
            make_sec_hdr(s_body, phdr);
            if (periph.tab5_kbd_attached) { make_info_row(s_body, "Tab5 Keyboard", "1", G3K_COL_TEXT, NULL); }
            if (periph.keyboard_count) { snprintf(num, sizeof(num), "%u", (unsigned)periph.keyboard_count); make_info_row(s_body, "USB Keyboard",    num, G3K_COL_TEXT, NULL); }
            if (periph.scanner_count)  { snprintf(num, sizeof(num), "%u", (unsigned)periph.scanner_count);  make_info_row(s_body, "Barcode Scanner", num, G3K_COL_TEXT, NULL); }
            if (periph.mouse_count)    { snprintf(num, sizeof(num), "%u", (unsigned)periph.mouse_count);    make_info_row(s_body, "USB Mouse",       num, G3K_COL_TEXT, NULL); }
            if (periph.gamepad_count)  { snprintf(num, sizeof(num), "%u", (unsigned)periph.gamepad_count);  make_info_row(s_body, "Game Controller", num, G3K_COL_TEXT, NULL); }
            if (periph.serial_count)   { snprintf(num, sizeof(num), "%u", (unsigned)periph.serial_count);   make_info_row(s_body, "USB Serial",      num, G3K_COL_TEXT, NULL); }
            if (periph.uvc_count)      { snprintf(num, sizeof(num), "%u", (unsigned)periph.uvc_count);      make_info_row(s_body, "UVC Camera",      num, G3K_COL_TEXT, NULL); }
        }
        break;
    }

    case SET_TAB_LANGUAGE: {
        bool wb = (g3k_ime_get_cn_scheme() == G3K_IME_WB86);
        make_info_row(s_body, "Language",    "English",                         G3K_COL_TEXT_MUTED, NULL);
        make_opt_row(s_body,  "Chinese IME", wb ? "Wubi86 (五)" : "Pinyin (拼)", foc && s_idx == 0, on_row_click, (void *)0, NULL);
        break;
    }

    case SET_TAB_NEXTCLOUD: {
        g3k_state_lock();
        g3k_nextcloud_state_t nc = g3k_state_get()->nextcloud;
        g3k_state_unlock();

        char url_s[34], usr_s[28], pw_s[32], dir_s[28];
        fmt_short_val(nc.url,        url_s, sizeof(url_s), "-");
        fmt_short_val(nc.username,   usr_s, sizeof(usr_s), "-");
        snprintf(pw_s, sizeof(pw_s), "%s", nc.password[0] ? "••••••••" : "-");
        fmt_short_val(nc.remote_dir, dir_s, sizeof(dir_s), "/Gadget3000");

        const char *sync_msg = (nc.status != G3K_NC_IDLE && nc.status != G3K_NC_UNCONFIGURED)
                               ? nc.last_sync_msg : "";

        make_opt_row(s_body, "Auto Sync", nc.auto_sync ? "On" : "Off", foc && s_idx == 0, on_row_click, (void *)0, NULL);
        make_opt_row(s_body, "Server",    url_s,                       foc && s_idx == 1, on_row_click, (void *)1, NULL);
        make_opt_row(s_body, "Username",  usr_s,                       foc && s_idx == 2, on_row_click, (void *)2, NULL);
        make_opt_row(s_body, "Password",  pw_s,                        foc && s_idx == 3, on_row_click, (void *)3, NULL);
        make_opt_row(s_body, "Folder",    dir_s,                       foc && s_idx == 4, on_row_click, (void *)4, NULL);
        make_opt_row(s_body, "Sync Now",  sync_msg,                    foc && s_idx == 5, on_row_click, (void *)5, &s_live_nc_lbl);
        make_info_row(s_body, "Push Sync", g3k_nextcloud_push_status(), G3K_COL_TEXT_MUTED, &s_live_nc_push_lbl);
        break;
    }

    case SET_TAB_BLUETOOTH: {
        g3k_state_lock();
        g3k_bt_state_t bt = g3k_state_get()->bt;
        g3k_state_unlock();

        s_last_bt_conn = bt.connected;
        s_last_bt_hid  = bt.hid_connected;
        s_last_bt_bat  = bt.hid_battery;

        char bt_val[36];
        fmt_bt_val(&bt, bt_val, sizeof(bt_val));

        /* Top Bluetooth power switch */
        make_opt_row(s_body, "Bluetooth", bt_val, foc && s_idx == 0, on_row_click, (void *)0, &s_live_bt_lbl);

        /* Section 1: PAIRED */
        char phdr[32];
        if (s_bt_paired_n > 0) snprintf(phdr, sizeof(phdr), "PAIRED (%u)", (unsigned)s_bt_paired_n);
        else                   snprintf(phdr, sizeof(phdr), "PAIRED");
        make_sec_hdr(s_body, phdr);

        if (s_bt_paired_n == 0) {
            make_info_row(s_body, "Empty", "", G3K_COL_TEXT_DIM, NULL);
        } else {
            for (size_t i = 0; i < s_bt_paired_n; i++) {
                char label[56], st[32];
                const char *tag = s_bt_paired[i].is_hid ? " [HID]" : " [UART]";
                snprintf(label, sizeof(label), "%.40s%s", s_bt_paired[i].name, tag);
                if (s_bt_paired[i].connected) {
                    if (s_bt_paired[i].battery >= 0)
                        snprintf(st, sizeof(st), "Connected  %d%%", s_bt_paired[i].battery);
                    else
                        snprintf(st, sizeof(st), "Connected");
                } else {
                    st[0] = '\0';
                }
                int ridx = (int)(1 + i);
                make_opt_row(s_body, label, st, foc && s_idx == ridx, on_row_click, (void *)(intptr_t)ridx, NULL);
            }
        }

        /* Section 2: NEW DEVICES (manual scan only) */
        int scan_idx = 1 + (int)s_bt_paired_n;
        char dhdr[32];
        if (s_bt_dev_n > 0) snprintf(dhdr, sizeof(dhdr), "NEW DEVICES (%u)", (unsigned)s_bt_dev_n);
        else                snprintf(dhdr, sizeof(dhdr), "NEW DEVICES");
        make_sec_hdr(s_body, dhdr);

        make_opt_row(s_body, "Scan", bt.scanning ? "Scanning..." : "",
                     foc && s_idx == scan_idx, on_row_click, (void *)(intptr_t)scan_idx, NULL);

        for (size_t i = 0; i < s_bt_dev_n; i++) {
            char name[60], rssi[16];
            const char *tag = s_bt_devs[i].has_hid ? " [HID]" : (s_bt_devs[i].has_nus ? " [UART]" : "");
            if (s_bt_devs[i].name[0]) {
                snprintf(name, sizeof(name), "%.36s%s", s_bt_devs[i].name, tag);
            } else {
                snprintf(name, sizeof(name), "%02X:%02X:%02X:%02X:%02X:%02X%s",
                         s_bt_devs[i].addr[5], s_bt_devs[i].addr[4], s_bt_devs[i].addr[3],
                         s_bt_devs[i].addr[2], s_bt_devs[i].addr[1], s_bt_devs[i].addr[0], tag);
            }
            snprintf(rssi, sizeof(rssi), "%d dBm", (int)s_bt_devs[i].rssi);
            int ridx = scan_idx + 1 + (int)i;
            make_opt_row(s_body, name, rssi, foc && s_idx == ridx, on_row_click, (void *)(intptr_t)ridx, NULL);
        }
        break;
    }

    case SET_TAB_ABOUT: {
        hal_sdcard_refresh_stats();
        g3k_state_lock();
        g3k_battery_state_t bat_st = g3k_state_get()->battery;
        g3k_sdcard_state_t  sd_st  = g3k_state_get()->sdcard;
        g3k_state_unlock();

        char mem[64], sd_str[64], bat[64], up[32];
        snprintf(mem, sizeof(mem), "PSRAM %u KB / SRAM %u KB",
                 (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024),
                 (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024));
        fmt_sd_val(&sd_st, sd_str, sizeof(sd_str));
        if (bat_st.present) {
            snprintf(bat, sizeof(bat), "%.2f V (%d%%)%s",
                     bat_st.voltage_v, bat_st.percent, bat_st.charging ? " CHG" : "");
        } else {
            snprintf(bat, sizeof(bat), "USB");
        }
        uint64_t secs = (uint64_t)(esp_timer_get_time() / 1000000ULL);
        snprintf(up, sizeof(up), "%02llu:%02llu:%02llu",
                 (unsigned long long)(secs / 3600),
                 (unsigned long long)((secs / 60) % 60),
                 (unsigned long long)(secs % 60));

        make_info_row(s_body, "Version", esp_app_get_description()->version, G3K_COL_TEXT_MUTED, NULL);
        make_info_row(s_body, "SD Card", sd_str, G3K_COL_TEXT_MUTED, &s_live_sd_lbl);
        make_info_row(s_body, "Memory",  mem, G3K_COL_TEXT_MUTED, &s_live_mem_lbl);
        make_info_row(s_body, "Power",   bat, G3K_COL_TEXT_MUTED, &s_live_bat_lbl);
        make_info_row(s_body, "Uptime",  up,  G3K_COL_TEXT_MUTED, &s_live_up_lbl);
        make_sec_hdr(s_body, "SYSTEM");
        make_opt_row(s_body, "Reboot",       s_about_armed == 0 ? "Press Enter again" : "", foc && s_idx == 0, on_row_click, (void *)0, NULL);
        make_opt_row(s_body, "OTA Recovery", s_about_armed == 1 ? "Press Enter again" : "", foc && s_idx == 1, on_row_click, (void *)1, NULL);
        break;
    }
    default:
        break;
    }
}

/* ==================== LIVE POLL TIMER ==================== */
static void settings_poll_cb(lv_timer_t *t)
{
    (void)t;
    if (hal_power_get_state() == HAL_PWR_SLEEP) return;
    if (!s_body) return;
    lv_obj_t *par = lv_obj_get_parent(s_body);
    if (par && lv_obj_has_flag(par, LV_OBJ_FLAG_HIDDEN)) return;

    if (s_tab == SET_TAB_NETWORK) {
        g3k_state_lock();
        g3k_wifi_state_t w = g3k_state_get()->wifi;
        g3k_usb_net_state_t u = g3k_state_get()->usb_net;
        g3k_state_unlock();
        bool usb_p = hal_wifi_is_usb_paused();
        if (s_live_wifi_lbl) {
            char w_val[40];
            fmt_wifi_val(&w, w_val, sizeof(w_val));
            lv_label_set_text(s_live_wifi_lbl, w_val);
        }
        bool usb_changed = (memcmp(&u, &s_last_usb_net, sizeof(u)) != 0);
        if (s_wifi_scanning && !hal_wifi_is_scanning()) {
            s_wifi_scanning = false;
            render_panel();
        } else if (usb_changed || w.connected != s_last_wifi_conn ||
                   usb_p != s_last_wifi_usb_p || strcmp(w.ssid, s_last_wifi_ssid) != 0) {
            render_panel();
        }
    } else if (s_tab == SET_TAB_DATETIME && s_live_time_lbl) {
        g3k_state_lock();
        bool use_24h = g3k_state_get()->settings.use_24h;
        g3k_state_unlock();
        char tstr[40];
        fmt_time_val(use_24h, tstr, sizeof(tstr));
        lv_label_set_text(s_live_time_lbl, tstr);
    } else if (s_tab == SET_TAB_SOUND) {
        bool hp = hal_audio_headphones_connected();
        if (hp != s_last_hp_state) {
            s_last_hp_state = hp;
            render_panel();
        }
    } else if (s_tab == SET_TAB_NEXTCLOUD) {
        if (s_live_nc_lbl) {
            g3k_state_lock();
            g3k_nextcloud_state_t nc = g3k_state_get()->nextcloud;
            g3k_state_unlock();
            const char *sync_msg = (nc.status != G3K_NC_IDLE && nc.status != G3K_NC_UNCONFIGURED)
                                   ? nc.last_sync_msg : "";
            lv_label_set_text(s_live_nc_lbl, sync_msg);
        }
        if (s_live_nc_push_lbl) {
            lv_label_set_text(s_live_nc_push_lbl, g3k_nextcloud_push_status());
        }
    } else if (s_tab == SET_TAB_BLUETOOTH) {
        g3k_state_lock();
        g3k_bt_state_t bt = g3k_state_get()->bt;
        g3k_state_unlock();
        if (s_live_bt_lbl) {
            char bt_val[36];
            fmt_bt_val(&bt, bt_val, sizeof(bt_val));
            lv_label_set_text(s_live_bt_lbl, bt_val);
        }
        bool state_changed = (bt.connected != s_last_bt_conn ||
                              bt.hid_connected != s_last_bt_hid ||
                              bt.hid_battery != s_last_bt_bat);
        if (bt.scanning || s_bt_was_scanning) {
            size_t prev_n = s_bt_dev_n;
            refresh_bt_lists();
            if (s_bt_dev_n != prev_n || (!bt.scanning && s_bt_was_scanning) || state_changed) {
                render_panel();
            }
        } else if (state_changed) {
            render_panel();
        }
        s_bt_was_scanning = bt.scanning;
    } else if (s_tab == SET_TAB_ABOUT) {
        g3k_state_lock();
        g3k_battery_state_t bat_st = g3k_state_get()->battery;
        g3k_sdcard_state_t  sd_st  = g3k_state_get()->sdcard;
        g3k_state_unlock();
        if (sd_st.mounted && sd_st.total_mb == 0) {
            hal_sdcard_refresh_stats();
            g3k_state_lock();
            sd_st = g3k_state_get()->sdcard;
            g3k_state_unlock();
        }
        if (s_live_sd_lbl) {
            char sd_str[64];
            fmt_sd_val(&sd_st, sd_str, sizeof(sd_str));
            lv_label_set_text(s_live_sd_lbl, sd_str);
            lv_obj_set_style_text_color(s_live_sd_lbl, G3K_COL_TEXT_MUTED, 0);
        }
        if (s_live_mem_lbl) {
            char mem[64];
            snprintf(mem, sizeof(mem), "PSRAM %u KB / SRAM %u KB",
                     (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024),
                     (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024));
            lv_label_set_text(s_live_mem_lbl, mem);
        }
        if (s_live_bat_lbl) {
            char bat[64];
            if (bat_st.present) {
                snprintf(bat, sizeof(bat), "%.2f V (%d%%)%s",
                         bat_st.voltage_v, bat_st.percent, bat_st.charging ? " CHG" : "");
            } else {
                snprintf(bat, sizeof(bat), "USB");
            }
            lv_label_set_text(s_live_bat_lbl, bat);
        }
        if (s_live_up_lbl) {
            uint64_t secs = (uint64_t)(esp_timer_get_time() / 1000000ULL);
            char up[32];
            snprintf(up, sizeof(up), "%02llu:%02llu:%02llu",
                     (unsigned long long)(secs / 3600),
                     (unsigned long long)((secs / 60) % 60),
                     (unsigned long long)(secs % 60));
            lv_label_set_text(s_live_up_lbl, up);
        }
    }
}

/* ==================== PUBLIC EMBED API ==================== */
void app_settings_embed_create(lv_obj_t *parent, void (*on_focus_cb)(void), void (*on_leave_cb)(void))
{
    s_on_focus_cb = on_focus_cb;
    s_on_leave_cb = on_leave_cb;

    s_body = g3k_ui_pane(parent, G3K_COL_BG);
    lv_obj_set_size(s_body, LV_PCT(100), LV_PCT(100));
    lv_obj_set_flex_grow(s_body, 1);
    lv_obj_set_flex_flow(s_body, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_body, 0, 0);

    render_panel();
    s_poll_timer = lv_timer_create(settings_poll_cb, 1000, NULL);
}

void app_settings_embed_destroy(void)
{
    close_edit_modal();
    if (s_poll_timer) {
        lv_timer_delete(s_poll_timer);
        s_poll_timer = NULL;
    }
    s_body = NULL;
    s_live_time_lbl = NULL;
    s_live_wifi_lbl = s_live_nc_lbl = s_live_nc_push_lbl = s_live_bt_lbl = NULL;
    s_live_mem_lbl  = s_live_sd_lbl  = s_live_bat_lbl = s_live_up_lbl = NULL;
    s_on_focus_cb = NULL;
    s_on_leave_cb = NULL;
    s_wifi_scanning   = false;
    s_bt_was_scanning = false;
    if (!ui_shell_is_refreshing()) {
        s_focused = false;
    }
}

void app_settings_embed_set_tab(int tab_idx)
{
    if (tab_idx < 0 || tab_idx >= SET_TAB_COUNT) tab_idx = 0;
    if ((int)s_tab != tab_idx) {
        s_tab = (settings_tab_t)tab_idx;
        s_idx = 0;
    }
    s_about_armed = -1;
    render_panel();
    if (s_focused) app_settings_embed_update_hints();
}

void app_settings_embed_set_focused(bool focused)
{
    s_focused = focused;
    if (!focused) {
        close_edit_modal();
        if (s_about_armed >= 0) {
            s_about_armed = -1;
            render_panel();
        }
    }
    style_option(s_idx, focused);
    if (focused) app_settings_embed_update_hints();
}

bool app_settings_embed_is_focused(void) { return s_focused; }
bool app_settings_embed_has_modal(void)  { return s_edit_scrim != NULL; }

typedef enum { HINT_CONFIRM, HINT_TOGGLE, HINT_ADJUST, HINT_CONNECT, HINT_DISCONNECT } option_hint_t;

static option_hint_t option_hint(void)
{
    if (s_tab == SET_TAB_NETWORK && s_last_usb_net.attached && s_idx == net_usb_idx()) {
        return (s_last_usb_net.kind == G3K_USB_NET_IPHONE && s_last_usb_net.paired)
               ? HINT_CONNECT : HINT_CONFIRM;
    }
    if (s_tab == SET_TAB_NETWORK && s_idx >= net_saved_base() && s_idx < net_add_idx())
        return HINT_CONNECT;
    if (s_tab == SET_TAB_BLUETOOTH && s_idx >= 1 && s_idx <= (int)s_bt_paired_n)
        return s_bt_paired[s_idx - 1].connected ? HINT_DISCONNECT : HINT_CONNECT;
    if (item_is_toggle(s_tab, s_idx))     return HINT_TOGGLE;
    if (item_is_adjustable(s_tab, s_idx)) return HINT_ADJUST;
    return HINT_CONFIRM;
}

void app_settings_embed_update_hints(void)
{
    if (s_edit_scrim) return;
    option_hint_t hint = option_hint();
    bool multi = item_count(s_tab) > 1;
    g3k_hint_t h[5];
    size_t n = 0;
    if (multi) h[n++] = (g3k_hint_t){ "Up/Down", "Select" };
    if (hint == HINT_CONNECT || hint == HINT_DISCONNECT) {
        h[n++] = (g3k_hint_t){ "Enter", hint == HINT_DISCONNECT ? "Disconnect" : "Connect" };
        h[n++] = (g3k_hint_t){ "Del",   "Forget" };
    } else if (hint == HINT_TOGGLE) {
        h[n++] = (g3k_hint_t){ "Enter", "Toggle" };
    } else if (hint == HINT_ADJUST) {
        h[n++] = (g3k_hint_t){ "[/]",   "Adjust" };
        h[n++] = (g3k_hint_t){ "Enter", "Cycle" };
    } else {
        h[n++] = (g3k_hint_t){ "Enter", "Confirm" };
    }
    h[n++] = (g3k_hint_t){ "Left", "Back" };
    ui_shell_set_hints(h, n);
}

bool app_settings_embed_handle_key(uint32_t lv_key, uint8_t mod, uint8_t hid)
{
    (void)hid;
    if (s_edit_scrim) return true;
    if (!s_focused) return false;

    bool ctrl = (mod & (HAL_MOD_LCTRL | HAL_MOD_RCTRL)) != 0;
    bool alt  = (mod & (HAL_MOD_LALT  | HAL_MOD_RALT))  != 0;
    if (ctrl || alt) return false;

    if (lv_key == LV_KEY_LEFT || lv_key == LV_KEY_BACKSPACE || lv_key == LV_KEY_ESC) {
        hal_audio_play(HAL_SFX_BACK);
        s_focused = false;
        style_option(s_idx, false);
        if (s_on_leave_cb) s_on_leave_cb();
        return true;
    }

    if (lv_key == LV_KEY_DEL && s_tab == SET_TAB_NETWORK &&
        s_last_usb_net.attached && s_idx == net_usb_idx() &&
        s_last_usb_net.kind == G3K_USB_NET_IPHONE && s_last_usb_net.paired) {
        tusb_usbnet_forget_pairing();
        hal_audio_play(HAL_SFX_BACK);
        render_panel();
        app_settings_embed_update_hints();
        return true;
    }

    if (lv_key == LV_KEY_DEL && s_tab == SET_TAB_NETWORK &&
        s_idx >= net_saved_base() && s_idx < net_add_idx()) {
        char target[64];
        snprintf(target, sizeof(target), "%s", s_wifi_saved[s_idx - net_saved_base()].ssid);
        g3k_state_lock();
        bool was_active = (strcmp(g3k_state_get()->wifi.ssid, target) == 0);
        g3k_state_unlock();
        if (g3k_state_wifi_forget(target)) {
            g3k_state_save_wifi();
            if (was_active) hal_wifi_disconnect();
            hal_audio_play(HAL_SFX_BACK);
            render_panel();
            app_settings_embed_update_hints();
        }
        return true;
    }

    if (lv_key == LV_KEY_DEL && s_tab == SET_TAB_BLUETOOTH &&
        s_idx >= 1 && s_idx <= (int)s_bt_paired_n) {
        const bt_paired_item_t *p = &s_bt_paired[s_idx - 1];
        if (p->is_hid) {
            hal_bt_hid_unpair();
        } else {
            if (p->connected) hal_bt_disconnect();
            g3k_state_lock();
            g3k_state_get()->settings.serial_ble_mac[0]  = '\0';
            g3k_state_get()->settings.serial_ble_name[0] = '\0';
            g3k_state_get()->settings.serial_ble_atype   = 0;
            g3k_state_unlock();
            g3k_state_save_settings();
        }
        hal_audio_play(HAL_SFX_BACK);
        render_panel();
        app_settings_embed_update_hints();
        return true;
    }

    if (lv_key == '[' || lv_key == '-' || lv_key == '_') {
        if (adjust_item(-1)) return true;
    }
    if (lv_key == ']' || lv_key == '+' || lv_key == '=') {
        if (adjust_item(1)) return true;
    }

    int cnt = item_count(s_tab);
    if ((lv_key == LV_KEY_DOWN || lv_key == LV_KEY_UP) && cnt > 0) {
        hal_audio_play(HAL_SFX_NAV);
        if (cnt == 1) return true;
        option_hint_t previous = option_hint();
        if (s_tab == SET_TAB_ABOUT && s_about_armed >= 0) {
            s_about_armed = -1;
            s_idx = (s_idx + (lv_key == LV_KEY_DOWN ? 1 : cnt - 1)) % cnt;
            render_panel();
            if (previous != option_hint()) app_settings_embed_update_hints();
            return true;
        }
        style_option(s_idx, false);
        s_idx = (s_idx + (lv_key == LV_KEY_DOWN ? 1 : cnt - 1)) % cnt;
        style_option(s_idx, true);
        if (previous != option_hint()) app_settings_embed_update_hints();
        return true;
    }
    if (lv_key == LV_KEY_ENTER && cnt > 0) {
        activate_item(s_idx);
        return true;
    }

    return true;
}
