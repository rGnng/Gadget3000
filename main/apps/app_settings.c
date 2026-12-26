#include "apps/app_settings.h"
#include "ui/ui_shell.h"
#include "core/sys_state.h"
#include "core/sd_config.h"
#include "core/fonts.h"
#include "core/ime.h"
#include "core/theme.h"
#include "core/nextcloud.h"
#include "hal/hal_wifi.h"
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
#include <ctype.h>
#include <time.h>
#include "bsp/esp-bsp.h"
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
    SET_TAB_SDCARD,
    SET_TAB_NEXTCLOUD,
    SET_TAB_BLUETOOTH,
    SET_TAB_ABOUT,
    SET_TAB_COUNT,
} settings_tab_t;

static const char *s_tab_names[SET_TAB_COUNT] = {
    "Network",
    "Date & Time",
    "Display",
    "Sound",
    "USB & Periph.",
    "Language",
    "SD Card",
    "Nextcloud",
    "Bluetooth",
    "About",
};

static const char s_tab_keys[SET_TAB_COUNT] = {
    '1', '2', '3', '4', '5', '6', '7', '8', '9', '0'
};

typedef enum {
    EDIT_NONE = 0,
    EDIT_WIFI_SSID,
    EDIT_WIFI_PASS,
    EDIT_WIFI_CONNECT_PASS,
    EDIT_DT_DATE,
    EDIT_DT_TIME,
    EDIT_NC_URL,
    EDIT_NC_USER,
    EDIT_NC_PASS,
    EDIT_NC_DIR,
} set_edit_field_t;

/* Persistent navigation state across theme/font refresh */
static settings_tab_t s_active_tab = SET_TAB_NETWORK;
static int            s_next_tab   = -1;
static int            s_col        = 0; /* 0=Categories, 1=Settings, 2=Detail List */
static int            s_col1_idx   = 0;
static int            s_col2_idx   = 0;

void app_settings_set_next_tab(int tab_idx)
{
    s_next_tab = (tab_idx >= 0 && tab_idx < SET_TAB_COUNT) ? tab_idx : -1;
}

/* 3-column root containers */
static lv_obj_t   *s_col0_hdr     = NULL;
static lv_obj_t   *s_col0_list    = NULL;
static lv_obj_t   *s_col1_hdr     = NULL;
static lv_obj_t   *s_col1_hdr_l   = NULL;
static lv_obj_t   *s_col1_hdr_r   = NULL;
static lv_obj_t   *s_col1_list    = NULL;
static lv_obj_t   *s_col2_hdr     = NULL;
static lv_obj_t   *s_col2_hdr_l   = NULL;
static lv_obj_t   *s_col2_hdr_r   = NULL;
static lv_obj_t   *s_col2_body    = NULL;
static lv_timer_t *s_poll_timer   = NULL;

/* Live-updated widgets in Col 3 (updated in-place by poll timer) */
static lv_obj_t *s_live_clock_lbl = NULL;
static lv_obj_t *s_live_date_lbl  = NULL;
static lv_obj_t *s_live_wifi_lbl  = NULL;
static lv_obj_t *s_live_nc_lbl    = NULL;
static lv_obj_t *s_live_bt_lbl    = NULL;
static lv_obj_t *s_live_mem_lbl   = NULL;
static lv_obj_t *s_live_bat_lbl   = NULL;
static lv_obj_t *s_live_up_lbl    = NULL;

/* Caches for interactive Col 3 lists */
static hal_wifi_ap_t   s_wifi_aps[HAL_WIFI_MAX_APS];
static size_t          s_wifi_ap_n       = 0;
static bool            s_wifi_scanning   = false;
static hal_bt_device_t s_bt_devs[HAL_BT_MAX_DEVICES];
static size_t          s_bt_dev_n        = 0;
static bool            s_bt_was_scanning = false;
static bool            s_last_hp_state   = false;
static char            s_pending_ssid[64];

/* Centered modal text editor state */
static lv_obj_t        *s_edit_scrim = NULL;
static lv_obj_t        *s_edit_ta    = NULL;
static set_edit_field_t s_edit_field = EDIT_NONE;

/* Shared TZ table */
static const char *s_tz_labels[] = {
    "UTC", "CST (UTC+8)", "JST (UTC+9)", "EST (UTC-5)", "PST (UTC-8)", "CET (UTC+1)"
};
static const char *s_tz_values[] = {
    "UTC0", "CST-8", "JST-9", "EST5EDT", "PST8PDT", "CET-1CEST"
};
#define TZ_COUNT (sizeof(s_tz_values) / sizeof(s_tz_values[0]))

static void render_all(void);
static void render_col0(void);
static void render_col1(void);
static void render_col2(void);
static void update_col_headers(void);
static void update_hints(void);
static void open_edit_modal(set_edit_field_t field);
static void close_edit_modal(void);

/* ==================== COLUMN ITEM COUNTS ==================== */
static int col1_count(settings_tab_t tab)
{
    switch (tab) {
    case SET_TAB_NETWORK:   return 6; /* Wi-Fi, SSID, Password, Connect, Disconnect, Scan */
    case SET_TAB_DATETIME:  return 6; /* NTP, 24h, Timezone, Sync Now, Set Date, Set Time */
    case SET_TAB_DISPLAY:   return 3; /* Theme, Font Size, Brightness */
    case SET_TAB_SOUND:     return 3; /* UI Sound, Volume, Test Sound */
    case SET_TAB_USBC:      return 2; /* USB-C Mode, Reboot */
    case SET_TAB_LANGUAGE:  return 2; /* UI Language, Chinese IME */
    case SET_TAB_SDCARD:    return 2; /* Mount/Unmount, Reload Config */
    case SET_TAB_NEXTCLOUD: return 6; /* Server URL, Username, App Password, Remote Dir, Test, Sync */
    case SET_TAB_BLUETOOTH: return 3; /* Bluetooth, Scan BLE, Disconnect Peer */
    case SET_TAB_ABOUT:     return 2; /* Return to Tab5Launcher, Reboot */
    default:                return 0;
    }
}

static int col2_count(settings_tab_t tab)
{
    if (tab == SET_TAB_NETWORK)   return (int)s_wifi_ap_n;
    if (tab == SET_TAB_BLUETOOTH) return (int)s_bt_dev_n;
    return 0;
}

static bool col1_is_adjustable(settings_tab_t tab, int idx)
{
    switch (tab) {
    case SET_TAB_NETWORK:   return idx == 0;
    case SET_TAB_DATETIME:  return idx <= 2;
    case SET_TAB_DISPLAY:   return idx <= 2;
    case SET_TAB_SOUND:     return idx <= 1;
    case SET_TAB_USBC:      return idx == 0;
    case SET_TAB_LANGUAGE:  return idx == 1;
    case SET_TAB_BLUETOOTH: return idx == 0;
    default:                return false;
    }
}

