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
#include <string.h>
#include <time.h>
#include "bsp/esp-bsp.h"
#include "esp_heap_caps.h"
#include "esp_system.h"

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
    "USB & Peripherals",
    "Language",
    "SD Card",
    "Nextcloud",
    "Bluetooth",
    "About",
};

static settings_tab_t s_active_tab = SET_TAB_NETWORK;
static int            s_next_tab   = -1;

void app_settings_set_next_tab(int tab_idx)
{
    s_next_tab = (tab_idx >= 0 && tab_idx < SET_TAB_COUNT) ? tab_idx : -1;
}
static bool      s_right_focused = false;
static int       s_right_idx     = 0;
static lv_obj_t *s_nav_list      = NULL;
static lv_obj_t *s_pane          = NULL;
static lv_timer_t *s_poll_timer  = NULL;

/* Network widgets */
static lv_obj_t *s_wifi_ssid_ta = NULL;
static lv_obj_t *s_wifi_pass_ta = NULL;
static lv_obj_t *s_wifi_list    = NULL;
static lv_obj_t *s_wifi_status  = NULL;
static bool      s_wifi_was_scanning = false;

/* Date/Time widgets */
static lv_obj_t *s_dt_date_ta = NULL;
static lv_obj_t *s_dt_time_ta = NULL;

/* Nextcloud widgets */
static lv_obj_t *s_nc_url_ta  = NULL;
static lv_obj_t *s_nc_user_ta = NULL;
static lv_obj_t *s_nc_pass_ta = NULL;
static lv_obj_t *s_nc_dir_ta  = NULL;
static lv_obj_t *s_nc_status  = NULL;

/* Sound widgets */
static lv_obj_t *s_snd_hdr_out = NULL;
static bool      s_last_hp_state = false;

/* Bluetooth widgets */
static lv_obj_t *s_bt_list   = NULL;
static lv_obj_t *s_bt_status = NULL;
static bool      s_bt_was_scanning = false;
static hal_bt_device_t s_bt_cache[HAL_BT_MAX_DEVICES];
static size_t s_bt_cache_n = 0;

/* Shared TZ & font tables */
static const char *s_tz_labels[] = { "UTC", "CST (UTC+8)", "JST (UTC+9)", "EST (UTC-5)", "PST (UTC-8)", "CET (UTC+1)" };
static const char *s_tz_values[] = { "UTC0", "CST-8", "JST-9", "EST5EDT", "PST8PDT", "CET-1CEST" };
#define TZ_COUNT (sizeof(s_tz_values) / sizeof(s_tz_values[0]))


static void render_nav_list(void);
static void render_tab(settings_tab_t tab);