/* ==================== UI HELPERS ==================== */
static lv_obj_t *make_col_hdr(lv_obj_t *parent, const char *left_text, const char *right_text,
                              lv_obj_t **out_left, lv_obj_t **out_right)
{
    const g3k_fonts_t *f = g3k_fonts_get();
    lv_obj_t *hdr = lv_obj_create(parent);
    lv_obj_remove_flag(hdr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(hdr, LV_PCT(100), 38);
    lv_obj_set_style_bg_color(hdr, G3K_COL_PANEL, 0);
    lv_obj_set_style_bg_opa(hdr, LV_OPA_COVER, 0);
    lv_obj_set_style_border_side(hdr, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_color(hdr, G3K_COL_BORDER, 0);
    lv_obj_set_style_border_width(hdr, 2, 0);
    lv_obj_set_style_radius(hdr, 0, 0);
    lv_obj_set_style_pad_hor(hdr, 14, 0);
    lv_obj_set_style_pad_ver(hdr, 0, 0);
    lv_obj_set_flex_flow(hdr, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(hdr, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    lv_obj_t *l = lv_label_create(hdr);
    lv_label_set_text(l, left_text ? left_text : "");
    lv_obj_set_style_text_font(l, f->mono_sm, 0);
    lv_obj_set_style_text_color(l, G3K_COL_TEXT_MUTED, 0);

    lv_obj_t *r = lv_label_create(hdr);
    lv_label_set_text(r, right_text ? right_text : "");
    lv_obj_set_style_text_font(r, f->mono_sm, 0);
    lv_obj_set_style_text_color(r, G3K_COL_TEXT_MUTED, 0);
    lv_label_set_long_mode(r, LV_LABEL_LONG_CLIP);

    if (out_left)  *out_left  = l;
    if (out_right) *out_right = r;
    return hdr;
}

static lv_obj_t *make_cat_row(lv_obj_t *parent, char key_ch, const char *title,
                              bool focused, bool selected, lv_event_cb_t cb, void *ud)
{
    const g3k_fonts_t *f = g3k_fonts_get();
    lv_obj_t *row = lv_button_create(parent);
    lv_obj_set_size(row, LV_PCT(100), 50);
    lv_obj_set_style_radius(row, 0, 0);
    lv_obj_set_style_shadow_width(row, 0, 0);
    lv_obj_set_style_border_side(row, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_color(row, G3K_COL_BORDER, 0);
    lv_obj_set_style_border_width(row, 1, 0);
    lv_obj_set_style_pad_hor(row, 12, 0);
    lv_obj_set_style_pad_ver(row, 0, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, 10, 0);

    lv_color_t bg   = focused ? G3K_COL_FOCUS_BG   : (selected ? G3K_COL_SEL_BG : G3K_COL_SURFACE);
    lv_color_t fg   = focused ? G3K_COL_FOCUS_FG   : G3K_COL_TEXT;
    lv_color_t kcol = focused ? G3K_COL_FOCUS_MUTED : G3K_COL_TEXT_MUTED;

    lv_obj_set_style_bg_color(row, bg, 0);
    lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(row, G3K_COL_SEL_BG, LV_STATE_PRESSED);

    char kstr[2] = { key_ch, '\0' };
    lv_obj_t *kl = lv_label_create(row);
    lv_label_set_text(kl, kstr);
    lv_obj_set_width(kl, 18);
    lv_obj_set_style_text_font(kl, f->mono_sm, 0);
    lv_obj_set_style_text_color(kl, kcol, 0);

    lv_obj_t *tl = lv_label_create(row);
    lv_label_set_text(tl, title ? title : "");
    lv_obj_set_flex_grow(tl, 1);
    lv_label_set_long_mode(tl, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_text_font(tl, f->ui_md, 0);
    lv_obj_set_style_text_color(tl, fg, 0);

    if (cb) lv_obj_add_event_cb(row, cb, LV_EVENT_CLICKED, ud);
    lv_group_t *g = hal_input_get_group();
    if (g) lv_group_remove_obj(row);
    return row;
}

static lv_obj_t *make_opt_row(lv_obj_t *parent, const char *key, const char *val,
                              bool focused, bool selected, lv_event_cb_t cb, void *ud)
{
    lv_obj_t *row = g3k_ui_menu_row(parent, key, val, focused, selected, 50, cb, ud);
    lv_group_t *g = hal_input_get_group();
    if (g) lv_group_remove_obj(row);
    if (focused) lv_obj_scroll_to_view(row, LV_ANIM_OFF);
    return row;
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

static lv_obj_t *make_detail_section(lv_obj_t *parent, const char *title)
{
    const g3k_fonts_t *f = g3k_fonts_get();
    lv_obj_t *box = lv_obj_create(parent);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(box, LV_PCT(100), 32);
    lv_obj_set_style_bg_color(box, G3K_COL_PANEL, 0);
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
    lv_obj_set_style_text_font(l, f->mono_sm, 0);
    lv_obj_set_style_text_color(l, G3K_COL_TEXT_MUTED, 0);
    return box;
}

static lv_obj_t *make_meter_bar(lv_obj_t *parent, int min_v, int max_v, int cur_v, lv_event_cb_t cb)
{
    lv_obj_t *wrap = g3k_ui_pane(parent, G3K_COL_SURFACE);
    lv_obj_remove_flag(wrap, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(wrap, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_pad_hor(wrap, 18, 0);
    lv_obj_set_style_pad_ver(wrap, 16, 0);
    lv_obj_set_style_border_side(wrap, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_color(wrap, G3K_COL_BORDER, 0);
    lv_obj_set_style_border_width(wrap, 1, 0);

    lv_obj_t *sl = lv_slider_create(wrap);
    lv_obj_set_width(sl, LV_PCT(100));
    lv_obj_set_height(sl, 10);
    lv_obj_set_style_radius(sl, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(sl, 0, LV_PART_INDICATOR);
    lv_obj_set_style_radius(sl, 0, LV_PART_KNOB);
    lv_obj_set_style_pad_all(sl, cb ? 4 : -10, LV_PART_KNOB);
    lv_obj_set_style_bg_color(sl, G3K_COL_SURFACE_ALT, LV_PART_MAIN);
    lv_obj_set_style_bg_color(sl, G3K_COL_FOCUS_BG, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(sl, G3K_COL_FOCUS_BG, LV_PART_KNOB);
    lv_slider_set_range(sl, min_v, max_v);
    lv_slider_set_value(sl, cur_v, LV_ANIM_OFF);
    if (cb) {
        lv_obj_add_event_cb(sl, cb, LV_EVENT_RELEASED, NULL);
    } else {
        lv_obj_remove_flag(sl, LV_OBJ_FLAG_CLICKABLE);
    }
    lv_group_t *g = hal_input_get_group();
    if (g) lv_group_remove_obj(sl);
    return sl;
}

static void fmt_short_val(const char *s, char *out, size_t sz, const char *empty_str)
{
    if (!s || !s[0]) {
        snprintf(out, sz, "%s", empty_str);
        return;
    }
    size_t n = strlen(s);
    if (n < sz) {
        snprintf(out, sz, "%s", s);
    } else {
        snprintf(out, sz, "%.*s...", (int)(sz - 4), s);
    }
}

/* ==================== SETTING MUTATORS ==================== */
static void toggle_wifi(void)
{
    g3k_state_lock();
    bool en = g3k_state_get()->wifi.enabled;
    g3k_state_unlock();
    hal_wifi_set_enabled(!en);
    render_col1();
    render_col2();
}

static void do_wifi_connect(void)
{
    char ssid[64], pass[64];
    g3k_state_lock();
    snprintf(ssid, sizeof(ssid), "%s", g3k_state_get()->wifi.ssid);
    snprintf(pass, sizeof(pass), "%s", g3k_state_get()->wifi.password);
    g3k_state_unlock();
    if (!ssid[0]) {
        hal_audio_play(HAL_SFX_ERROR);
        ui_shell_toast("Set SSID first");
        return;
    }
    hal_wifi_connect(ssid, pass);
    ui_shell_toast("Connecting...");
    render_col2();
}

static void do_wifi_scan(void)
{
    if (hal_wifi_scan_start() == ESP_OK) {
        s_wifi_scanning = true;
        ui_shell_toast("Scanning...");
        render_col2();
    } else {
        hal_audio_play(HAL_SFX_ERROR);
        ui_shell_toast("Wi-Fi off");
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
    render_col1();
    render_col2();
}

static void toggle_24h(void)
{
    g3k_state_lock();
    g3k_state_get()->settings.use_24h = !g3k_state_get()->settings.use_24h;
    g3k_state_unlock();
    g3k_state_save_settings();
    render_col1();
    render_col2();
}

static void adjust_tz(int delta)
{
    g3k_state_lock();
    int cur = 0;
    for (size_t i = 0; i < TZ_COUNT; i++) {
        if (strcmp(g3k_state_get()->settings.timezone, s_tz_values[i]) == 0) {
            cur = (int)i;
            break;
        }
    }
    int idx = (cur + delta + (int)TZ_COUNT) % (int)TZ_COUNT;
    strncpy(g3k_state_get()->settings.timezone, s_tz_values[idx], sizeof(g3k_state_get()->settings.timezone) - 1);
    g3k_state_unlock();
    hal_rtc_apply_timezone(s_tz_values[idx]);
    g3k_state_save_settings();
    render_col1();
    render_col2();
}

static void cycle_theme(void)
{
    g3k_theme_id_t next = (g3k_theme_get() == G3K_THEME_GRAY) ? G3K_THEME_AQUA : G3K_THEME_GRAY;
    g3k_state_lock();
    g3k_state_get()->settings.theme = (uint8_t)next;
    g3k_state_unlock();
    g3k_state_save_settings();
    g3k_theme_set(next);
    ui_shell_refresh_theme();
}

static void cycle_font_size(void)
{
    g3k_state_lock();
    int cur = g3k_state_get()->settings.font_delta;
    int next = (cur >= 9) ? 6 : 9;
    g3k_state_get()->settings.font_delta = next;
    g3k_state_unlock();
    g3k_state_save_settings();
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
    bsp_display_brightness_set(br);
    g3k_state_save_settings();
    render_col1();
    render_col2();
}

static void adjust_brightness(int delta)
{
    g3k_state_lock();
    int br = g3k_state_get()->settings.brightness;
    g3k_state_unlock();
    set_brightness_val(br + delta);
}

static void step_brightness(void)
{
    g3k_state_lock();
    int br = g3k_state_get()->settings.brightness;
    g3k_state_unlock();
    set_brightness_val(br >= 100 ? 20 : br + 10);
}

static void on_brightness_slider(lv_event_t *e)
{
    int br = (int)lv_slider_get_value(lv_event_get_target(e));
    set_brightness_val(br);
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
    render_col1();
    render_col2();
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
    render_col1();
    render_col2();
}

static void adjust_sound_volume(int delta)
{
    g3k_state_lock();
    int vol = g3k_state_get()->settings.sound_volume;
    g3k_state_unlock();
    set_sound_volume(vol + delta);
}

static void on_sound_vol_slider(lv_event_t *e)
{
    int vol = (int)lv_slider_get_value(lv_event_get_target(e));
    set_sound_volume(vol);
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
    render_col1();
    render_col2();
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
    render_col1();
    render_col2();
}

static void reload_sd_config(void)
{
    if (!hal_sdcard_is_mounted()) { ui_shell_toast("No SD card"); return; }
    if (g3k_state_load_sd() != ESP_OK) { ui_shell_toast("Load failed"); return; }

    g3k_state_lock();
    g3k_sys_settings_t st = g3k_state_get()->settings;
    g3k_state_unlock();

    bsp_display_brightness_set(st.brightness);
    hal_rtc_apply_timezone(st.timezone);
    hal_audio_apply_settings(st.sound_enabled, st.sound_volume);
    g3k_ime_set_cn_scheme(st.ime_scheme == 1 ? G3K_IME_WB86 : G3K_IME_PY);
    g3k_fonts_set_delta(st.font_delta);
    g3k_theme_set((g3k_theme_id_t)st.theme);
    ui_shell_refresh_fonts();
    ui_shell_toast("Config reloaded");
}

static void toggle_sd_mount(void)
{
    if (hal_sdcard_is_mounted()) {
        hal_sdcard_unmount();
        ui_shell_toast("Unmounted");
    } else {
        if (hal_sdcard_mount() == ESP_OK) {
            g3k_state_load_sd();
            ui_shell_toast("Mounted");
        } else {
            ui_shell_toast("Mount failed");
        }
    }
    render_col1();
    render_col2();
}

static void toggle_bluetooth(void)
{
    g3k_state_lock();
    bool en = g3k_state_get()->bt.enabled;
    g3k_state_unlock();
    hal_bt_set_enabled(!en);
    render_col1();
    render_col2();
}

static void start_bt_scan(void)
{
    if (!hal_bt_is_enabled()) hal_bt_set_enabled(true);
    if (hal_bt_scan_start() == ESP_OK) {
        s_bt_was_scanning = true;
        ui_shell_toast("Scanning BLE...");
        render_col1();
        render_col2();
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
    }
    s_edit_field = EDIT_NONE;
    update_hints();
}

static void confirm_edit_modal(void)
{
    if (!s_edit_ta) { close_edit_modal(); return; }
    char val[160] = {0};
    snprintf(val, sizeof(val), "%s", lv_textarea_get_text(s_edit_ta));

    set_edit_field_t field = s_edit_field;
    close_edit_modal();

    switch (field) {
    case EDIT_WIFI_SSID:
        g3k_state_lock();
        snprintf(g3k_state_get()->wifi.ssid, sizeof(g3k_state_get()->wifi.ssid), "%s", val);
        g3k_state_unlock();
        g3k_state_save_wifi();
        hal_audio_play(HAL_SFX_CONFIRM);
        ui_shell_toast("SSID saved");
        break;
    case EDIT_WIFI_PASS:
        g3k_state_lock();
        snprintf(g3k_state_get()->wifi.password, sizeof(g3k_state_get()->wifi.password), "%s", val);
        g3k_state_unlock();
        g3k_state_save_wifi();
        hal_audio_play(HAL_SFX_CONFIRM);
        ui_shell_toast("Password saved");
        break;
    case EDIT_WIFI_CONNECT_PASS:
        g3k_state_lock();
        snprintf(g3k_state_get()->wifi.ssid, sizeof(g3k_state_get()->wifi.ssid), "%s", s_pending_ssid);
        snprintf(g3k_state_get()->wifi.password, sizeof(g3k_state_get()->wifi.password), "%s", val);
        g3k_state_unlock();
        g3k_state_save_wifi();
        hal_audio_play(HAL_SFX_CONFIRM);
        hal_wifi_connect(s_pending_ssid, val);
        ui_shell_toast("Connecting...");
        break;
    case EDIT_DT_DATE: {
        int y = 0, mo = 0, d = 0;
        if (sscanf(val, "%d-%d-%d", &y, &mo, &d) == 3 &&
            y >= 2000 && y <= 2099 && mo >= 1 && mo <= 12 && d >= 1 && d <= 31) {
            time_t now = 0; struct tm t = {0};
            time(&now); localtime_r(&now, &t);
            t.tm_year = y - 1900;
            t.tm_mon  = mo - 1;
            t.tm_mday = d;
            hal_rtc_write(&t);
            hal_audio_play(HAL_SFX_CONFIRM);
            ui_shell_toast("Date saved");
        } else {
            hal_audio_play(HAL_SFX_ERROR);
            ui_shell_toast("Format: YYYY-MM-DD");
        }
        break;
    }
    case EDIT_DT_TIME: {
        int hh = 0, mm = 0;
        if (sscanf(val, "%d:%d", &hh, &mm) == 2 &&
            hh >= 0 && hh <= 23 && mm >= 0 && mm <= 59) {
            time_t now = 0; struct tm t = {0};
            time(&now); localtime_r(&now, &t);
            t.tm_hour = hh;
            t.tm_min  = mm;
            t.tm_sec  = 0;
            hal_rtc_write(&t);
            hal_audio_play(HAL_SFX_CONFIRM);
            ui_shell_toast("Time saved");
        } else {
            hal_audio_play(HAL_SFX_ERROR);
            ui_shell_toast("Format: HH:MM");
        }
        break;
    }
    case EDIT_NC_URL:
        g3k_state_lock();
        snprintf(g3k_state_get()->nextcloud.url, sizeof(g3k_state_get()->nextcloud.url), "%s", val);
        if (val[0] && g3k_state_get()->nextcloud.status == G3K_NC_UNCONFIGURED) {
            g3k_state_get()->nextcloud.status = G3K_NC_IDLE;
        }
        g3k_state_unlock();
        g3k_state_save_nextcloud();
        hal_audio_play(HAL_SFX_CONFIRM);
        ui_shell_toast("URL saved");
        break;
    case EDIT_NC_USER:
        g3k_state_lock();
        snprintf(g3k_state_get()->nextcloud.username, sizeof(g3k_state_get()->nextcloud.username), "%s", val);
        g3k_state_unlock();
        g3k_state_save_nextcloud();
        hal_audio_play(HAL_SFX_CONFIRM);
        ui_shell_toast("Username saved");
        break;
    case EDIT_NC_PASS:
        g3k_state_lock();
        snprintf(g3k_state_get()->nextcloud.password, sizeof(g3k_state_get()->nextcloud.password), "%s", val);
        g3k_state_unlock();
        g3k_state_save_nextcloud();
        hal_audio_play(HAL_SFX_CONFIRM);
        ui_shell_toast("Password saved");
        break;
    case EDIT_NC_DIR:
        g3k_state_lock();
        snprintf(g3k_state_get()->nextcloud.remote_dir, sizeof(g3k_state_get()->nextcloud.remote_dir), "%s", val);
        g3k_state_unlock();
        g3k_state_save_nextcloud();
        hal_audio_play(HAL_SFX_CONFIRM);
        ui_shell_toast("Folder saved");
        break;
    default:
        break;
    }

    render_col1();
    render_col2();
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
    if (lv_key == LV_KEY_BACKSPACE) { lv_textarea_delete_char(s_edit_ta); return true; }
    if (lv_key == LV_KEY_DEL)       { lv_textarea_delete_char_forward(s_edit_ta); return true; }
    if (lv_key == LV_KEY_LEFT)      { lv_textarea_cursor_left(s_edit_ta); return true; }
    if (lv_key == LV_KEY_RIGHT)     { lv_textarea_cursor_right(s_edit_ta); return true; }
    if (lv_key == LV_KEY_HOME)      { lv_textarea_set_cursor_pos(s_edit_ta, 0); return true; }
    if (lv_key == LV_KEY_END)       { lv_textarea_set_cursor_pos(s_edit_ta, LV_TEXTAREA_CURSOR_LAST); return true; }
    if (ctrl && (lv_key == 'u' || lv_key == 'U' || lv_key == 0x15)) {
        lv_textarea_set_text(s_edit_ta, "");
        return true;
    }
    if (!ctrl && !alt && !gui && lv_key >= 0x20 && lv_key < 0x7F) {
        lv_textarea_add_char(s_edit_ta, lv_key);
        return true;
    }
    return true;
}

static void edit_modal_commit_cb(const char *utf8, void *ctx)
{
    (void)ctx;
    if (s_edit_ta && utf8 && utf8[0]) lv_textarea_add_text(s_edit_ta, utf8);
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
    switch (field) {
    case EDIT_WIFI_SSID:
        snprintf(title, sizeof(title), "WI-FI SSID");
        ph = "Network name";
        snprintf(init_val, sizeof(init_val), "%s", st->wifi.ssid);
        break;
    case EDIT_WIFI_PASS:
        snprintf(title, sizeof(title), "WI-FI PASSWORD");
        ph = "Password";
        is_pw = true;
        snprintf(init_val, sizeof(init_val), "%s", st->wifi.password);
        break;
    case EDIT_WIFI_CONNECT_PASS:
        snprintf(title, sizeof(title), "CONNECT: %.40s", s_pending_ssid);
        ph = "Enter Wi-Fi password";
        is_pw = true;
        if (strcmp(st->wifi.ssid, s_pending_ssid) == 0) {
            snprintf(init_val, sizeof(init_val), "%s", st->wifi.password);
        }
        break;
    case EDIT_DT_DATE: {
        snprintf(title, sizeof(title), "SET DATE (YYYY-MM-DD)");
        ph = "2026-12-26";
        time_t now = 0; struct tm tm_now = {0};
        time(&now); localtime_r(&now, &tm_now);
        snprintf(init_val, sizeof(init_val), "%04d-%02d-%02d",
                 tm_now.tm_year + 1900, tm_now.tm_mon + 1, tm_now.tm_mday);
        break;
    }
    case EDIT_DT_TIME: {
        snprintf(title, sizeof(title), "SET TIME (HH:MM)");
        ph = "12:00";
        time_t now = 0; struct tm tm_now = {0};
        time(&now); localtime_r(&now, &tm_now);
        snprintf(init_val, sizeof(init_val), "%02d:%02d", tm_now.tm_hour, tm_now.tm_min);
        break;
    }
    case EDIT_NC_URL:
        snprintf(title, sizeof(title), "NEXTCLOUD SERVER URL");
        ph = "https://cloud.example.com";
        snprintf(init_val, sizeof(init_val), "%s", st->nextcloud.url);
        break;
    case EDIT_NC_USER:
        snprintf(title, sizeof(title), "NEXTCLOUD USERNAME");
        ph = "Username";
        snprintf(init_val, sizeof(init_val), "%s", st->nextcloud.username);
        break;
    case EDIT_NC_PASS:
        snprintf(title, sizeof(title), "NEXTCLOUD APP PASSWORD");
        ph = "App password";
        is_pw = true;
        snprintf(init_val, sizeof(init_val), "%s", st->nextcloud.password);
        break;
    case EDIT_NC_DIR:
        snprintf(title, sizeof(title), "NEXTCLOUD REMOTE FOLDER");
        ph = "/Gadget3000";
        snprintf(init_val, sizeof(init_val), "%s", st->nextcloud.remote_dir);
        break;
    default:
        break;
    }
    g3k_state_unlock();

    const g3k_fonts_t *f = g3k_fonts_get();

    s_edit_scrim = lv_obj_create(lv_layer_top());
    lv_obj_set_size(s_edit_scrim, G3K_SCREEN_W, G3K_SCREEN_H);
    lv_obj_align(s_edit_scrim, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_remove_flag(s_edit_scrim, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(s_edit_scrim, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_edit_scrim, LV_OPA_60, 0);
    lv_obj_set_style_border_width(s_edit_scrim, 0, 0);
    lv_obj_set_style_radius(s_edit_scrim, 0, 0);
    lv_obj_set_style_pad_all(s_edit_scrim, 0, 0);
    lv_obj_add_event_cb(s_edit_scrim, on_edit_scrim_click, LV_EVENT_CLICKED, NULL);

    lv_obj_t *dlg = lv_obj_create(s_edit_scrim);
    lv_obj_set_size(dlg, 620, LV_SIZE_CONTENT);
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

    g3k_ui_pane_hdr(dlg, title, "Ctrl+U Clear", NULL);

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

    g3k_ui_btn_outline(btns, "Cancel (Esc)", on_edit_cancel_btn, NULL);
    g3k_ui_btn(btns, "Save (Enter)", G3K_COL_FOCUS_BG, on_edit_ok_btn, NULL);

    ui_shell_set_custom_input(edit_modal_key_cb, edit_modal_commit_cb, s_edit_scrim);

    const g3k_hint_t mhints[] = {
        { "Enter", "Save" },
        { "Esc",   "Cancel" },
    };
    ui_shell_set_hints(mhints, sizeof(mhints) / sizeof(mhints[0]));
}

/* ==================== COLUMN ACTIONS ==================== */
static void activate_col1_item(int idx)
{
    switch (s_active_tab) {
    case SET_TAB_NETWORK:
        if (idx == 0)      { hal_audio_play(HAL_SFX_NAV); toggle_wifi(); }
        else if (idx == 1) { open_edit_modal(EDIT_WIFI_SSID); }
        else if (idx == 2) { open_edit_modal(EDIT_WIFI_PASS); }
        else if (idx == 3) { hal_audio_play(HAL_SFX_CONFIRM); do_wifi_connect(); }
        else if (idx == 4) { hal_audio_play(HAL_SFX_BACK); hal_wifi_disconnect(); ui_shell_toast("Disconnected"); render_col2(); }
        else if (idx == 5) { hal_audio_play(HAL_SFX_CONFIRM); do_wifi_scan(); }
        break;
    case SET_TAB_DATETIME:
        if (idx == 0)      { hal_audio_play(HAL_SFX_NAV); toggle_ntp(); }
        else if (idx == 1) { hal_audio_play(HAL_SFX_NAV); toggle_24h(); }
        else if (idx == 2) { hal_audio_play(HAL_SFX_NAV); adjust_tz(1); }
        else if (idx == 3) { hal_audio_play(HAL_SFX_CONFIRM); hal_wifi_sync_ntp(); ui_shell_toast("NTP Sync"); }
        else if (idx == 4) { open_edit_modal(EDIT_DT_DATE); }
        else if (idx == 5) { open_edit_modal(EDIT_DT_TIME); }
        break;
    case SET_TAB_DISPLAY:
        if (idx == 0)      { hal_audio_play(HAL_SFX_NAV); cycle_theme(); }
        else if (idx == 1) { hal_audio_play(HAL_SFX_NAV); cycle_font_size(); }
        else if (idx == 2) { hal_audio_play(HAL_SFX_NAV); step_brightness(); }
        break;
    case SET_TAB_SOUND:
        if (idx == 0)      { toggle_sound_enabled(); }
        else if (idx == 1) { adjust_sound_volume(10); }
        else if (idx == 2) { hal_audio_play(HAL_SFX_CONFIRM); }
        break;
    case SET_TAB_USBC:
        if (idx == 0)      { hal_audio_play(HAL_SFX_NAV); toggle_usbc_mode(); }
        else if (idx == 1) { hal_audio_play(HAL_SFX_CONFIRM); esp_restart(); }
        break;
    case SET_TAB_LANGUAGE:
        if (idx == 1)      { hal_audio_play(HAL_SFX_CONFIRM); toggle_ime_scheme(); }
        break;
    case SET_TAB_SDCARD:
        if (idx == 0)      { hal_audio_play(HAL_SFX_CONFIRM); toggle_sd_mount(); }
        else if (idx == 1) { hal_audio_play(HAL_SFX_CONFIRM); reload_sd_config(); }
        break;
    case SET_TAB_NEXTCLOUD:
        if (idx == 0)      { open_edit_modal(EDIT_NC_URL); }
        else if (idx == 1) { open_edit_modal(EDIT_NC_USER); }
        else if (idx == 2) { open_edit_modal(EDIT_NC_PASS); }
        else if (idx == 3) { open_edit_modal(EDIT_NC_DIR); }
        else if (idx == 4) { hal_audio_play(HAL_SFX_CONFIRM); g3k_nextcloud_test_async(); ui_shell_toast("Testing..."); render_col2(); }
        else if (idx == 5) { hal_audio_play(HAL_SFX_CONFIRM); g3k_nextcloud_sync_async(); ui_shell_toast("Syncing..."); render_col2(); }
        break;
    case SET_TAB_BLUETOOTH:
        if (idx == 0)      { hal_audio_play(HAL_SFX_NAV); toggle_bluetooth(); }
        else if (idx == 1) { hal_audio_play(HAL_SFX_CONFIRM); start_bt_scan(); }
        else if (idx == 2) { hal_audio_play(HAL_SFX_BACK); hal_bt_disconnect(); ui_shell_toast("Disconnected"); render_col1(); render_col2(); }
        break;
    case SET_TAB_ABOUT:
        if (idx == 0)      { hal_audio_play(HAL_SFX_CONFIRM); hal_launcher_return(); }
        else if (idx == 1) { hal_audio_play(HAL_SFX_CONFIRM); esp_restart(); }
        break;
    default:
        break;
    }
}

static void activate_col2_item(int idx)
{
    if (s_active_tab == SET_TAB_NETWORK) {
        if (idx < 0 || (size_t)idx >= s_wifi_ap_n) return;
        const hal_wifi_ap_t *ap = &s_wifi_aps[idx];
        if (!ap->ssid[0]) return;
        snprintf(s_pending_ssid, sizeof(s_pending_ssid), "%s", ap->ssid);
        if (ap->auth_open) {
            g3k_state_lock();
            snprintf(g3k_state_get()->wifi.ssid, sizeof(g3k_state_get()->wifi.ssid), "%s", ap->ssid);
            g3k_state_get()->wifi.password[0] = '\0';
            g3k_state_unlock();
            g3k_state_save_wifi();
            hal_audio_play(HAL_SFX_CONFIRM);
            hal_wifi_connect(ap->ssid, "");
            ui_shell_toast("Connecting...");
            render_col1();
            render_col2();
        } else {
            open_edit_modal(EDIT_WIFI_CONNECT_PASS);
        }
    } else if (s_active_tab == SET_TAB_BLUETOOTH) {
        if (idx < 0 || (size_t)idx >= s_bt_dev_n) return;
        hal_audio_play(HAL_SFX_CONFIRM);
        hal_bt_connect(&s_bt_devs[idx]);
        ui_shell_toast("Connecting BLE...");
        render_col1();
        render_col2();
    }
}

static bool adjust_col1_item(int delta)
{
    if (s_col != 1) return false;
    switch (s_active_tab) {
    case SET_TAB_NETWORK:
        if (s_col1_idx == 0) { hal_audio_play(HAL_SFX_NAV); toggle_wifi(); return true; }
        break;
    case SET_TAB_DATETIME:
        if (s_col1_idx == 0) { hal_audio_play(HAL_SFX_NAV); toggle_ntp(); return true; }
        if (s_col1_idx == 1) { hal_audio_play(HAL_SFX_NAV); toggle_24h(); return true; }
        if (s_col1_idx == 2) { hal_audio_play(HAL_SFX_NAV); adjust_tz(delta); return true; }
        break;
    case SET_TAB_DISPLAY:
        if (s_col1_idx == 0) { hal_audio_play(HAL_SFX_NAV); cycle_theme(); return true; }
        if (s_col1_idx == 1) {
            g3k_state_lock();
            int cur = g3k_state_get()->settings.font_delta;
            g3k_state_unlock();
            int want = (delta > 0) ? 9 : 6;
            if ((want >= 9) != (cur >= 9)) { hal_audio_play(HAL_SFX_NAV); cycle_font_size(); }
            return true;
        }
        if (s_col1_idx == 2) { hal_audio_play(HAL_SFX_NAV); adjust_brightness(delta * 10); return true; }
        break;
    case SET_TAB_SOUND:
        if (s_col1_idx == 0) { toggle_sound_enabled(); return true; }
        if (s_col1_idx == 1) { adjust_sound_volume(delta * 10); return true; }
        break;
    case SET_TAB_USBC:
        if (s_col1_idx == 0) { hal_audio_play(HAL_SFX_NAV); toggle_usbc_mode(); return true; }
        break;
    case SET_TAB_LANGUAGE:
        if (s_col1_idx == 1) { hal_audio_play(HAL_SFX_NAV); toggle_ime_scheme(); return true; }
        break;
    case SET_TAB_BLUETOOTH:
        if (s_col1_idx == 0) { hal_audio_play(HAL_SFX_NAV); toggle_bluetooth(); return true; }
        break;
    default:
        break;
    }
    return false;
}

/* ==================== CLICK HANDLERS ==================== */
static void on_col0_click(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    if (idx < 0 || idx >= SET_TAB_COUNT) return;
    hal_audio_play(HAL_SFX_NAV);
    s_active_tab = (settings_tab_t)idx;
    s_col        = 1;
    s_col1_idx   = 0;
    s_col2_idx   = 0;
    render_all();
}

static void on_col1_click(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    s_col      = 1;
    s_col1_idx = idx;
    render_col0();
    render_col1();
    update_col_headers();
    update_hints();
    activate_col1_item(idx);
}

static void on_col2_click(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    s_col      = 2;
    s_col2_idx = idx;
    render_col0();
    render_col1();
    render_col2();
    update_col_headers();
    update_hints();
    activate_col2_item(idx);
}

/* ==================== RENDERING: COLUMN 0 ==================== */
static void render_col0(void)
{
    if (!s_col0_list) return;
    lv_obj_clean(s_col0_list);

    for (int i = 0; i < SET_TAB_COUNT; i++) {
        bool cur = (i == (int)s_active_tab);
        bool foc = cur && (s_col == 0);
        bool sel = cur && (s_col > 0);
        lv_obj_t *r = make_cat_row(s_col0_list, s_tab_keys[i], s_tab_names[i],
                                   foc, sel, on_col0_click, (void *)(intptr_t)i);
        if (cur) lv_obj_scroll_to_view(r, LV_ANIM_OFF);
    }
}

/* ==================== RENDERING: COLUMN 1 ==================== */
static void render_col1(void)
{
    if (!s_col1_list) return;
    lv_obj_clean(s_col1_list);

    int cnt = col1_count(s_active_tab);
    if (s_col1_idx >= cnt) s_col1_idx = cnt > 0 ? cnt - 1 : 0;
    if (s_col1_idx < 0) s_col1_idx = 0;

    bool f1 = (s_col == 1);
    bool s1 = (s_col == 2);

    switch (s_active_tab) {
    case SET_TAB_NETWORK: {
        g3k_state_lock();
        g3k_wifi_state_t w = g3k_state_get()->wifi;
        g3k_state_unlock();

        char ssid_s[32], pw_s[32];
        fmt_short_val(w.ssid, ssid_s, sizeof(ssid_s), "<unset>");
        snprintf(pw_s, sizeof(pw_s), "%s", w.password[0] ? "••••••••" : "<empty>");

        make_opt_row(s_col1_list, "Wi-Fi",         w.enabled ? "On" : "Off", f1 && s_col1_idx == 0, s1 && s_col1_idx == 0, on_col1_click, (void *)0);
        make_opt_row(s_col1_list, "SSID",          ssid_s,                   f1 && s_col1_idx == 1, s1 && s_col1_idx == 1, on_col1_click, (void *)1);
        make_opt_row(s_col1_list, "Password",      pw_s,                     f1 && s_col1_idx == 2, s1 && s_col1_idx == 2, on_col1_click, (void *)2);
        make_opt_row(s_col1_list, "Connect",       "Enter",                  f1 && s_col1_idx == 3, s1 && s_col1_idx == 3, on_col1_click, (void *)3);
        make_opt_row(s_col1_list, "Disconnect",    "Enter",                  f1 && s_col1_idx == 4, s1 && s_col1_idx == 4, on_col1_click, (void *)4);
        make_opt_row(s_col1_list, "Scan Networks", s_wifi_scanning ? "..." : "Enter", f1 && s_col1_idx == 5, s1 && s_col1_idx == 5, on_col1_click, (void *)5);
        break;
    }
    case SET_TAB_DATETIME: {
        g3k_state_lock();
        g3k_sys_settings_t ss = g3k_state_get()->settings;
        g3k_state_unlock();

        const char *tz_lbl = ss.timezone;
        for (size_t i = 0; i < TZ_COUNT; i++) {
            if (strcmp(ss.timezone, s_tz_values[i]) == 0) { tz_lbl = s_tz_labels[i]; break; }
        }
        time_t now = 0; struct tm tm_now = {0};
        time(&now); localtime_r(&now, &tm_now);
        char dstr[40], tstr[32];
        snprintf(dstr, sizeof(dstr), "%04d-%02d-%02d", tm_now.tm_year + 1900, tm_now.tm_mon + 1, tm_now.tm_mday);
        snprintf(tstr, sizeof(tstr), "%02d:%02d", tm_now.tm_hour, tm_now.tm_min);

        make_opt_row(s_col1_list, "NTP Sync",      ss.ntp_enabled ? "On" : "Off", f1 && s_col1_idx == 0, false, on_col1_click, (void *)0);
        make_opt_row(s_col1_list, "24-Hour Clock", ss.use_24h ? "On" : "Off",     f1 && s_col1_idx == 1, false, on_col1_click, (void *)1);
        make_opt_row(s_col1_list, "Timezone",      tz_lbl,                        f1 && s_col1_idx == 2, false, on_col1_click, (void *)2);
        make_opt_row(s_col1_list, "Sync NTP Now",  "Enter",                       f1 && s_col1_idx == 3, false, on_col1_click, (void *)3);
        make_opt_row(s_col1_list, "Set Date",      dstr,                          f1 && s_col1_idx == 4, false, on_col1_click, (void *)4);
        make_opt_row(s_col1_list, "Set Time",      tstr,                          f1 && s_col1_idx == 5, false, on_col1_click, (void *)5);
        break;
    }
    case SET_TAB_DISPLAY: {
        g3k_state_lock();
        int fdelta = g3k_state_get()->settings.font_delta;
        int bright = g3k_state_get()->settings.brightness;
        g3k_state_unlock();

        char br[16];
        snprintf(br, sizeof(br), "%d%%", bright);
        make_opt_row(s_col1_list, "Theme",      g3k_theme_get() == G3K_THEME_GRAY ? "Gray" : "Aqua", f1 && s_col1_idx == 0, false, on_col1_click, (void *)0);
        make_opt_row(s_col1_list, "Font Size",  fdelta >= 9 ? "Large" : "Normal",                    f1 && s_col1_idx == 1, false, on_col1_click, (void *)1);
        make_opt_row(s_col1_list, "Brightness", br,                                                  f1 && s_col1_idx == 2, false, on_col1_click, (void *)2);
        break;
    }
    case SET_TAB_SOUND: {
        g3k_state_lock();
        bool sen = g3k_state_get()->settings.sound_enabled;
        int  svl = g3k_state_get()->settings.sound_volume;
        g3k_state_unlock();

        char vol[16];
        snprintf(vol, sizeof(vol), "%d%%", svl);
        make_opt_row(s_col1_list, "UI Sound",   sen ? "On" : "Off", f1 && s_col1_idx == 0, false, on_col1_click, (void *)0);
        make_opt_row(s_col1_list, "Volume",     vol,                f1 && s_col1_idx == 1, false, on_col1_click, (void *)1);
        make_opt_row(s_col1_list, "Test Sound", "Enter",            f1 && s_col1_idx == 2, false, on_col1_click, (void *)2);
        break;
    }
    case SET_TAB_USBC: {
        g3k_state_lock();
        uint8_t umode = g3k_state_get()->settings.usbc_mode;
        g3k_state_unlock();
        make_opt_row(s_col1_list, "USB-C Mode",
                     umode == G3K_USBC_OTG_HOST ? "OTG Host" : "Serial/JTAG",
                     f1 && s_col1_idx == 0, false, on_col1_click, (void *)0);
        make_opt_row(s_col1_list, "Reboot Device", "Enter", f1 && s_col1_idx == 1, false, on_col1_click, (void *)1);
        break;
    }
    case SET_TAB_LANGUAGE: {
        bool wb = (g3k_ime_get_cn_scheme() == G3K_IME_WB86);
        make_opt_row(s_col1_list, "UI Language", "English",                         f1 && s_col1_idx == 0, false, on_col1_click, (void *)0);
        make_opt_row(s_col1_list, "Chinese IME", wb ? "Wubi86 (五)" : "Pinyin (拼)", f1 && s_col1_idx == 1, false, on_col1_click, (void *)1);
        break;
    }
    case SET_TAB_SDCARD: {
        bool mnt = hal_sdcard_is_mounted();
        make_opt_row(s_col1_list, mnt ? "Unmount SD" : "Mount SD", "Enter", f1 && s_col1_idx == 0, false, on_col1_click, (void *)0);
        make_opt_row(s_col1_list, "Reload Config", "Enter",                 f1 && s_col1_idx == 1, false, on_col1_click, (void *)1);
        break;
    }
    case SET_TAB_NEXTCLOUD: {
        g3k_state_lock();
        g3k_nextcloud_state_t nc = g3k_state_get()->nextcloud;
        g3k_state_unlock();

        char url_s[28], usr_s[24], pw_s[32], dir_s[24];
        fmt_short_val(nc.url,        url_s, sizeof(url_s), "<unset>");
        fmt_short_val(nc.username,   usr_s, sizeof(usr_s), "<unset>");
        snprintf(pw_s, sizeof(pw_s), "%s", nc.password[0] ? "••••••••" : "<unset>");
        fmt_short_val(nc.remote_dir, dir_s, sizeof(dir_s), "/Gadget3000");

        make_opt_row(s_col1_list, "Server URL",      url_s,   f1 && s_col1_idx == 0, false, on_col1_click, (void *)0);
        make_opt_row(s_col1_list, "Username",        usr_s,   f1 && s_col1_idx == 1, false, on_col1_click, (void *)1);
        make_opt_row(s_col1_list, "App Password",    pw_s,    f1 && s_col1_idx == 2, false, on_col1_click, (void *)2);
        make_opt_row(s_col1_list, "Remote Folder",   dir_s,   f1 && s_col1_idx == 3, false, on_col1_click, (void *)3);
        make_opt_row(s_col1_list, "Test Connection", "Enter", f1 && s_col1_idx == 4, false, on_col1_click, (void *)4);
        make_opt_row(s_col1_list, "Sync Now",        "Enter", f1 && s_col1_idx == 5, false, on_col1_click, (void *)5);
        break;
    }
    case SET_TAB_BLUETOOTH: {
        g3k_state_lock();
        g3k_bt_state_t bt = g3k_state_get()->bt;
        g3k_state_unlock();

        char peer_s[24];
        fmt_short_val(bt.connected ? bt.peer_name : "", peer_s, sizeof(peer_s), "None");
        make_opt_row(s_col1_list, "Bluetooth",       bt.enabled ? "On" : "Off",              f1 && s_col1_idx == 0, s1 && s_col1_idx == 0, on_col1_click, (void *)0);
        make_opt_row(s_col1_list, "Scan BLE",        bt.scanning ? "Scanning..." : "Enter",  f1 && s_col1_idx == 1, s1 && s_col1_idx == 1, on_col1_click, (void *)1);
        make_opt_row(s_col1_list, "Disconnect Peer", peer_s,                                 f1 && s_col1_idx == 2, s1 && s_col1_idx == 2, on_col1_click, (void *)2);
        break;
    }
    case SET_TAB_ABOUT:
        make_opt_row(s_col1_list, "Return to Tab5Launcher", "Enter", f1 && s_col1_idx == 0, false, on_col1_click, (void *)0);
        make_opt_row(s_col1_list, "Reboot Device",          "Enter", f1 && s_col1_idx == 1, false, on_col1_click, (void *)1);
        break;
    default:
        break;
    }
}

/* ==================== RENDERING: COLUMN 2 (DETAIL / LIST) ==================== */
static void render_col2(void)
{
    if (!s_col2_body) return;
    lv_obj_clean(s_col2_body);

    s_live_clock_lbl = s_live_date_lbl = NULL;
    s_live_wifi_lbl  = s_live_nc_lbl   = s_live_bt_lbl = NULL;
    s_live_mem_lbl   = s_live_bat_lbl  = s_live_up_lbl = NULL;

    const g3k_fonts_t *f = g3k_fonts_get();

    switch (s_active_tab) {
    case SET_TAB_NETWORK: {
        g3k_state_lock();
        g3k_wifi_state_t w = g3k_state_get()->wifi;
        g3k_state_unlock();

        char st_txt[96];
        if (w.connected) {
            snprintf(st_txt, sizeof(st_txt), "%.28s · %s (%d dBm)", w.ssid, w.ip_str, (int)w.rssi);
        } else {
            snprintf(st_txt, sizeof(st_txt), "%s", w.enabled ? "Disconnected" : "Wi-Fi Off");
        }
        make_info_row(s_col2_body, "Status", st_txt,
                      w.connected ? G3K_COL_SUCCESS : G3K_COL_TEXT_MUTED, &s_live_wifi_lbl);

        s_wifi_ap_n = hal_wifi_get_scan_results(s_wifi_aps, HAL_WIFI_MAX_APS);
        if (s_col2_idx >= (int)s_wifi_ap_n) s_col2_idx = s_wifi_ap_n > 0 ? (int)s_wifi_ap_n - 1 : 0;
        if (s_col == 2 && s_wifi_ap_n == 0) s_col = 1;

        char hdr_sub[40];
        snprintf(hdr_sub, sizeof(hdr_sub), "NEARBY NETWORKS (%u)", (unsigned)s_wifi_ap_n);
        make_detail_section(s_col2_body, hdr_sub);

        if (s_wifi_ap_n == 0) {
            make_info_row(s_col2_body, "List",
                          s_wifi_scanning ? "Scanning..." : "Select 'Scan Networks' to refresh",
                          G3K_COL_TEXT_MUTED, NULL);
        } else {
            for (size_t i = 0; i < s_wifi_ap_n; i++) {
                char rssi[28];
                snprintf(rssi, sizeof(rssi), "%s%d dBm",
                         s_wifi_aps[i].auth_open ? "Open  " : "", (int)s_wifi_aps[i].rssi);
                const char *nm = s_wifi_aps[i].ssid[0] ? s_wifi_aps[i].ssid : "<hidden>";
                make_opt_row(s_col2_body, nm, rssi,
                             (s_col == 2 && s_col2_idx == (int)i), false,
                             on_col2_click, (void *)(intptr_t)i);
            }
        }
        break;
    }

    case SET_TAB_DATETIME: {
        g3k_state_lock();
        bool use_24h = g3k_state_get()->settings.use_24h;
        bool ntp_en  = g3k_state_get()->settings.ntp_enabled;
        char tz[48];
        snprintf(tz, sizeof(tz), "%s", g3k_state_get()->settings.timezone);
        g3k_state_unlock();

        time_t now = 0; struct tm tm_now = {0};
        time(&now); localtime_r(&now, &tm_now);
        char clk[40], dline[64];
        if (use_24h) {
            snprintf(clk, sizeof(clk), "%02d:%02d:%02d", tm_now.tm_hour, tm_now.tm_min, tm_now.tm_sec);
        } else {
            int h12 = tm_now.tm_hour % 12;
            if (h12 == 0) h12 = 12;
            snprintf(clk, sizeof(clk), "%02d:%02d:%02d %s", h12, tm_now.tm_min, tm_now.tm_sec,
                     tm_now.tm_hour >= 12 ? "PM" : "AM");
        }
        static const char *wdays[7] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
        snprintf(dline, sizeof(dline), "%04d-%02d-%02d  %s",
                 tm_now.tm_year + 1900, tm_now.tm_mon + 1, tm_now.tm_mday,
                 wdays[tm_now.tm_wday >= 0 && tm_now.tm_wday < 7 ? tm_now.tm_wday : 0]);

        lv_obj_t *hero = g3k_ui_pane(s_col2_body, G3K_COL_SURFACE);
        lv_obj_remove_flag(hero, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_size(hero, LV_PCT(100), LV_SIZE_CONTENT);
        lv_obj_set_style_pad_hor(hero, 18, 0);
        lv_obj_set_style_pad_ver(hero, 22, 0);
        lv_obj_set_style_border_side(hero, LV_BORDER_SIDE_BOTTOM, 0);
        lv_obj_set_style_border_color(hero, G3K_COL_BORDER, 0);
        lv_obj_set_style_border_width(hero, 1, 0);
        lv_obj_set_flex_flow(hero, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_pad_row(hero, 6, 0);

        s_live_clock_lbl = lv_label_create(hero);
        lv_label_set_text(s_live_clock_lbl, clk);
        lv_obj_set_style_text_font(s_live_clock_lbl, f->ui_xl, 0);
        lv_obj_set_style_text_color(s_live_clock_lbl, G3K_COL_TEXT, 0);

        s_live_date_lbl = lv_label_create(hero);
        lv_label_set_text(s_live_date_lbl, dline);
        lv_obj_set_style_text_font(s_live_date_lbl, f->mono_md, 0);
        lv_obj_set_style_text_color(s_live_date_lbl, G3K_COL_TEXT_MUTED, 0);

        make_info_row(s_col2_body, "RTC Chip",  "RX8130CE (OK)", G3K_COL_SUCCESS, NULL);
        make_info_row(s_col2_body, "Timezone",  tz, G3K_COL_TEXT, NULL);
        make_info_row(s_col2_body, "NTP Sync",  ntp_en ? "Enabled" : "Disabled", G3K_COL_TEXT, NULL);
        break;
    }

    case SET_TAB_DISPLAY: {
        g3k_state_lock();
        int bright = g3k_state_get()->settings.brightness;
        int fdelta = g3k_state_get()->settings.font_delta;
        g3k_state_unlock();

        char br[16];
        snprintf(br, sizeof(br), "%d%%", bright);
        make_detail_section(s_col2_body, "BACKLIGHT");
        make_meter_bar(s_col2_body, 10, 100, bright, on_brightness_slider);
        make_info_row(s_col2_body, "Brightness", br, G3K_COL_TEXT, NULL);
        make_info_row(s_col2_body, "Panel",      "1280 x 720 MIPI-DSI", G3K_COL_TEXT, NULL);
        make_info_row(s_col2_body, "Theme",      g3k_theme_get() == G3K_THEME_GRAY ? "Monochrome Gray" : "Aqua Dark", G3K_COL_TEXT, NULL);
        make_info_row(s_col2_body, "Font Scale", fdelta >= 9 ? "Large (+9)" : "Normal (+6)", G3K_COL_TEXT, NULL);
        make_detail_section(s_col2_body, "PREVIEW");

        lv_obj_t *prev = g3k_ui_pane(s_col2_body, G3K_COL_BG);
        lv_obj_remove_flag(prev, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_size(prev, LV_PCT(100), LV_SIZE_CONTENT);
        lv_obj_set_style_pad_all(prev, 16, 0);
        lv_obj_set_flex_flow(prev, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_pad_row(prev, 6, 0);

        lv_obj_t *l1 = lv_label_create(prev);
        lv_label_set_text(l1, "Gadget3000 Typography");
        lv_obj_set_style_text_font(l1, f->ui_lg, 0);
        lv_obj_set_style_text_color(l1, G3K_COL_TEXT, 0);

        lv_obj_t *l2 = lv_label_create(prev);
        lv_label_set_text(l2, "0123456789  ABCDEF  中文等宽测试");
        lv_obj_set_style_text_font(l2, f->mono_sm, 0);
        lv_obj_set_style_text_color(l2, G3K_COL_TEXT_MUTED, 0);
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
        make_detail_section(s_col2_body, "OUTPUT VOLUME");
        make_meter_bar(s_col2_body, 0, 100, svl, on_sound_vol_slider);
        make_info_row(s_col2_body, "Active Output", hp ? "3.5mm Headphones" : "Built-in Speaker", G3K_COL_TEXT, NULL);
        make_info_row(s_col2_body, "UI Sound",      sen ? "Enabled" : "Muted", G3K_COL_TEXT, NULL);
        make_info_row(s_col2_body, "Volume",        vol, G3K_COL_TEXT, NULL);
        make_info_row(s_col2_body, "Audio Codec",   "ES8388 + NS4150B", G3K_COL_TEXT_MUTED, NULL);
        break;
    }

    case SET_TAB_USBC: {
        g3k_state_lock();
        uint8_t umode = g3k_state_get()->settings.usbc_mode;
        g3k_peripherals_t periph = g3k_state_get()->periph;
        g3k_state_unlock();

        int total = g3k_state_periph_total_count(&periph);
        make_info_row(s_col2_body, "USB-A Port", "USB 2.0 HS OTG Host", G3K_COL_TEXT, NULL);
        make_info_row(s_col2_body, "USB-C Mode",
                      umode == G3K_USBC_OTG_HOST ? "USB OTG Host" : "USB Serial / JTAG",
                      G3K_COL_TEXT, NULL);

        char phdr[40];
        snprintf(phdr, sizeof(phdr), "CONNECTED PERIPHERALS (%d)", total);
        make_detail_section(s_col2_body, phdr);

        char num[16];
        if (periph.tab5_kbd_attached) {
            make_info_row(s_col2_body, "Tab5 Keyboard", "Connected", G3K_COL_SUCCESS, NULL);
        }
        if (periph.keyboard_count) {
            snprintf(num, sizeof(num), "%u", (unsigned)periph.keyboard_count);
            make_info_row(s_col2_body, "USB Keyboard", num, G3K_COL_TEXT, NULL);
        }
        if (periph.scanner_count) {
            snprintf(num, sizeof(num), "%u", (unsigned)periph.scanner_count);
            make_info_row(s_col2_body, "Barcode Scanner", num, G3K_COL_TEXT, NULL);
        }
        if (periph.mouse_count) {
            snprintf(num, sizeof(num), "%u", (unsigned)periph.mouse_count);
            make_info_row(s_col2_body, "USB Mouse", num, G3K_COL_TEXT, NULL);
        }
        if (periph.gamepad_count) {
            snprintf(num, sizeof(num), "%u", (unsigned)periph.gamepad_count);
            make_info_row(s_col2_body, "Game Controller", num, G3K_COL_TEXT, NULL);
        }
        if (periph.serial_count) {
            snprintf(num, sizeof(num), "%u", (unsigned)periph.serial_count);
            make_info_row(s_col2_body, "USB-RS232 / TTL", num, G3K_COL_TEXT, NULL);
        }
        if (periph.uvc_count) {
            snprintf(num, sizeof(num), "%u", (unsigned)periph.uvc_count);
            make_info_row(s_col2_body, "UVC Camera", num, G3K_COL_TEXT, NULL);
        }
        if (total == 0) {
            make_info_row(s_col2_body, "Devices", "None detected", G3K_COL_TEXT_MUTED, NULL);
        }
        break;
    }

    case SET_TAB_LANGUAGE: {
        bool wb = (g3k_ime_get_cn_scheme() == G3K_IME_WB86);
        make_info_row(s_col2_body, "Active IME",  wb ? "Wubi86 (五笔86 + 混拼)" : "Pinyin (全拼)", G3K_COL_TEXT, NULL);
        make_detail_section(s_col2_body, "IME SHORTCUTS");
        make_info_row(s_col2_body, "CN / EN Toggle", "Ctrl + Space",       G3K_COL_TEXT, NULL);
        make_info_row(s_col2_body, "Switch 拼 / 五", "Ctrl + Shift + Space", G3K_COL_TEXT, NULL);
        make_info_row(s_col2_body, "Commit Candidate", "Space  /  1..5",   G3K_COL_TEXT, NULL);
        make_info_row(s_col2_body, "Next / Prev Page", "=  /  -",          G3K_COL_TEXT, NULL);
        make_info_row(s_col2_body, "Cancel Preedit",   "Esc",              G3K_COL_TEXT, NULL);
        break;
    }

    case SET_TAB_SDCARD: {
        hal_sdcard_refresh_stats();
        g3k_state_lock();
        g3k_sdcard_state_t sd = g3k_state_get()->sdcard;
        g3k_state_unlock();

        int pct = 0;
        char cap[64] = "-", fre[32] = "-";
        if (sd.mounted && sd.total_mb > 0) {
            uint64_t used = sd.total_mb > sd.free_mb ? (sd.total_mb - sd.free_mb) : 0;
            pct = (int)((used * 100) / sd.total_mb);
            snprintf(cap, sizeof(cap), "%llu / %llu MB (%d%%)",
                     (unsigned long long)used, (unsigned long long)sd.total_mb, pct);
            snprintf(fre, sizeof(fre), "%llu MB", (unsigned long long)sd.free_mb);
        }
        make_detail_section(s_col2_body, "STORAGE USAGE");
        make_meter_bar(s_col2_body, 0, 100, pct, NULL);
        make_info_row(s_col2_body, "Mount",  sd.mounted ? "/sdcard (Mounted)" : "Not Mounted",
                      sd.mounted ? G3K_COL_SUCCESS : G3K_COL_TEXT_MUTED, NULL);
        make_info_row(s_col2_body, "Used",   cap, G3K_COL_TEXT, NULL);
        make_info_row(s_col2_body, "Free",   fre, G3K_COL_TEXT, NULL);
        make_info_row(s_col2_body, "Config", g3k_sd_config_exists() ? G3K_CONFIG_PATH : "Not on SD", G3K_COL_TEXT_MUTED, NULL);
        break;
    }

    case SET_TAB_NEXTCLOUD: {
        g3k_state_lock();
        g3k_nextcloud_state_t nc = g3k_state_get()->nextcloud;
        g3k_state_unlock();

        lv_color_t sc = G3K_COL_TEXT_MUTED;
        if (nc.status == G3K_NC_SYNCED)       sc = G3K_COL_SUCCESS;
        else if (nc.status == G3K_NC_ERROR)   sc = G3K_COL_DANGER;
        else if (nc.status == G3K_NC_SYNCING) sc = G3K_COL_WARN;

        make_info_row(s_col2_body, "Status",
                      nc.last_sync_msg[0] ? nc.last_sync_msg : "Idle",
                      sc, &s_live_nc_lbl);
        make_info_row(s_col2_body, "Server",
                      nc.url[0] ? nc.url : "<not configured>", G3K_COL_TEXT, NULL);
        make_info_row(s_col2_body, "Username",
                      nc.username[0] ? nc.username : "<unset>", G3K_COL_TEXT, NULL);
        make_info_row(s_col2_body, "Remote Dir",
                      nc.remote_dir[0] ? nc.remote_dir : "/Gadget3000", G3K_COL_TEXT, NULL);
        break;
    }

    case SET_TAB_BLUETOOTH: {
        g3k_state_lock();
        g3k_bt_state_t bt = g3k_state_get()->bt;
        g3k_state_unlock();

        const char *bst = bt.connected ? bt.peer_name :
                          (bt.scanning ? "Scanning..." : (bt.enabled ? "Idle" : "Off"));
        make_info_row(s_col2_body, "Status", bst,
                      bt.connected ? G3K_COL_SUCCESS : G3K_COL_TEXT_MUTED, &s_live_bt_lbl);

        s_bt_dev_n = hal_bt_get_devices(s_bt_devs, HAL_BT_MAX_DEVICES);
        if (s_col2_idx >= (int)s_bt_dev_n) s_col2_idx = s_bt_dev_n > 0 ? (int)s_bt_dev_n - 1 : 0;
        if (s_col == 2 && s_bt_dev_n == 0) s_col = 1;

        char dhdr[40];
        snprintf(dhdr, sizeof(dhdr), "BLE DEVICES (%u)", (unsigned)s_bt_dev_n);
        make_detail_section(s_col2_body, dhdr);

        if (s_bt_dev_n == 0) {
            make_info_row(s_col2_body, "List",
                          bt.scanning ? "Scanning..." : "Select 'Scan BLE' to discover devices",
                          G3K_COL_TEXT_MUTED, NULL);
        } else {
            for (size_t i = 0; i < s_bt_dev_n; i++) {
                char name[56], rssi[16];
                if (s_bt_devs[i].name[0]) {
                    snprintf(name, sizeof(name), "%.36s%s", s_bt_devs[i].name,
                             s_bt_devs[i].has_nus ? " [UART]" : "");
                } else {
                    snprintf(name, sizeof(name), "%02X:%02X:%02X:%02X:%02X:%02X",
                             s_bt_devs[i].addr[5], s_bt_devs[i].addr[4], s_bt_devs[i].addr[3],
                             s_bt_devs[i].addr[2], s_bt_devs[i].addr[1], s_bt_devs[i].addr[0]);
                }
                snprintf(rssi, sizeof(rssi), "%d dBm", (int)s_bt_devs[i].rssi);
                make_opt_row(s_col2_body, name, rssi,
                             (s_col == 2 && s_col2_idx == (int)i), false,
                             on_col2_click, (void *)(intptr_t)i);
            }
        }
        break;
    }

    case SET_TAB_ABOUT: {
        g3k_state_lock();
        g3k_battery_state_t bat_st = g3k_state_get()->battery;
        g3k_state_unlock();

        char mem[64], bat[64], up[32];
        size_t psram_free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024;
        size_t int_free   = heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024;
        snprintf(mem, sizeof(mem), "PSRAM %u KB / SRAM %u KB", (unsigned)psram_free, (unsigned)int_free);

        if (bat_st.present) {
            snprintf(bat, sizeof(bat), "%.2f V (%d%%)%s",
                     bat_st.voltage_v, bat_st.percent, bat_st.charging ? " CHG" : "");
        } else {
            snprintf(bat, sizeof(bat), "USB Power");
        }
        uint64_t secs = (uint64_t)(esp_timer_get_time() / 1000000ULL);
        snprintf(up, sizeof(up), "%02llu:%02llu:%02llu",
                 (unsigned long long)(secs / 3600),
                 (unsigned long long)((secs / 60) % 60),
                 (unsigned long long)(secs % 60));

        make_info_row(s_col2_body, "Firmware", G3K_APP_NAME " " G3K_APP_VERSION, G3K_COL_TEXT, NULL);
        make_info_row(s_col2_body, "Hardware", G3K_HW_TARGET, G3K_COL_TEXT, NULL);
        make_info_row(s_col2_body, "Memory",   mem, G3K_COL_TEXT, &s_live_mem_lbl);
        make_info_row(s_col2_body, "Power",    bat, G3K_COL_TEXT, &s_live_bat_lbl);
        make_info_row(s_col2_body, "Uptime",   up,  G3K_COL_TEXT_MUTED, &s_live_up_lbl);
        break;
    }
    default:
        break;
    }
}

static void update_col_headers(void)
{
    if (s_col0_hdr) {
        lv_obj_set_style_border_color(s_col0_hdr, s_col == 0 ? G3K_COL_FOCUS_BG : G3K_COL_BORDER, 0);
    }
    if (s_col1_hdr) {
        lv_obj_set_style_border_color(s_col1_hdr, s_col == 1 ? G3K_COL_FOCUS_BG : G3K_COL_BORDER, 0);
    }
    if (s_col2_hdr) {
        lv_obj_set_style_border_color(s_col2_hdr, s_col == 2 ? G3K_COL_FOCUS_BG : G3K_COL_BORDER, 0);
    }
    if (s_col1_hdr_l) {
        char upper[32];
        const char *nm = s_tab_names[s_active_tab];
        size_t i = 0;
        for (; nm[i] && i + 1 < sizeof(upper); i++) upper[i] = (char)toupper((unsigned char)nm[i]);
        upper[i] = '\0';
        lv_label_set_text(s_col1_hdr_l, upper);
        lv_obj_set_style_text_color(s_col1_hdr_l, s_col == 1 ? G3K_COL_TEXT : G3K_COL_TEXT_MUTED, 0);
    }
    if (s_col1_hdr_r) {
        char cstr[16];
        snprintf(cstr, sizeof(cstr), "%d", col1_count(s_active_tab));
        lv_label_set_text(s_col1_hdr_r, cstr);
    }
    if (s_col2_hdr_l && s_col2_hdr_r) {
        const char *ltxt = "DETAIL";
        const char *rtxt = "";
        switch (s_active_tab) {
        case SET_TAB_NETWORK:   ltxt = "NETWORKS";    rtxt = s_wifi_ap_n > 0 ? "Right ->" : ""; break;
        case SET_TAB_DATETIME:  ltxt = "LIVE CLOCK";  rtxt = "RTC"; break;
        case SET_TAB_DISPLAY:   ltxt = "PREVIEW";     rtxt = "1280x720"; break;
        case SET_TAB_SOUND:     ltxt = "AUDIO";       rtxt = hal_audio_headphones_connected() ? "HP" : "SPK"; break;
        case SET_TAB_USBC:      ltxt = "PERIPHERALS"; rtxt = "USB"; break;
        case SET_TAB_LANGUAGE:  ltxt = "IME GUIDE";   rtxt = "CN/EN"; break;
        case SET_TAB_SDCARD:    ltxt = "STORAGE";     rtxt = "/sdcard"; break;
        case SET_TAB_NEXTCLOUD: ltxt = "WEBDAV";      rtxt = "SYNC"; break;
        case SET_TAB_BLUETOOTH: ltxt = "BLE DEVICES"; rtxt = s_bt_dev_n > 0 ? "Right ->" : ""; break;
        case SET_TAB_ABOUT:     ltxt = "SYSTEM INFO"; rtxt = G3K_APP_VERSION; break;
        default: break;
        }
        lv_label_set_text(s_col2_hdr_l, ltxt);
        lv_label_set_text(s_col2_hdr_r, rtxt);
        lv_obj_set_style_text_color(s_col2_hdr_l, s_col == 2 ? G3K_COL_TEXT : G3K_COL_TEXT_MUTED, 0);
    }
}

static void update_hints(void)
{
    if (s_edit_scrim) return;

    if (s_col == 0) {
        const g3k_hint_t h[] = {
            { "Up/Down", "Category" },
            { "Enter",   "Open" },
            { "Esc",     "Exit" },
        };
        ui_shell_set_hints(h, sizeof(h) / sizeof(h[0]));
    } else if (s_col == 1) {
        bool adj = col1_is_adjustable(s_active_tab, s_col1_idx);
        bool has_c2 = col2_count(s_active_tab) > 0;
        if (adj && has_c2) {
            const g3k_hint_t h[] = {
                { "Up/Down",    "Move" },
                { "Left/Right", "Pane" },
                { "[/]",        "Adjust" },
                { "Enter",      "Toggle" },
                { "Esc",        "Back" },
            };
            ui_shell_set_hints(h, sizeof(h) / sizeof(h[0]));
        } else if (adj) {
            const g3k_hint_t h[] = {
                { "Up/Down", "Move" },
                { "[/]",     "Adjust" },
                { "Enter",   "Toggle" },
                { "Esc",     "Back" },
            };
            ui_shell_set_hints(h, sizeof(h) / sizeof(h[0]));
        } else if (has_c2) {
            const g3k_hint_t h[] = {
                { "Up/Down",    "Move" },
                { "Left/Right", "Pane" },
                { "Enter",      "Select" },
                { "Esc",        "Back" },
            };
            ui_shell_set_hints(h, sizeof(h) / sizeof(h[0]));
        } else {
            const g3k_hint_t h[] = {
                { "Up/Down", "Move" },
                { "Enter",   "Select" },
                { "Esc",     "Back" },
            };
            ui_shell_set_hints(h, sizeof(h) / sizeof(h[0]));
        }
    } else {
        const g3k_hint_t h[] = {
            { "Up/Down", "Device" },
            { "Enter",   "Connect" },
            { "Esc",     "Back" },
        };
        ui_shell_set_hints(h, sizeof(h) / sizeof(h[0]));
    }
}

static void render_all(void)
{
    render_col0();
    render_col1();
    render_col2();
    update_col_headers();
    update_hints();
}

/* ==================== KEYBOARD HANDLER ==================== */
static bool settings_key_cb(uint32_t lv_key, uint8_t mod, uint8_t hid, void *ctx)
{
    (void)hid; (void)ctx;
    bool ctrl = (mod & (HAL_MOD_LCTRL | HAL_MOD_RCTRL)) != 0;
    bool alt  = (mod & (HAL_MOD_LALT  | HAL_MOD_RALT))  != 0;
    if (ctrl || alt) return false;

    /* Number shortcuts 1..9, 0 in Col 0 jump straight to category + focus Col 1 */
    if (s_col == 0 && ((lv_key >= '1' && lv_key <= '9') || lv_key == '0')) {
        int target = (lv_key == '0') ? 9 : (int)(lv_key - '1');
        if (target >= 0 && target < SET_TAB_COUNT) {
            hal_audio_play(HAL_SFX_NAV);
            s_active_tab = (settings_tab_t)target;
            s_col        = 1;
            s_col1_idx   = 0;
            s_col2_idx   = 0;
            render_all();
            return true;
        }
    }

    /* Universal '[' / ']' and '-' / '+' live adjustment in Col 1 */
    if (s_col == 1) {
        if (lv_key == '[' || lv_key == '-' || lv_key == '_') {
            if (adjust_col1_item(-1)) return true;
        }
        if (lv_key == ']' || lv_key == '+' || lv_key == '=') {
            if (adjust_col1_item(1)) return true;
        }
    }

    if (lv_key == LV_KEY_RIGHT) {
        if (s_col == 0 && col1_count(s_active_tab) > 0) {
            hal_audio_play(HAL_SFX_NAV);
            s_col      = 1;
            s_col1_idx = 0;
            render_all();
            return true;
        }
        if (s_col == 1 && col2_count(s_active_tab) > 0) {
            hal_audio_play(HAL_SFX_NAV);
            s_col = 2;
            if (s_col2_idx >= col2_count(s_active_tab)) s_col2_idx = 0;
            render_all();
            return true;
        }
        return true;
    }

    if (lv_key == LV_KEY_LEFT || lv_key == LV_KEY_BACKSPACE) {
        if (s_col > 0) {
            hal_audio_play(HAL_SFX_BACK);
            s_col--;
            render_all();
        }
        return true;
    }

    if (lv_key == LV_KEY_ESC) {
        if (s_col > 0) {
            hal_audio_play(HAL_SFX_BACK);
            s_col--;
            render_all();
            return true;
        }
        return false; /* Let ui_shell exit Settings to Home */
    }

    if (lv_key == LV_KEY_DOWN) {
        hal_audio_play(HAL_SFX_NAV);
        if (s_col == 0) {
            s_active_tab = (settings_tab_t)(((int)s_active_tab + 1) % SET_TAB_COUNT);
            s_col1_idx = 0;
            s_col2_idx = 0;
            render_all();
        } else if (s_col == 1) {
            int cnt = col1_count(s_active_tab);
            if (cnt > 0) {
                s_col1_idx = (s_col1_idx + 1) % cnt;
                render_col1();
                update_hints();
            }
        } else if (s_col == 2) {
            int cnt = col2_count(s_active_tab);
            if (cnt > 0) {
                s_col2_idx = (s_col2_idx + 1) % cnt;
                render_col2();
            }
        }
        return true;
    }

    if (lv_key == LV_KEY_UP) {
        hal_audio_play(HAL_SFX_NAV);
        if (s_col == 0) {
            s_active_tab = (settings_tab_t)(((int)s_active_tab - 1 + SET_TAB_COUNT) % SET_TAB_COUNT);
            s_col1_idx = 0;
            s_col2_idx = 0;
            render_all();
        } else if (s_col == 1) {
            int cnt = col1_count(s_active_tab);
            if (cnt > 0) {
                s_col1_idx = (s_col1_idx - 1 + cnt) % cnt;
                render_col1();
                update_hints();
            }
        } else if (s_col == 2) {
            int cnt = col2_count(s_active_tab);
            if (cnt > 0) {
                s_col2_idx = (s_col2_idx - 1 + cnt) % cnt;
                render_col2();
            }
        }
        return true;
    }

    if (lv_key == LV_KEY_ENTER) {
        if (s_col == 0) {
            if (col1_count(s_active_tab) > 0) {
                hal_audio_play(HAL_SFX_CONFIRM);
                s_col      = 1;
                s_col1_idx = 0;
                render_all();
            }
        } else if (s_col == 1) {
            activate_col1_item(s_col1_idx);
        } else if (s_col == 2) {
            activate_col2_item(s_col2_idx);
        }
        return true;
    }

    return false;
}

/* ==================== LIVE POLL TIMER (NO FLICKER) ==================== */
static void settings_poll_cb(lv_timer_t *t)
{
    (void)t;

    if (s_active_tab == SET_TAB_NETWORK) {
        g3k_state_lock();
        g3k_wifi_state_t w = g3k_state_get()->wifi;
        g3k_state_unlock();

        if (s_live_wifi_lbl) {
            char st_txt[96];
            if (w.connected) {
                snprintf(st_txt, sizeof(st_txt), "%.28s · %s (%d dBm)", w.ssid, w.ip_str, (int)w.rssi);
            } else {
                snprintf(st_txt, sizeof(st_txt), "%s", w.enabled ? "Disconnected" : "Wi-Fi Off");
            }
            lv_label_set_text(s_live_wifi_lbl, st_txt);
            lv_obj_set_style_text_color(s_live_wifi_lbl, w.connected ? G3K_COL_SUCCESS : G3K_COL_TEXT_MUTED, 0);
        }
        if (s_wifi_scanning && !hal_wifi_is_scanning()) {
            s_wifi_scanning = false;
            render_col1();
            render_col2();
            update_col_headers();
            update_hints();
        }
    } else if (s_active_tab == SET_TAB_DATETIME && s_live_clock_lbl) {
        g3k_state_lock();
        bool use_24h = g3k_state_get()->settings.use_24h;
        g3k_state_unlock();

        time_t now = 0; struct tm tm_now = {0};
        time(&now); localtime_r(&now, &tm_now);
        char clk[40], dline[64];
        if (use_24h) {
            snprintf(clk, sizeof(clk), "%02d:%02d:%02d", tm_now.tm_hour, tm_now.tm_min, tm_now.tm_sec);
        } else {
            int h12 = tm_now.tm_hour % 12;
            if (h12 == 0) h12 = 12;
            snprintf(clk, sizeof(clk), "%02d:%02d:%02d %s", h12, tm_now.tm_min, tm_now.tm_sec,
                     tm_now.tm_hour >= 12 ? "PM" : "AM");
        }
        static const char *wdays[7] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
        snprintf(dline, sizeof(dline), "%04d-%02d-%02d  %s",
                 tm_now.tm_year + 1900, tm_now.tm_mon + 1, tm_now.tm_mday,
                 wdays[tm_now.tm_wday >= 0 && tm_now.tm_wday < 7 ? tm_now.tm_wday : 0]);
        lv_label_set_text(s_live_clock_lbl, clk);
        if (s_live_date_lbl) lv_label_set_text(s_live_date_lbl, dline);
    } else if (s_active_tab == SET_TAB_SOUND) {
        bool hp = hal_audio_headphones_connected();
        if (hp != s_last_hp_state) {
            s_last_hp_state = hp;
            render_col2();
            update_col_headers();
        }
    } else if (s_active_tab == SET_TAB_NEXTCLOUD && s_live_nc_lbl) {
        g3k_state_lock();
        g3k_nextcloud_state_t nc = g3k_state_get()->nextcloud;
        g3k_state_unlock();

        lv_color_t sc = G3K_COL_TEXT_MUTED;
        if (nc.status == G3K_NC_SYNCED)       sc = G3K_COL_SUCCESS;
        else if (nc.status == G3K_NC_ERROR)   sc = G3K_COL_DANGER;
        else if (nc.status == G3K_NC_SYNCING) sc = G3K_COL_WARN;
        lv_label_set_text(s_live_nc_lbl, nc.last_sync_msg[0] ? nc.last_sync_msg : "Idle");
        lv_obj_set_style_text_color(s_live_nc_lbl, sc, 0);
    } else if (s_active_tab == SET_TAB_BLUETOOTH) {
        g3k_state_lock();
        g3k_bt_state_t bt = g3k_state_get()->bt;
        g3k_state_unlock();

        if (s_live_bt_lbl) {
            const char *bst = bt.connected ? bt.peer_name :
                              (bt.scanning ? "Scanning..." : (bt.enabled ? "Idle" : "Off"));
            lv_label_set_text(s_live_bt_lbl, bst);
            lv_obj_set_style_text_color(s_live_bt_lbl, bt.connected ? G3K_COL_SUCCESS : G3K_COL_TEXT_MUTED, 0);
        }
        if (bt.scanning || s_bt_was_scanning) {
            size_t prev_n = s_bt_dev_n;
            s_bt_dev_n = hal_bt_get_devices(s_bt_devs, HAL_BT_MAX_DEVICES);
            if (s_bt_dev_n != prev_n || (!bt.scanning && s_bt_was_scanning)) {
                render_col1();
                render_col2();
                update_col_headers();
                update_hints();
            }
        }
        s_bt_was_scanning = bt.scanning;
    } else if (s_active_tab == SET_TAB_ABOUT) {
        g3k_state_lock();
        g3k_battery_state_t bat_st = g3k_state_get()->battery;
        g3k_state_unlock();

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
                snprintf(bat, sizeof(bat), "USB Power");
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

/* ==================== APP LIFECYCLE ==================== */
void app_settings_create(lv_obj_t *parent)
{
    if (!ui_shell_is_refreshing()) {
        if (s_next_tab >= 0 && s_next_tab < SET_TAB_COUNT) {
            s_active_tab = (settings_tab_t)s_next_tab;
            s_col        = 1;
            s_col1_idx   = 0;
            s_col2_idx   = 0;
        } else {
            s_active_tab = SET_TAB_NETWORK;
            s_col        = 0;
            s_col1_idx   = 0;
            s_col2_idx   = 0;
        }
        s_next_tab = -1;
    }

    lv_obj_t *root = g3k_ui_pane(parent, G3K_COL_BG);
    lv_obj_set_size(root, LV_PCT(100), LV_PCT(100));
    lv_obj_remove_flag(root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(root, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(root, 0, 0);

    /* Column 1: Categories (250px) */
    lv_obj_t *c0 = g3k_ui_pane(root, G3K_COL_SURFACE);
    lv_obj_set_size(c0, 250, LV_PCT(100));
    lv_obj_remove_flag(c0, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_border_side(c0, LV_BORDER_SIDE_RIGHT, 0);
    lv_obj_set_style_border_color(c0, G3K_COL_BORDER, 0);
    lv_obj_set_style_border_width(c0, 1, 0);
    lv_obj_set_flex_flow(c0, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(c0, 0, 0);

    s_col0_hdr = make_col_hdr(c0, "CATEGORIES", "10", NULL, NULL);

    s_col0_list = g3k_ui_pane(c0, G3K_COL_SURFACE);
    lv_obj_set_size(s_col0_list, LV_PCT(100), LV_PCT(100));
    lv_obj_set_flex_grow(s_col0_list, 1);
    lv_obj_set_flex_flow(s_col0_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_col0_list, 0, 0);

    /* Column 2: Settings / Controls (460px) */
    lv_obj_t *c1 = g3k_ui_pane(root, G3K_COL_BG);
    lv_obj_set_size(c1, 460, LV_PCT(100));
    lv_obj_remove_flag(c1, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_border_side(c1, LV_BORDER_SIDE_RIGHT, 0);
    lv_obj_set_style_border_color(c1, G3K_COL_BORDER, 0);
    lv_obj_set_style_border_width(c1, 1, 0);
    lv_obj_set_flex_flow(c1, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(c1, 0, 0);

    s_col1_hdr = make_col_hdr(c1, "SETTINGS", "", &s_col1_hdr_l, &s_col1_hdr_r);

    s_col1_list = g3k_ui_pane(c1, G3K_COL_BG);
    lv_obj_set_size(s_col1_list, LV_PCT(100), LV_PCT(100));
    lv_obj_set_flex_grow(s_col1_list, 1);
    lv_obj_set_flex_flow(s_col1_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_col1_list, 0, 0);

    /* Column 3: Detail / Live Preview / Interactive List (flex ~570px) */
    lv_obj_t *c2 = g3k_ui_pane(root, G3K_COL_SURFACE);
    lv_obj_set_height(c2, LV_PCT(100));
    lv_obj_set_flex_grow(c2, 1);
    lv_obj_remove_flag(c2, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(c2, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(c2, 0, 0);

    s_col2_hdr = make_col_hdr(c2, "DETAIL", "", &s_col2_hdr_l, &s_col2_hdr_r);

    s_col2_body = g3k_ui_pane(c2, G3K_COL_SURFACE);
    lv_obj_set_size(s_col2_body, LV_PCT(100), LV_PCT(100));
    lv_obj_set_flex_grow(s_col2_body, 1);
    lv_obj_set_flex_flow(s_col2_body, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_col2_body, 0, 0);

    render_all();

    ui_shell_set_app_key_cb(settings_key_cb, NULL);
    s_poll_timer = lv_timer_create(settings_poll_cb, 1000, NULL);
}

void app_settings_destroy(void)
{
    close_edit_modal();
    if (s_poll_timer) {
        lv_timer_delete(s_poll_timer);
        s_poll_timer = NULL;
    }
    s_col0_hdr = s_col0_list = NULL;
    s_col1_hdr = s_col1_hdr_l = s_col1_hdr_r = s_col1_list = NULL;
    s_col2_hdr = s_col2_hdr_l = s_col2_hdr_r = s_col2_body = NULL;
    s_live_clock_lbl = s_live_date_lbl = NULL;
    s_live_wifi_lbl  = s_live_nc_lbl   = s_live_bt_lbl = NULL;
    s_live_mem_lbl   = s_live_bat_lbl  = s_live_up_lbl = NULL;
    s_wifi_scanning   = false;
    s_bt_was_scanning = false;
    if (!ui_shell_is_refreshing()) {
        s_active_tab = SET_TAB_NETWORK;
        s_col        = 0;
        s_col1_idx   = 0;
        s_col2_idx   = 0;
    }
}