static lv_obj_t *make_row_box(lv_obj_t *parent, int32_t pad_col)
{
    lv_obj_t *r = lv_obj_create(parent);
    lv_obj_remove_flag(r, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(r, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(r, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(r, 0, 0);
    lv_obj_set_style_radius(r, 0, 0);
    lv_obj_set_style_pad_all(r, 0, 0);
    lv_obj_set_flex_flow(r, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(r, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(r, pad_col, 0);
    return r;
}

static lv_obj_t *make_kv_line(lv_obj_t *parent, const char *key, const char *val,
                              bool focused, lv_event_cb_t cb, void *ud)
{
    lv_obj_t *row = g3k_ui_menu_row(parent, key, val, focused, false, 50, cb, ud);
    lv_group_t *g = hal_input_get_group();
    if (g) lv_group_remove_obj(row);
    return row;
}

/* ==================== 1. NETWORK ==================== */
static void on_ap_select(lv_event_t *e)
{
    const char *ssid = (const char *)lv_event_get_user_data(e);
    if (s_wifi_ssid_ta && ssid) {
        lv_textarea_set_text(s_wifi_ssid_ta, ssid);
    }
}

static void populate_wifi_list(void)
{
    if (!s_wifi_list) return;
    lv_obj_clean(s_wifi_list);

    static hal_wifi_ap_t aps[HAL_WIFI_MAX_APS];
    size_t n = hal_wifi_get_scan_results(aps, HAL_WIFI_MAX_APS);
    for (size_t i = 0; i < n; i++) {
        char rssi[24];
        snprintf(rssi, sizeof(rssi), "%d dBm", (int)aps[i].rssi);
        lv_obj_t *row = g3k_ui_menu_row(s_wifi_list,
                                        aps[i].ssid[0] ? aps[i].ssid : "<hidden>",
                                        rssi, false, false, 44,
                                        on_ap_select, (void *)aps[i].ssid);
        lv_group_t *g = hal_input_get_group();
        if (g) lv_group_remove_obj(row);
    }
}

static void on_wifi_toggle_click(lv_event_t *e)
{
    (void)e;
    g3k_state_lock();
    bool en = g3k_state_get()->wifi.enabled;
    g3k_state_unlock();
    hal_wifi_set_enabled(!en);
    render_tab(SET_TAB_NETWORK);
}

static void on_wifi_scan(lv_event_t *e)
{
    (void)e;
    if (hal_wifi_scan_start() == ESP_OK) {
        s_wifi_was_scanning = true;
        ui_shell_toast("Scanning...");
    } else {
        ui_shell_toast("Wi-Fi off");
    }
}

static void on_wifi_connect(lv_event_t *e)
{
    (void)e;
    const char *ssid = lv_textarea_get_text(s_wifi_ssid_ta);
    const char *pass = lv_textarea_get_text(s_wifi_pass_ta);
    if (!ssid || !ssid[0]) return;
    hal_wifi_connect(ssid, pass);
    ui_shell_toast("Connecting...");
}

static void on_wifi_disconnect(lv_event_t *e)
{
    (void)e;
    hal_wifi_disconnect();
    ui_shell_toast("Disconnected");
}

static void build_network_tab(lv_obj_t *p)
{
    const g3k_fonts_t *f = g3k_fonts_get();
    g3k_state_lock();
    g3k_wifi_state_t w = g3k_state_get()->wifi;
    g3k_state_unlock();

    char st[128];
    if (w.connected) snprintf(st, sizeof(st), "%.48s (%s  %d dBm)", w.ssid, w.ip_str, (int)w.rssi);
    else snprintf(st, sizeof(st), "%s", w.enabled ? "Disconnected" : "Off");

    g3k_ui_pane_hdr(p, "NETWORK", st, &s_wifi_status);
    if (s_wifi_status) {
        lv_obj_set_style_text_color(s_wifi_status, w.connected ? G3K_COL_SUCCESS : G3K_COL_TEXT_MUTED, 0);
    }

    make_kv_line(p, "Wi-Fi", w.enabled ? "On" : "Off", s_right_focused && s_right_idx == 0, on_wifi_toggle_click, NULL);

    lv_obj_t *form = g3k_ui_pane(p, G3K_COL_BG);
    lv_obj_set_size(form, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_remove_flag(form, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_pad_all(form, 16, 0);
    lv_obj_set_style_border_side(form, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_color(form, G3K_COL_BORDER, 0);
    lv_obj_set_style_border_width(form, 1, 0);
    lv_obj_set_flex_flow(form, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(form, 10, 0);

    lv_obj_t *fields = make_row_box(form, 10);
    s_wifi_ssid_ta = g3k_ui_input(fields, "SSID", false);
    lv_obj_set_flex_grow(s_wifi_ssid_ta, 1);
    lv_textarea_set_text(s_wifi_ssid_ta, w.ssid);

    s_wifi_pass_ta = g3k_ui_input(fields, "Password", true);
    lv_obj_set_flex_grow(s_wifi_pass_ta, 1);
    lv_textarea_set_text(s_wifi_pass_ta, w.password);

    lv_obj_t *acts = make_row_box(form, 10);
    lv_obj_set_flex_align(acts, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    g3k_ui_btn(acts, "Connect", G3K_COL_FOCUS_BG, on_wifi_connect, NULL);
    g3k_ui_btn_outline(acts, "Disconnect", on_wifi_disconnect, NULL);
    g3k_ui_btn_outline(acts, "Scan", on_wifi_scan, NULL);

    lv_obj_t *hdr2 = g3k_ui_pane_hdr(p, "NEARBY NETWORKS", "", NULL);
    (void)hdr2;
    (void)f;

    s_wifi_list = g3k_ui_pane(p, G3K_COL_SURFACE);
    lv_obj_set_size(s_wifi_list, LV_PCT(100), LV_PCT(100));
    lv_obj_set_flex_grow(s_wifi_list, 1);
    lv_obj_set_flex_flow(s_wifi_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_wifi_list, 0, 0);
    populate_wifi_list();
}

/* ==================== 2. DATE & TIME ==================== */
static void toggle_ntp(void)
{
    g3k_state_lock();
    bool next = !g3k_state_get()->settings.ntp_enabled;
    g3k_state_get()->settings.ntp_enabled = next;
    g3k_state_unlock();
    g3k_state_save_settings();
    if (next) hal_wifi_sync_ntp();
    render_tab(SET_TAB_DATETIME);
}

static void toggle_24h(void)
{
    g3k_state_lock();
    g3k_state_get()->settings.use_24h = !g3k_state_get()->settings.use_24h;
    g3k_state_unlock();
    g3k_state_save_settings();
    render_tab(SET_TAB_DATETIME);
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
    render_tab(SET_TAB_DATETIME);
}

static void cycle_tz(void) { adjust_tz(1); }

static void on_dt_row_click(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    s_right_focused = true;
    s_right_idx = idx;
    if (idx == 0) toggle_ntp();
    else if (idx == 1) toggle_24h();
    else if (idx == 2) cycle_tz();
    else if (idx == 3) { hal_wifi_sync_ntp(); ui_shell_toast("NTP Sync"); }
}

static void on_dt_apply(lv_event_t *e)
{
    (void)e;
    int y = 2026, mo = 1, d = 1, hh = 12, mm = 0;
    if (sscanf(lv_textarea_get_text(s_dt_date_ta), "%d-%d-%d", &y, &mo, &d) == 3 &&
        sscanf(lv_textarea_get_text(s_dt_time_ta), "%d:%d", &hh, &mm) == 2) {
        struct tm t = {0};
        t.tm_year = y - 1900;
        t.tm_mon  = mo - 1;
        t.tm_mday = d;
        t.tm_hour = hh;
        t.tm_min  = mm;
        hal_rtc_write(&t);
        ui_shell_toast("Saved");
    } else {
        ui_shell_toast("Invalid format");
    }
}

static void build_datetime_tab(lv_obj_t *p)
{
    g3k_state_lock();
    g3k_sys_settings_t st = g3k_state_get()->settings;
    g3k_state_unlock();

    const char *tz_lbl = st.timezone;
    for (size_t i = 0; i < TZ_COUNT; i++) {
        if (strcmp(st.timezone, s_tz_values[i]) == 0) { tz_lbl = s_tz_labels[i]; break; }
    }

    g3k_ui_pane_hdr(p, "DATE & TIME", "RX8130CE (OK)", NULL);

    make_kv_line(p, "NTP Sync", st.ntp_enabled ? "On" : "Off", s_right_focused && s_right_idx == 0, on_dt_row_click, (void *)0);
    make_kv_line(p, "24-Hour",  st.use_24h ? "On" : "Off",     s_right_focused && s_right_idx == 1, on_dt_row_click, (void *)1);
    make_kv_line(p, "Timezone", tz_lbl,                        s_right_focused && s_right_idx == 2, on_dt_row_click, (void *)2);
    make_kv_line(p, "Sync Now", "Enter",                       s_right_focused && s_right_idx == 3, on_dt_row_click, (void *)3);

    /* Manual clock set */
    time_t now = 0; struct tm tm_now = {0};
    time(&now); localtime_r(&now, &tm_now);
    char dstr[32], tstr[16];
    snprintf(dstr, sizeof(dstr), "%04d-%02d-%02d", tm_now.tm_year + 1900, tm_now.tm_mon + 1, tm_now.tm_mday);
    snprintf(tstr, sizeof(tstr), "%02d:%02d", tm_now.tm_hour, tm_now.tm_min);

    lv_obj_t *man = g3k_ui_pane(p, G3K_COL_BG);
    lv_obj_set_size(man, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_remove_flag(man, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_pad_all(man, 16, 0);
    lv_obj_set_flex_flow(man, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(man, 10, 0);

    s_dt_date_ta = g3k_ui_input(man, "YYYY-MM-DD", false);
    lv_obj_set_flex_grow(s_dt_date_ta, 1);
    lv_textarea_set_text(s_dt_date_ta, dstr);

    s_dt_time_ta = g3k_ui_input(man, "HH:MM", false);
    lv_obj_set_flex_grow(s_dt_time_ta, 1);
    lv_textarea_set_text(s_dt_time_ta, tstr);

    g3k_ui_btn(man, "Apply", G3K_COL_FOCUS_BG, on_dt_apply, NULL);
}

/* ==================== 3. DISPLAY ==================== */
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
    int next = (cur == 6) ? 9 : 6;
    g3k_state_get()->settings.font_delta = next;
    g3k_state_unlock();
    g3k_state_save_settings();
    g3k_fonts_set_delta(next);
    g3k_theme_set(g3k_theme_get());
    ui_shell_refresh_fonts();
}

static void adjust_brightness(int delta)
{
    g3k_state_lock();
    int br = g3k_state_get()->settings.brightness + delta;
    if (br < 10)  br = 10;
    if (br > 100) br = 100;
    g3k_state_get()->settings.brightness = br;
    g3k_state_unlock();
    bsp_display_brightness_set(br);
    g3k_state_save_settings();
    render_tab(SET_TAB_DISPLAY);
}

static void step_brightness(void)
{
    g3k_state_lock();
    int br = g3k_state_get()->settings.brightness;
    br = (br >= 100) ? 20 : (br + 10);
    if (br > 100) br = 100;
    g3k_state_get()->settings.brightness = br;
    g3k_state_unlock();
    bsp_display_brightness_set(br);
    g3k_state_save_settings();
    render_tab(SET_TAB_DISPLAY);
}

static void on_disp_row_click(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    s_right_focused = true;
    s_right_idx = idx;
    if (idx == 0) cycle_theme();
    else if (idx == 1) cycle_font_size();
    else if (idx == 2) step_brightness();
}

static void build_display_tab(lv_obj_t *p)
{
    g3k_state_lock();
    g3k_sys_settings_t st = g3k_state_get()->settings;
    g3k_state_unlock();

    const char *fname = (st.font_delta >= 9) ? "Large" : "Normal";
    char br[16];
    snprintf(br, sizeof(br), "%d%%", st.brightness);

    g3k_ui_pane_hdr(p, "DISPLAY", "1280x720", NULL);

    make_kv_line(p, "Theme",      g3k_theme_get() == G3K_THEME_GRAY ? "Gray" : "Aqua",
                 s_right_focused && s_right_idx == 0, on_disp_row_click, (void *)0);
    make_kv_line(p, "Font Size",  fname,
                 s_right_focused && s_right_idx == 1, on_disp_row_click, (void *)1);
    make_kv_line(p, "Brightness", br,
                 s_right_focused && s_right_idx == 2, on_disp_row_click, (void *)2);
}

/* ==================== 4. SOUND ==================== */
static void toggle_sound_enabled(void)
{
    g3k_state_lock();
    bool next = !g3k_state_get()->settings.sound_enabled;
    int vol = g3k_state_get()->settings.sound_volume;
    g3k_state_get()->settings.sound_enabled = next;
    g3k_state_unlock();
    g3k_state_save_settings();
    hal_audio_apply_settings(next, vol);
    if (next) hal_audio_play(HAL_SFX_CONFIRM);
    render_tab(SET_TAB_SOUND);
}

static void adjust_sound_volume(int delta)
{
    g3k_state_lock();
    int vol = g3k_state_get()->settings.sound_volume + delta;
    if (vol > 100) vol = 100;
    if (vol < 0)   vol = 0;
    bool en = g3k_state_get()->settings.sound_enabled;
    g3k_state_get()->settings.sound_volume = vol;
    g3k_state_unlock();
    g3k_state_save_settings();
    hal_audio_apply_settings(en, vol);
    if (en && vol > 0) hal_audio_play(HAL_SFX_NAV);
    render_tab(SET_TAB_SOUND);
}

static void on_sound_vol_slider(lv_event_t *e)
{
    int vol = (int)lv_slider_get_value(lv_event_get_target(e));
    g3k_state_lock();
    bool en = g3k_state_get()->settings.sound_enabled;
    g3k_state_get()->settings.sound_volume = vol;
    g3k_state_unlock();
    g3k_state_save_settings();
    hal_audio_apply_settings(en, vol);
    if (en && vol > 0) hal_audio_play(HAL_SFX_NAV);
    render_tab(SET_TAB_SOUND);
}

static void on_sound_row_click(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    s_right_focused = true;
    s_right_idx = idx;
    if (idx == 0) toggle_sound_enabled();
    else if (idx == 1) adjust_sound_volume(10);
    else if (idx == 3) hal_audio_play(HAL_SFX_CONFIRM);
}

static void build_sound_tab(lv_obj_t *p)
{
    g3k_state_lock();
    bool en = g3k_state_get()->settings.sound_enabled;
    int vol = g3k_state_get()->settings.sound_volume;
    g3k_state_unlock();

    bool hp = hal_audio_headphones_connected();
    s_last_hp_state = hp;
    g3k_ui_pane_hdr(p, "SOUND", hp ? "HEADPHONES" : "SPEAKER", &s_snd_hdr_out);

    char vol_s[16];
    snprintf(vol_s, sizeof(vol_s), "%d%%", vol);

    make_kv_line(p, "UI Sound",   en ? "On" : "Off", s_right_focused && s_right_idx == 0, on_sound_row_click, (void *)0);
    make_kv_line(p, "Volume",     vol_s,             s_right_focused && s_right_idx == 1, on_sound_row_click, (void *)1);
    make_kv_line(p, "Output",     hp ? "3.5mm Headphones" : "Speaker",
                 s_right_focused && s_right_idx == 2, on_sound_row_click, (void *)2);
    make_kv_line(p, "Test Sound", "Enter",           s_right_focused && s_right_idx == 3, on_sound_row_click, (void *)3);

    /* Touch slider for quick volume drag */
    lv_obj_t *sl_wrap = g3k_ui_pane(p, G3K_COL_BG);
    lv_obj_remove_flag(sl_wrap, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(sl_wrap, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_pad_all(sl_wrap, 20, 0);

    lv_obj_t *sl = lv_slider_create(sl_wrap);
    lv_obj_set_width(sl, LV_PCT(100));
    lv_obj_set_style_radius(sl, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(sl, 0, LV_PART_INDICATOR);
    lv_obj_set_style_radius(sl, 0, LV_PART_KNOB);
    lv_obj_set_style_bg_color(sl, G3K_COL_SURFACE_ALT, LV_PART_MAIN);
    lv_obj_set_style_bg_color(sl, G3K_COL_FOCUS_BG, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(sl, G3K_COL_FOCUS_BG, LV_PART_KNOB);
    lv_slider_set_range(sl, 0, 100);
    lv_slider_set_value(sl, vol, LV_ANIM_OFF);
    lv_obj_add_event_cb(sl, on_sound_vol_slider, LV_EVENT_RELEASED, NULL);
}

/* ==================== 5. USB-C ==================== */
static void toggle_usbc_mode(void)
{
    g3k_state_lock();
    uint8_t next = (g3k_state_get()->settings.usbc_mode == G3K_USBC_OTG_HOST)
                   ? G3K_USBC_SERIAL_JTAG : G3K_USBC_OTG_HOST;
    g3k_state_get()->settings.usbc_mode = next;
    g3k_state_unlock();
    g3k_state_save_settings();
    ui_shell_toast("Reboot to apply");
    render_tab(SET_TAB_USBC);
}

static void on_usbc_row_click(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    s_right_focused = true;
    s_right_idx = idx;
    if (idx == 0) toggle_usbc_mode();
    else if (idx == 2) esp_restart();
}

static void build_usbc_tab(lv_obj_t *p)
{
    g3k_state_lock();
    uint8_t mode = g3k_state_get()->settings.usbc_mode;
    g3k_peripherals_t periph = g3k_state_get()->periph;
    g3k_state_unlock();

    g3k_ui_pane_hdr(p, "USB & PERIPHERALS", mode == G3K_USBC_OTG_HOST ? "OTG HOST" : "SERIAL/JTAG", NULL);

    make_kv_line(p, "USB-C Mode",
                 mode == G3K_USBC_OTG_HOST ? "USB OTG Host" : "USB Serial/JTAG",
                 s_right_focused && s_right_idx == 0, on_usbc_row_click, (void *)0);
    make_kv_line(p, "USB-A Port", "USB 2.0 OTG High-Speed Host",
                 s_right_focused && s_right_idx == 1, on_usbc_row_click, (void *)1);
    make_kv_line(p, "Reboot", "Enter",
                 s_right_focused && s_right_idx == 2, on_usbc_row_click, (void *)2);

    /* Connected Peripherals section */
    int total = g3k_state_periph_total_count(&periph);
    char cnt_str[16];
    snprintf(cnt_str, sizeof(cnt_str), "%d", total);
    g3k_ui_pane_hdr(p, "CONNECTED PERIPHERALS", cnt_str, NULL);

    char num[16];
    if (periph.tab5_kbd_attached) {
        make_kv_line(p, "Tab5 Keyboard", "Connected", false, NULL, NULL);
    }
    if (periph.keyboard_count) {
        snprintf(num, sizeof(num), "%u", (unsigned)periph.keyboard_count);
        make_kv_line(p, "USB Keyboard", num, false, NULL, NULL);
    }
    if (periph.scanner_count) {
        snprintf(num, sizeof(num), "%u", (unsigned)periph.scanner_count);
        make_kv_line(p, "Barcode Scanner", num, false, NULL, NULL);
    }
    if (periph.mouse_count) {
        snprintf(num, sizeof(num), "%u", (unsigned)periph.mouse_count);
        make_kv_line(p, "USB Mouse", num, false, NULL, NULL);
    }
    if (periph.gamepad_count) {
        snprintf(num, sizeof(num), "%u", (unsigned)periph.gamepad_count);
        make_kv_line(p, "Game Controller", num, false, NULL, NULL);
    }
    if (periph.serial_count) {
        snprintf(num, sizeof(num), "%u", (unsigned)periph.serial_count);
        make_kv_line(p, "USB-RS232 / TTL", num, false, NULL, NULL);
    }
    if (periph.uvc_count) {
        snprintf(num, sizeof(num), "%u", (unsigned)periph.uvc_count);
        make_kv_line(p, "UVC Camera", num, false, NULL, NULL);
    }
    if (total == 0) {
        make_kv_line(p, "Status", "None", false, NULL, NULL);
    }
}

/* ==================== 5. LANGUAGE ==================== */
static void toggle_ime_scheme(void)
{
    g3k_ime_toggle_scheme();
    bool wb = (g3k_ime_get_cn_scheme() == G3K_IME_WB86);
    g3k_state_lock();
    g3k_state_get()->settings.ime_scheme = wb ? 1 : 0;
    g3k_state_unlock();
    g3k_state_save_settings();
    ui_shell_refresh_ime_ui();
    render_tab(SET_TAB_LANGUAGE);
}

static void on_ime_scheme_click(lv_event_t *e)
{
    (void)e;
    hal_audio_play(HAL_SFX_CONFIRM);
    toggle_ime_scheme();
}

static void build_language_tab(lv_obj_t *p)
{
    bool wb = (g3k_ime_get_cn_scheme() == G3K_IME_WB86);
    g3k_ui_pane_hdr(p, "LANGUAGE", "EN", NULL);
    make_kv_line(p, "UI Language", "English", s_right_focused && s_right_idx == 0, NULL, NULL);
    make_kv_line(p, "Chinese IME", wb ? "Wubi86 (五)" : "Pinyin (拼)",
                 s_right_focused && s_right_idx == 1, on_ime_scheme_click, NULL);
}

/* ==================== 6. SD CARD ==================== */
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
    render_tab(SET_TAB_SDCARD);
}

static void on_sd_row_click(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    s_right_focused = true;
    s_right_idx = idx;
    if (idx == 3) reload_sd_config();
    else if (idx == 4) toggle_sd_mount();
}

static void build_sdcard_tab(lv_obj_t *p)
{
    hal_sdcard_refresh_stats();
    g3k_state_lock();
    g3k_sdcard_state_t sd = g3k_state_get()->sdcard;
    g3k_state_unlock();

    g3k_ui_pane_hdr(p, "SD CARD", sd.mounted ? "MOUNTED" : "OFFLINE", NULL);

    make_kv_line(p, "Status", sd.mounted ? "Mounted (/sdcard)" : "Not Mounted",
                 s_right_focused && s_right_idx == 0, on_sd_row_click, (void *)0);

    char cap[64] = "-";
    if (sd.mounted) {
        uint64_t used = sd.total_mb > sd.free_mb ? (sd.total_mb - sd.free_mb) : 0;
        snprintf(cap, sizeof(cap), "%llu / %llu MB", (unsigned long long)used, (unsigned long long)sd.total_mb);
    }
    make_kv_line(p, "Capacity", cap,
                 s_right_focused && s_right_idx == 1, on_sd_row_click, (void *)1);
    make_kv_line(p, "Config File", g3k_sd_config_exists() ? G3K_CONFIG_PATH : "Not on SD",
                 s_right_focused && s_right_idx == 2, on_sd_row_click, (void *)2);
    make_kv_line(p, "Reload Config", "Enter",
                 s_right_focused && s_right_idx == 3, on_sd_row_click, (void *)3);
    make_kv_line(p, sd.mounted ? "Unmount" : "Mount", "Enter",
                 s_right_focused && s_right_idx == 4, on_sd_row_click, (void *)4);
}

/* ==================== 7. NEXTCLOUD ==================== */
static void save_nc_fields(void)
{
    if (!s_nc_url_ta) return;
    g3k_state_lock();
    g3k_nextcloud_state_t *nc = &g3k_state_get()->nextcloud;
    strncpy(nc->url, lv_textarea_get_text(s_nc_url_ta), sizeof(nc->url) - 1);
    strncpy(nc->username, lv_textarea_get_text(s_nc_user_ta), sizeof(nc->username) - 1);
    strncpy(nc->password, lv_textarea_get_text(s_nc_pass_ta), sizeof(nc->password) - 1);
    strncpy(nc->remote_dir, lv_textarea_get_text(s_nc_dir_ta), sizeof(nc->remote_dir) - 1);
    if (nc->url[0] && nc->status == G3K_NC_UNCONFIGURED) nc->status = G3K_NC_IDLE;
    g3k_state_unlock();
    g3k_state_save_nextcloud();
}

static void on_nc_save(lv_event_t *e) { (void)e; save_nc_fields(); ui_shell_toast("Saved"); }
static void on_nc_test(lv_event_t *e) { (void)e; save_nc_fields(); g3k_nextcloud_test_async(); }
static void on_nc_sync(lv_event_t *e) { (void)e; save_nc_fields(); g3k_nextcloud_sync_async(); }

static void build_nextcloud_tab(lv_obj_t *p)
{
    g3k_state_lock();
    g3k_nextcloud_state_t nc = g3k_state_get()->nextcloud;
    g3k_state_unlock();

    g3k_ui_pane_hdr(p, "NEXTCLOUD", nc.last_sync_msg, &s_nc_status);

    lv_obj_t *form = g3k_ui_pane(p, G3K_COL_BG);
    lv_obj_set_size(form, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_remove_flag(form, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_pad_all(form, 16, 0);
    lv_obj_set_flex_flow(form, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(form, 12, 0);

    s_nc_url_ta = g3k_ui_input(form, "https://cloud.example.com", false);
    lv_obj_set_width(s_nc_url_ta, LV_PCT(100));
    lv_textarea_set_text(s_nc_url_ta, nc.url);

    lv_obj_t *r = make_row_box(form, 10);
    s_nc_user_ta = g3k_ui_input(r, "Username", false);
    lv_obj_set_flex_grow(s_nc_user_ta, 1);
    lv_textarea_set_text(s_nc_user_ta, nc.username);

    s_nc_pass_ta = g3k_ui_input(r, "App Password", true);
    lv_obj_set_flex_grow(s_nc_pass_ta, 1);
    lv_textarea_set_text(s_nc_pass_ta, nc.password);

    s_nc_dir_ta = g3k_ui_input(form, "/Gadget3000", false);
    lv_obj_set_width(s_nc_dir_ta, LV_PCT(100));
    lv_textarea_set_text(s_nc_dir_ta, nc.remote_dir);

    lv_obj_t *acts = make_row_box(form, 10);
    lv_obj_set_flex_align(acts, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    g3k_ui_btn(acts, "Save", G3K_COL_FOCUS_BG, on_nc_save, NULL);
    g3k_ui_btn_outline(acts, "Test", on_nc_test, NULL);
    g3k_ui_btn_outline(acts, "Sync", on_nc_sync, NULL);
}

/* ==================== 8. BLUETOOTH ==================== */
static void on_bt_dev_click(lv_event_t *e)
{
    size_t idx = (size_t)(uintptr_t)lv_event_get_user_data(e);
    if (idx < s_bt_cache_n) {
        hal_bt_connect(&s_bt_cache[idx]);
        ui_shell_toast("Connecting...");
    }
}

static void populate_bt_list(void)
{
    if (!s_bt_list) return;
    lv_obj_clean(s_bt_list);
    s_bt_cache_n = hal_bt_get_devices(s_bt_cache, HAL_BT_MAX_DEVICES);

    for (size_t i = 0; i < s_bt_cache_n; i++) {
        char name[64], rssi[16];
        if (s_bt_cache[i].name[0]) {
            snprintf(name, sizeof(name), "%.39s%s", s_bt_cache[i].name, s_bt_cache[i].has_nus ? " [UART]" : "");
        } else {
            snprintf(name, sizeof(name), "%02X:%02X:%02X:%02X:%02X:%02X",
                     s_bt_cache[i].addr[5], s_bt_cache[i].addr[4], s_bt_cache[i].addr[3],
                     s_bt_cache[i].addr[2], s_bt_cache[i].addr[1], s_bt_cache[i].addr[0]);
        }
        snprintf(rssi, sizeof(rssi), "%d dBm", (int)s_bt_cache[i].rssi);
        lv_obj_t *row = g3k_ui_menu_row(s_bt_list, name, rssi, false, false, 44,
                                        on_bt_dev_click, (void *)(uintptr_t)i);
        lv_group_t *g = hal_input_get_group();
        if (g) lv_group_remove_obj(row);
    }
}

static void on_bt_row_click(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    s_right_focused = true;
    s_right_idx = idx;
    if (idx == 0) {
        g3k_state_lock();
        bool en = g3k_state_get()->bt.enabled;
        g3k_state_unlock();
        hal_bt_set_enabled(!en);
        render_tab(SET_TAB_BLUETOOTH);
    } else if (idx == 1) {
        if (!hal_bt_is_enabled()) hal_bt_set_enabled(true);
        if (hal_bt_scan_start() == ESP_OK) {
            render_tab(SET_TAB_BLUETOOTH);
            ui_shell_toast("Scanning...");
        } else {
            ui_shell_toast("BT init failed");
        }
    } else if (idx == 2) {
        hal_bt_disconnect();
        ui_shell_toast("Disconnected");
    }
}

static void build_bluetooth_tab(lv_obj_t *p)
{
    g3k_state_lock();
    g3k_bt_state_t bt = g3k_state_get()->bt;
    g3k_state_unlock();

    g3k_ui_pane_hdr(p, "BLUETOOTH", bt.connected ? bt.peer_name : (bt.enabled ? "IDLE" : "OFF"), &s_bt_status);

    make_kv_line(p, "Bluetooth", bt.enabled ? "On" : "Off", s_right_focused && s_right_idx == 0, on_bt_row_click, (void *)0);
    make_kv_line(p, "Scan BLE",  "Enter",                   s_right_focused && s_right_idx == 1, on_bt_row_click, (void *)1);
    make_kv_line(p, "UART Peer", bt.connected ? bt.peer_name : "None", s_right_focused && s_right_idx == 2, on_bt_row_click, (void *)2);

    g3k_ui_pane_hdr(p, "DEVICES", "", NULL);
    s_bt_list = g3k_ui_pane(p, G3K_COL_SURFACE);
    lv_obj_set_size(s_bt_list, LV_PCT(100), LV_PCT(100));
    lv_obj_set_flex_grow(s_bt_list, 1);
    lv_obj_set_flex_flow(s_bt_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_bt_list, 0, 0);
    populate_bt_list();
}

/* ==================== 9. ABOUT ==================== */
static void on_about_row_click(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    s_right_focused = true;
    s_right_idx = idx;
    if (idx == 4) hal_launcher_return();
}

static void build_about_tab(lv_obj_t *p)
{
    g3k_state_lock();
    g3k_battery_state_t b = g3k_state_get()->battery;
    g3k_state_unlock();

    g3k_ui_pane_hdr(p, "ABOUT", G3K_APP_VERSION, NULL);

    char mem[64], bat[64];
    size_t psram_free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024;
    size_t int_free   = heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024;
    snprintf(mem, sizeof(mem), "PSRAM %u KB / SRAM %u KB", (unsigned)psram_free, (unsigned)int_free);

    if (b.present) {
        snprintf(bat, sizeof(bat), "%.2f V (%d%%)", b.voltage_v, b.percent);
    } else {
        snprintf(bat, sizeof(bat), "USB Power");
    }

    make_kv_line(p, "Device",   G3K_APP_NAME " " G3K_APP_VERSION, s_right_focused && s_right_idx == 0, on_about_row_click, (void *)0);
    make_kv_line(p, "Hardware", G3K_HW_TARGET,                    s_right_focused && s_right_idx == 1, on_about_row_click, (void *)1);
    make_kv_line(p, "Memory",   mem,                              s_right_focused && s_right_idx == 2, on_about_row_click, (void *)2);
    make_kv_line(p, "Power",    bat,                              s_right_focused && s_right_idx == 3, on_about_row_click, (void *)3);
    make_kv_line(p, "Return to Tab5Launcher", "Enter",            s_right_focused && s_right_idx == 4, on_about_row_click, (void *)4);
}

/* ==================== ROUTING & KEYBOARD ==================== */
static int right_item_count(settings_tab_t tab)
{
    switch (tab) {
    case SET_TAB_NETWORK:   return 1;
    case SET_TAB_DATETIME:  return 4;
    case SET_TAB_DISPLAY:   return 3;
    case SET_TAB_SOUND:     return 4;
    case SET_TAB_USBC:      return 3;
    case SET_TAB_LANGUAGE:  return 2;
    case SET_TAB_SDCARD:    return 5;
    case SET_TAB_NEXTCLOUD: return 0;
    case SET_TAB_BLUETOOTH: return 3;
    case SET_TAB_ABOUT:     return 5;
    default:                return 0;
    }
}

static void activate_right_item(void)
{
    switch (s_active_tab) {
    case SET_TAB_NETWORK:
        if (s_right_idx == 0) on_wifi_toggle_click(NULL);
        break;
    case SET_TAB_DATETIME:
        if (s_right_idx == 0) toggle_ntp();
        else if (s_right_idx == 1) toggle_24h();
        else if (s_right_idx == 2) cycle_tz();
        else if (s_right_idx == 3) { hal_wifi_sync_ntp(); ui_shell_toast("NTP Sync"); }
        break;
    case SET_TAB_DISPLAY:
        if (s_right_idx == 0) cycle_theme();
        else if (s_right_idx == 1) cycle_font_size();
        else if (s_right_idx == 2) step_brightness();
        break;
    case SET_TAB_SOUND:
        if (s_right_idx == 0) toggle_sound_enabled();
        else if (s_right_idx == 1) adjust_sound_volume(10);
        else if (s_right_idx == 3) hal_audio_play(HAL_SFX_CONFIRM);
        break;
    case SET_TAB_USBC:
        if (s_right_idx == 0) toggle_usbc_mode();
        else if (s_right_idx == 2) esp_restart();
        break;
    case SET_TAB_SDCARD:
        if (s_right_idx == 3) reload_sd_config();
        else if (s_right_idx == 4) toggle_sd_mount();
        break;
    case SET_TAB_LANGUAGE:
        if (s_right_idx == 1) toggle_ime_scheme();
        break;
    case SET_TAB_BLUETOOTH:
        if (s_right_idx == 0) {
            g3k_state_lock();
            bool en = g3k_state_get()->bt.enabled;
            g3k_state_unlock();
            hal_bt_set_enabled(!en);
            render_tab(SET_TAB_BLUETOOTH);
        } else if (s_right_idx == 1) {
            if (!hal_bt_is_enabled()) hal_bt_set_enabled(true);
            if (hal_bt_scan_start() == ESP_OK) {
                render_tab(SET_TAB_BLUETOOTH);
                ui_shell_toast("Scanning...");
            } else {
                ui_shell_toast("BT init failed");
            }
        } else if (s_right_idx == 2) {
            hal_bt_disconnect();
        }
        break;
    case SET_TAB_ABOUT:
        if (s_right_idx == 4) hal_launcher_return();
        break;
    default:
        break;
    }
}

static void on_nav_click(lv_event_t *e)
{
    settings_tab_t tab = (settings_tab_t)(uintptr_t)lv_event_get_user_data(e);
    hal_audio_play(HAL_SFX_NAV);
    s_right_focused = false;
    s_right_idx = 0;
    render_tab(tab);
    render_nav_list();
}

static void render_nav_list(void)
{
    if (!s_nav_list) return;
    lv_obj_clean(s_nav_list);
    lv_group_t *g = hal_input_get_group();

    for (int i = 0; i < SET_TAB_COUNT; i++) {
        bool is_cur = (i == (int)s_active_tab);
        bool foc    = is_cur && !s_right_focused;
        bool sel    = is_cur && s_right_focused;
        lv_obj_t *row = g3k_ui_menu_row(s_nav_list, s_tab_names[i], "",
                                        foc, sel, 52, on_nav_click, (void *)(uintptr_t)i);
        if (g) lv_group_remove_obj(row);
        if (is_cur) lv_obj_scroll_to_view(row, LV_ANIM_OFF);
    }
}

static void render_tab(settings_tab_t tab)
{
    s_active_tab = tab;
    int cnt = right_item_count(tab);
    if (cnt > 0 && s_right_idx >= cnt) s_right_idx = 0;

    s_wifi_ssid_ta = s_wifi_pass_ta = s_wifi_list = s_wifi_status = NULL;
    s_dt_date_ta = s_dt_time_ta = NULL;
    s_snd_hdr_out = NULL;
    s_nc_url_ta = s_nc_user_ta = s_nc_pass_ta = s_nc_dir_ta = s_nc_status = NULL;
    s_bt_list = s_bt_status = NULL;

    lv_obj_clean(s_pane);

    switch (tab) {
    case SET_TAB_NETWORK:   build_network_tab(s_pane); break;
    case SET_TAB_DATETIME:  build_datetime_tab(s_pane); break;
    case SET_TAB_DISPLAY:   build_display_tab(s_pane); break;
    case SET_TAB_SOUND:     build_sound_tab(s_pane); break;
    case SET_TAB_USBC:      build_usbc_tab(s_pane); break;
    case SET_TAB_LANGUAGE:  build_language_tab(s_pane); break;
    case SET_TAB_SDCARD:    build_sdcard_tab(s_pane); break;
    case SET_TAB_NEXTCLOUD: build_nextcloud_tab(s_pane); break;
    case SET_TAB_BLUETOOTH: build_bluetooth_tab(s_pane); break;
    case SET_TAB_ABOUT:     build_about_tab(s_pane); break;
    default: break;
    }
    ui_shell_blur_input();
}

static bool adjust_right_item(int delta)
{
    if (!s_right_focused) return false;
    switch (s_active_tab) {
    case SET_TAB_DATETIME:
        if (s_right_idx == 0) { toggle_ntp(); hal_audio_play(HAL_SFX_NAV); return true; }
        if (s_right_idx == 1) { toggle_24h(); hal_audio_play(HAL_SFX_NAV); return true; }
        if (s_right_idx == 2) { adjust_tz(delta); hal_audio_play(HAL_SFX_NAV); return true; }
        break;
    case SET_TAB_DISPLAY:
        if (s_right_idx == 0) { cycle_theme(); hal_audio_play(HAL_SFX_NAV); return true; }
        if (s_right_idx == 1) {
            g3k_state_lock();
            int cur = g3k_state_get()->settings.font_delta;
            g3k_state_unlock();
            int want = (delta > 0) ? 9 : 6;
            if (cur != want) { cycle_font_size(); hal_audio_play(HAL_SFX_NAV); }
            return true;
        }
        if (s_right_idx == 2) { adjust_brightness(delta * 10); hal_audio_play(HAL_SFX_NAV); return true; }
        break;
    case SET_TAB_SOUND:
        if (s_right_idx == 0) { toggle_sound_enabled(); return true; }
        if (s_right_idx == 1) { adjust_sound_volume(delta * 10); return true; }
        break;
    case SET_TAB_USBC:
        if (s_right_idx == 0) { toggle_usbc_mode(); hal_audio_play(HAL_SFX_NAV); return true; }
        break;
    case SET_TAB_LANGUAGE:
        if (s_right_idx == 1) { toggle_ime_scheme(); hal_audio_play(HAL_SFX_NAV); return true; }
        break;
    default:
        break;
    }
    return false;
}

static bool settings_key_cb(uint32_t lv_key, uint8_t mod, uint8_t hid, void *ctx)
{
    (void)mod; (void)hid; (void)ctx;
    int cnt = right_item_count(s_active_tab);

    /* Universal '[' (decrease) and ']' (increase) value adjustment */
    if (lv_key == '[') {
        if (adjust_right_item(-1)) return true;
    }
    if (lv_key == ']') {
        if (adjust_right_item(1)) return true;
    }

    if (lv_key == LV_KEY_RIGHT || lv_key == '+' || lv_key == '=') {
        if (s_right_focused && (lv_key == '+' || lv_key == '=')) {
            if (adjust_right_item(1)) return true;
        }
        if (lv_key == LV_KEY_RIGHT && !s_right_focused && cnt > 0) {
            hal_audio_play(HAL_SFX_NAV);
            s_right_focused = true;
            s_right_idx = 0;
            render_nav_list();
            render_tab(s_active_tab);
        }
        return true;
    }
    if (lv_key == '-' || lv_key == '_') {
        if (adjust_right_item(-1)) return true;
    }
    if (lv_key == LV_KEY_LEFT) {
        if (s_right_focused) {
            hal_audio_play(HAL_SFX_BACK);
            s_right_focused = false;
            render_nav_list();
            render_tab(s_active_tab);
        }
        return true;
    }
    if (lv_key == LV_KEY_ESC) {
        if (s_right_focused) {
            hal_audio_play(HAL_SFX_BACK);
            s_right_focused = false;
            render_nav_list();
            render_tab(s_active_tab);
            return true;
        }
        return false; /* Let shell go Home */
    }
    if (lv_key == LV_KEY_DOWN) {
        hal_audio_play(HAL_SFX_NAV);
        if (!s_right_focused) {
            s_active_tab = (settings_tab_t)(((int)s_active_tab + 1) % SET_TAB_COUNT);
            s_right_idx = 0;
            render_nav_list();
            render_tab(s_active_tab);
        } else if (cnt > 0) {
            s_right_idx = (s_right_idx + 1) % cnt;
            render_tab(s_active_tab);
        }
        return true;
    }
    if (lv_key == LV_KEY_UP) {
        hal_audio_play(HAL_SFX_NAV);
        if (!s_right_focused) {
            s_active_tab = (settings_tab_t)(((int)s_active_tab - 1 + SET_TAB_COUNT) % SET_TAB_COUNT);
            s_right_idx = 0;
            render_nav_list();
            render_tab(s_active_tab);
        } else if (cnt > 0) {
            s_right_idx = (s_right_idx - 1 + cnt) % cnt;
            render_tab(s_active_tab);
        }
        return true;
    }
    if (lv_key == LV_KEY_ENTER) {
        if (!s_right_focused && cnt > 0) {
            hal_audio_play(HAL_SFX_CONFIRM);
            s_right_focused = true;
            s_right_idx = 0;
            render_nav_list();
            render_tab(s_active_tab);
        } else if (s_right_focused) {
            if (!(s_active_tab == SET_TAB_SOUND && (s_right_idx == 0 || s_right_idx == 1 || s_right_idx == 3))) {
                hal_audio_play(HAL_SFX_CONFIRM);
            }
            activate_right_item();
        }
        return true;
    }
    return false;
}

static void settings_poll_cb(lv_timer_t *t)
{
    (void)t;
    g3k_state_lock();
    g3k_wifi_state_t wifi    = g3k_state_get()->wifi;
    g3k_nextcloud_state_t nc = g3k_state_get()->nextcloud;
    g3k_bt_state_t bt        = g3k_state_get()->bt;
    g3k_state_unlock();

    if (s_active_tab == SET_TAB_NETWORK && s_wifi_status) {
        char st[128];
        if (wifi.connected) snprintf(st, sizeof(st), "%.48s (%s  %d dBm)", wifi.ssid, wifi.ip_str, (int)wifi.rssi);
        else snprintf(st, sizeof(st), "%s", wifi.enabled ? "Disconnected" : "Off");
        lv_label_set_text(s_wifi_status, st);
        lv_obj_set_style_text_color(s_wifi_status, wifi.connected ? G3K_COL_SUCCESS : G3K_COL_TEXT_MUTED, 0);
        if (s_wifi_was_scanning && !hal_wifi_is_scanning()) {
            s_wifi_was_scanning = false;
            populate_wifi_list();
        }
    } else if (s_active_tab == SET_TAB_NEXTCLOUD && s_nc_status) {
        lv_label_set_text(s_nc_status, nc.last_sync_msg);
        lv_color_t c = G3K_COL_TEXT_MUTED;
        if (nc.status == G3K_NC_SYNCED) c = G3K_COL_SUCCESS;
        else if (nc.status == G3K_NC_ERROR) c = G3K_COL_DANGER;
        else if (nc.status == G3K_NC_SYNCING) c = G3K_COL_WARN;
        lv_obj_set_style_text_color(s_nc_status, c, 0);
    } else if (s_active_tab == SET_TAB_SOUND && s_snd_hdr_out) {
        bool hp = hal_audio_headphones_connected();
        if (hp != s_last_hp_state) {
            s_last_hp_state = hp;
            render_tab(SET_TAB_SOUND);
        }
    } else if (s_active_tab == SET_TAB_BLUETOOTH && s_bt_status) {
        lv_label_set_text(s_bt_status, bt.connected ? bt.peer_name : (bt.scanning ? "SCANNING" : (bt.enabled ? "IDLE" : "OFF")));
        if (bt.scanning || s_bt_was_scanning) {
            populate_bt_list();
        }
        s_bt_was_scanning = bt.scanning;
    }
}

void app_settings_create(lv_obj_t *parent)
{
    if (!ui_shell_is_refreshing()) {
        if (s_next_tab >= 0 && s_next_tab < SET_TAB_COUNT) {
            s_active_tab = (settings_tab_t)s_next_tab;
            s_right_focused = true;
            s_right_idx = 0;
        } else {
            s_active_tab = SET_TAB_NETWORK;
            s_right_focused = false;
            s_right_idx = 0;
        }
        s_next_tab = -1;
    }

    const g3k_hint_t hints[] = {
        { "Up/Down",    "Move" },
        { "Left/Right", "Pane" },
        { "[/]",        "Adjust" },
        { "Enter",      "Select" },
        { "Esc",        "Exit" },
    };
    ui_shell_set_hints(hints, sizeof(hints) / sizeof(hints[0]));

    lv_obj_t *root = g3k_ui_pane(parent, G3K_COL_BG);
    lv_obj_set_size(root, LV_PCT(100), LV_PCT(100));
    lv_obj_remove_flag(root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(root, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(root, 0, 0);

    /* Left categories pane (300px) */
    lv_obj_t *left = g3k_ui_pane(root, G3K_COL_SURFACE);
    lv_obj_set_size(left, 300, LV_PCT(100));
    lv_obj_remove_flag(left, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_border_side(left, LV_BORDER_SIDE_RIGHT, 0);
    lv_obj_set_style_border_color(left, G3K_COL_BORDER, 0);
    lv_obj_set_style_border_width(left, 1, 0);
    lv_obj_set_flex_flow(left, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(left, 0, 0);

    g3k_ui_pane_hdr(left, "CATEGORIES", "10", NULL);

    s_nav_list = g3k_ui_pane(left, G3K_COL_SURFACE);
    lv_obj_set_size(s_nav_list, LV_PCT(100), LV_PCT(100));
    lv_obj_set_flex_grow(s_nav_list, 1);
    lv_obj_set_flex_flow(s_nav_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_nav_list, 0, 0);

    /* Right detail pane */
    s_pane = g3k_ui_pane(root, G3K_COL_BG);
    lv_obj_set_flex_grow(s_pane, 1);
    lv_obj_set_height(s_pane, LV_PCT(100));
    lv_obj_set_flex_flow(s_pane, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_pane, 0, 0);

    render_nav_list();
    render_tab(s_active_tab);

    ui_shell_set_app_key_cb(settings_key_cb, NULL);
    s_poll_timer = lv_timer_create(settings_poll_cb, 800, NULL);
}

void app_settings_destroy(void)
{
    if (s_poll_timer) {
        lv_timer_delete(s_poll_timer);
        s_poll_timer = NULL;
    }
    s_nav_list = NULL;
    s_pane = NULL;
    s_wifi_ssid_ta = s_wifi_pass_ta = s_wifi_list = s_wifi_status = NULL;
    s_dt_date_ta = s_dt_time_ta = NULL;
    s_snd_hdr_out = NULL;
    s_nc_url_ta = s_nc_user_ta = s_nc_pass_ta = s_nc_dir_ta = s_nc_status = NULL;
    s_bt_list = s_bt_status = NULL;
    s_wifi_was_scanning = false;
    s_bt_cache_n = 0;
    if (!ui_shell_is_refreshing()) {
        s_active_tab = SET_TAB_NETWORK;
        s_right_focused = false;
        s_right_idx = 0;
    }
}
