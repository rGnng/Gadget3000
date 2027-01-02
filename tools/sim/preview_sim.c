/*
 * Gadget3000 Host Preview Simulator (LVGL 9.6.1 + TinyTTF)
 * Renders real UI screens at native 1280x720 with realistic mock data
 * into raw RGBA frames for tools/gen_ui_contact_sheets.py.
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>

#include "lvgl.h"
#include "app_config.h"
#include "core/sys_state.h"
#include "core/fonts.h"
#include "core/theme.h"
#include "core/ime.h"
#include "core/caldav.h"
#include "core/nextcloud.h"
#include "core/timer_svc.h"
#include "core/ssh_key.h"
#include "core/screenshot.h"
#include "hal/hal_input.h"
#include "hal/hal_power.h"
#include "hal/hal_audio.h"
#include "hal/hal_sdcard.h"
#include "hal/hal_bt.h"
#include "hal/hal_usb.h"
#include "hal/hal_launcher.h"
#include "ui/ui_shell.h"
#include "ui/ui_launcher.h"
#include "apps/app_markdown.h"
#include "apps/app_files.h"
#include "apps/app_todo.h"
#include "apps/app_weather.h"
#include "apps/app_dict.h"
#include "apps/app_calendar.h"
#include "apps/app_calc.h"
#include "apps/app_netdiag.h"
#include "apps/app_timer.h"
#include "apps/app_alarm.h"
#include "apps/app_worldclock.h"
#include "apps/app_settings.h"
#include "apps/app_serial.h"
#include "apps/app_ssh.h"
#include "apps/app_uvc.h"
#include "apps/app_video.h"
#include "apps/app_kvm.h"
#include "apps/app_elf.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_netif.h"
#include "esp_wifi.h"

extern void sim_netdiag_populate_mock(void);

/* ==================== FRAMEBUFFER CAPTURE ==================== */
static uint32_t s_fb[G3K_SCREEN_W * G3K_SCREEN_H];
static hal_key_intercept_cb_t s_intercept_cb = NULL;
static void *s_intercept_ctx = NULL;
static uint32_t s_tick_ms = 1000;

static uint32_t sim_tick_cb(void) { return s_tick_ms; }

static void sim_flush_cb(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map)
{
    (void)area;
    (void)px_map;
    lv_display_flush_ready(disp);
}

static void sim_pump(int steps, uint32_t step_ms)
{
    for (int i = 0; i < steps; i++) {
        s_tick_ms += step_ms;
        lv_timer_handler();
    }
    lv_refr_now(NULL);
}

static void save_rgba(const char *path)
{
    /* LVGL ARGB8888 in little-endian memory is [B, G, R, A]; convert to RGBA */
    static uint8_t rgba[G3K_SCREEN_W * G3K_SCREEN_H * 4];
    for (size_t i = 0; i < (size_t)(G3K_SCREEN_W * G3K_SCREEN_H); i++) {
        uint32_t p = s_fb[i];
        rgba[i * 4 + 0] = (uint8_t)((p >> 16) & 0xFF);
        rgba[i * 4 + 1] = (uint8_t)((p >> 8) & 0xFF);
        rgba[i * 4 + 2] = (uint8_t)(p & 0xFF);
        rgba[i * 4 + 3] = 0xFF;
    }
    FILE *fp = fopen(path, "wb");
    if (!fp) {
        fprintf(stderr, "Failed to write %s\n", path);
        exit(1);
    }
    fwrite(rgba, 1, sizeof(rgba), fp);
    fclose(fp);
}

/* ==================== HOST FONT LOADER (REAL EMBEDDED TTFS) ==================== */
typedef struct {
    uint8_t *data;
    size_t   size;
} ttf_buf_t;

static ttf_buf_t s_ttf_reg, s_ttf_semi, s_ttf_mono, s_ttf_cjk;
static g3k_fonts_t s_fonts;
static int s_font_delta = 9;

static ttf_buf_t load_file(const char *path)
{
    ttf_buf_t b = {0};
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        fprintf(stderr, "Missing font file: %s\n", path);
        exit(1);
    }
    fseek(fp, 0, SEEK_END);
    long sz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    b.data = malloc((size_t)sz);
    b.size = fread(b.data, 1, (size_t)sz, fp);
    fclose(fp);
    return b;
}

static lv_font_t *make_ttf(const ttf_buf_t *b, int px, size_t cache, const lv_font_t *fb)
{
    if (px < 10) px = 10;
    if (px > 120) px = 120;
    lv_font_t *f = lv_tiny_ttf_create_data_ex(b->data, b->size, (int32_t)px, LV_FONT_KERNING_NORMAL, cache);
    if (!f) return (lv_font_t *)fb;
    f->fallback = fb;
    return f;
}

esp_err_t g3k_fonts_init(int delta_px)
{
    s_font_delta = delta_px;
    const lv_font_t *fb_sm = (delta_px >= 12) ? &lv_font_montserrat_20 : &lv_font_montserrat_16;
    const lv_font_t *fb_md = (delta_px >= 12) ? &lv_font_montserrat_24 : &lv_font_montserrat_20;
    s_fonts.cjk_sm = make_ttf(&s_ttf_cjk,  15 + delta_px, 256 * 1024, fb_sm);
    s_fonts.cjk_md = make_ttf(&s_ttf_cjk,  18 + delta_px, 192 * 1024, fb_md);
    s_fonts.cjk_lg = make_ttf(&s_ttf_cjk,  22 + delta_px,  96 * 1024, &lv_font_montserrat_24);

    s_fonts.ui_xs      = make_ttf(&s_ttf_reg,  13 + delta_px,  64 * 1024, s_fonts.cjk_sm);
    s_fonts.ui_sm      = make_ttf(&s_ttf_reg,  15 + delta_px,  64 * 1024, s_fonts.cjk_sm);
    s_fonts.ui_md      = make_ttf(&s_ttf_reg,  18 + delta_px,  64 * 1024, s_fonts.cjk_md);
    s_fonts.ui_bold_sm = make_ttf(&s_ttf_semi, 15 + delta_px,  64 * 1024, s_fonts.cjk_sm);
    s_fonts.ui_bold_md = make_ttf(&s_ttf_semi, 18 + delta_px,  64 * 1024, s_fonts.cjk_md);
    s_fonts.ui_lg      = make_ttf(&s_ttf_semi, 22 + delta_px,  64 * 1024, s_fonts.cjk_lg);
    s_fonts.ui_xl      = make_ttf(&s_ttf_semi, 30 + delta_px,  64 * 1024, s_fonts.cjk_lg);

    s_fonts.mono_sm    = make_ttf(&s_ttf_mono, 14 + delta_px, 128 * 1024, s_fonts.cjk_sm);
    s_fonts.mono_md    = make_ttf(&s_ttf_mono, 16 + delta_px,  64 * 1024, s_fonts.cjk_md);
    s_fonts.sym_md     = &lv_font_montserrat_20;
    s_fonts.sym_lg     = &lv_font_montserrat_24;
    s_fonts.term_mono  = s_fonts.mono_sm;
    s_fonts.term_cell_w = 12;
    return 0;
}

esp_err_t g3k_fonts_set_delta(int d) { return g3k_fonts_init(d); }
bool g3k_fonts_has_sd_ttf(void) { return true; }
void g3k_fonts_release_old(void) {}
const g3k_fonts_t *g3k_fonts_get(void) { return &s_fonts; }
int g3k_fonts_get_delta(void) { return s_font_delta; }

bool g3k_fonts_create_editor_set(g3k_editor_fonts_t *out, int zoom_delta)
{
    int d = s_font_delta + zoom_delta;
    memset(out, 0, sizeof(*out));
    out->mono_px    = 16 + d;
    out->cjk_sm     = make_ttf(&s_ttf_cjk,  15 + d, 128 * 1024, &lv_font_montserrat_16);
    out->cjk_md     = make_ttf(&s_ttf_cjk,  18 + d, 128 * 1024, &lv_font_montserrat_20);
    out->cjk_lg     = make_ttf(&s_ttf_cjk,  22 + d,  96 * 1024, &lv_font_montserrat_24);
    out->mono_sm    = make_ttf(&s_ttf_mono, 14 + d, 128 * 1024, out->cjk_sm);
    out->mono_md    = make_ttf(&s_ttf_mono, 16 + d, 128 * 1024, out->cjk_md);
    out->ui_md      = make_ttf(&s_ttf_reg,  18 + d, 128 * 1024, out->cjk_md);
    out->ui_bold_sm = make_ttf(&s_ttf_semi, 15 + d,  64 * 1024, out->cjk_sm);
    out->ui_bold_md = make_ttf(&s_ttf_semi, 18 + d,  64 * 1024, out->cjk_md);
    out->ui_lg      = make_ttf(&s_ttf_semi, 24 + d,  64 * 1024, out->cjk_lg);
    return true;
}

void g3k_fonts_destroy_editor_set(g3k_editor_fonts_t *set) { (void)set; }
bool g3k_fonts_create_jp_set_from_buf(g3k_jp_fonts_t *out, uint8_t *buf, size_t sz) { (void)out; (void)sz; free(buf); return false; }
void g3k_fonts_destroy_jp_set(g3k_jp_fonts_t *set) { (void)set; }

lv_font_t *g3k_fonts_create_mono_px(int px, size_t cache_bytes)
{
    return make_ttf(&s_ttf_mono, px, cache_bytes, &lv_font_montserrat_24);
}
void g3k_fonts_destroy_font(lv_font_t *font) { (void)font; }

/* ==================== MOCK SYSTEM STATE ==================== */
static g3k_state_t s_state;

esp_err_t g3k_state_init(void) { return 0; }
void g3k_state_lock(void) {}
void g3k_state_unlock(void) {}
g3k_state_t *g3k_state_get(void) { return &s_state; }
int g3k_state_periph_total_count(const g3k_peripherals_t *p)
{
    return p->keyboard_count + p->scanner_count + p->mouse_count + p->gamepad_count + p->serial_count + p->uvc_count;
}
void g3k_state_update_periph_mask(g3k_peripherals_t *p) { (void)p; }
void g3k_state_wifi_remember(const char *s, const char *p) { (void)s; (void)p; }
bool g3k_state_wifi_find_saved(const char *s, char *p, size_t sz) { (void)s; (void)p; (void)sz; return false; }
bool g3k_state_wifi_forget(const char *s) { (void)s; return false; }
esp_err_t g3k_state_load_sd(void) { return 0; }
bool g3k_state_is_sd_loaded(void) { return true; }
void g3k_state_flush_sd(void) {}
esp_err_t g3k_state_sync_ota_nvs(void) { return 0; }
esp_err_t g3k_state_save_settings(void) { return 0; }
esp_err_t g3k_state_save_wifi(void) { return 0; }
esp_err_t g3k_state_save_nextcloud(void) { return 0; }
esp_err_t g3k_state_save_ssh(void) { return 0; }
esp_err_t g3k_state_save_telnet(void) { return 0; }
esp_err_t g3k_state_save_streams(void) { return 0; }
esp_err_t g3k_state_save_timer(void) { return 0; }
esp_err_t g3k_state_save_world_clocks(void) { return 0; }

static void init_mock_state(g3k_theme_id_t theme)
{
    memset(&s_state, 0, sizeof(s_state));
    snprintf(s_state.settings.hostname, sizeof(s_state.settings.hostname), "GADGET3000");
    snprintf(s_state.settings.timezone, sizeof(s_state.settings.timezone), "CST-8");
    s_state.settings.use_24h       = true;
    s_state.settings.brightness    = 80;
    s_state.settings.touch_enabled = true;
    s_state.settings.font_delta    = s_font_delta;
    s_state.settings.theme         = (uint8_t)theme;
    s_state.settings.sound_enabled = true;
    s_state.settings.sound_volume  = 65;
    s_state.settings.md_render     = true;
    s_state.settings.editor_zoom   = 0;
    s_state.settings.serial_baud   = 115200;
    s_state.settings.serial_live   = true;
    s_state.settings.ssh_default_port = 22;
    s_state.settings.ssh_term_type = 2;
    s_state.settings.ssh_live      = true;
    s_state.settings.telnet_live   = true;
    snprintf(s_state.settings.weather_city, sizeof(s_state.settings.weather_city), "San Francisco, US");
    s_state.settings.weather_lat = 37.7749f;
    s_state.settings.weather_lon = -122.4194f;
    s_state.settings.timer_cd_sec      = 900;
    s_state.settings.timer_pomo_work   = 25;
    s_state.settings.timer_pomo_brk    = 5;
    s_state.settings.timer_pomo_rounds = 4;
    s_state.settings.timer_int_work    = 45;
    s_state.settings.timer_int_rest    = 15;
    s_state.settings.timer_int_rounds  = 6;
    s_state.settings.timer_ringtone    = G3K_RING_CHIME;

    s_state.wifi.enabled   = true;
    s_state.wifi.connected = true;
    s_state.wifi.rssi      = -52;
    snprintf(s_state.wifi.ssid, sizeof(s_state.wifi.ssid), "StudioLab-5G");
    snprintf(s_state.wifi.ip_str, sizeof(s_state.wifi.ip_str), "10.0.42.118");

    s_state.bt.enabled   = true;
    s_state.bt.connected = true;
    snprintf(s_state.bt.peer_name, sizeof(s_state.bt.peer_name), "UR02 Remote");

    s_state.battery.present  = true;
    s_state.battery.percent  = 84;
    s_state.battery.voltage_v = 7.92f;
    s_state.battery.charging = false;

    s_state.sdcard.mounted  = true;
    s_state.sdcard.total_mb = 30432;
    s_state.sdcard.free_mb  = 24180;

    snprintf(s_state.nextcloud.url, sizeof(s_state.nextcloud.url), "https://cloud.lab-core.lan");
    snprintf(s_state.nextcloud.username, sizeof(s_state.nextcloud.username), "alex");
    snprintf(s_state.nextcloud.remote_dir, sizeof(s_state.nextcloud.remote_dir), "/Gadget3000");
    s_state.nextcloud.auto_sync = true;
    s_state.nextcloud.status    = G3K_NC_SYNCED;

    s_state.periph.keyboard_count = 1;
    s_state.periph.periph_mask    = G3K_PERIPH_KEYBOARD;

    s_state.ssh_host_count = 3;
    snprintf(s_state.ssh_hosts[0].name, 32, "lab-core");
    snprintf(s_state.ssh_hosts[0].host, 64, "10.0.42.10");
    snprintf(s_state.ssh_hosts[0].user, 32, "ops");
    s_state.ssh_hosts[0].port = 22;
    s_state.ssh_hosts[0].mode = G3K_SSH_MODE_REX;
    snprintf(s_state.ssh_hosts[1].name, 32, "edge-router");
    snprintf(s_state.ssh_hosts[1].host, 64, "10.0.42.1");
    snprintf(s_state.ssh_hosts[1].user, 32, "root");
    s_state.ssh_hosts[1].port = 22;
    snprintf(s_state.ssh_hosts[2].name, 32, "build-arm64");
    snprintf(s_state.ssh_hosts[2].host, 64, "10.0.42.24");
    snprintf(s_state.ssh_hosts[2].user, 32, "ci");
    s_state.ssh_hosts[2].port = 2222;
}

/* ==================== MOCK CALDAV (TODO & CALENDAR) ==================== */
static const g3k_caldav_list_t s_mock_lists[] = {
    { "/dav/alex/field-ops/", "Field Ops", "ctag-01", true, false },
    { "/dav/alex/personal/",  "Personal",  "ctag-02", true, false },
};

static const g3k_caldav_task_t s_mock_tasks[] = {
    { "/t/1", "t-1", "", "e1", "Verify ESP32-P4 SPI bus latency under load",
      "Capture 60s logic trace on SDMMC + PSRAM bursts.\nCompare against baseline 12.4 ms budget and attach CSV to release notes.",
      "2027-01-02 18:00", 1, false, false },
    { "/t/2", "t-2", "", "e2", "Order replacement 24-pin FPC display cables",
      "Need 5x 0.5mm pitch 100mm same-side cables for bench units.",
      "2027-01-03", 2, false, false },
    { "/t/3", "t-3", "", "e3", "Draft v1.4 firmware changelog & OTA checksums",
      "Include recovery stub size, partition map, and updated SVG weather icons.",
      "2027-01-04", 5, false, false },
    { "/t/4", "t-4", "", "e4", "Rotate staging SSH ECDSA keys on lab-core",
      "Deploy new id_ecdsa.pub to bastion and edge-router authorized_keys.",
      "2027-01-05", 5, false, false },
    { "/t/5", "t-5", "", "e5", "Benchmark offline dictionary index startup time",
      "Test 8-pack .g3kdict cold open with Nextcloud idle.",
      "2027-01-08", 7, false, false },
    { "/t/6", "t-6", "", "e6", "Archive December field rack thermal logs",
      "Move logs/netdiag_*.txt older than 30 days to NAS.",
      "", 0, false, false },
    { "/t/7", "t-7", "", "e7", "Calibrate RX8130CE RTC drift after cold soak",
      "Measured +0.4 ppm over 72h; within tolerance.",
      "2027-01-01", 5, true, false },
};

static const g3k_caldav_event_t s_mock_events[] = {
    { "ev1", "Hardware Bring-up Standup", "Lab Bench B", "Engineering", 2027, 1, 2, 9, 30, 10, 0, false },
    { "ev2", "RF & Antenna Sweep Review",   "Shield Room", "Engineering", 2027, 1, 2, 13, 30, 14, 30, false },
    { "ev3", "Firmware v1.4 Freeze",        "Nextcloud",   "Releases",    2027, 1, 2, 16, 0, 17, 0, false },
    { "ev4", "Field Enclosure CNC Check",   "Shop Floor",  "Hardware",    2027, 1, 4, 10, 0, 11, 30, false },
    { "ev5", "UPS Battery Maintenance",     "Rack A2",     "Infra",       2027, 1, 7, 0, 0, 0, 0, true },
    { "ev6", "Core Switch Firmware Window", "DC-West",     "Infra",       2027, 1, 11, 22, 0, 23, 30, false },
    { "ev7", "Sprint Retrospective",        "Room 304",    "Engineering", 2027, 1, 15, 15, 0, 16, 0, false },
    { "ev8", "Quarterly Security Audit",    "Remote",      "Ops",         2027, 1, 21, 11, 0, 12, 30, false },
    { "ev9", "Release v1.5 Kickoff",        "Lab Bench A", "Releases",    2027, 1, 26, 10, 0, 11, 0, false },
};

esp_err_t g3k_caldav_sync_tasks_async(void) { return 0; }
esp_err_t g3k_caldav_sync_tasks_if_stale_async(void) { return 0; }
esp_err_t g3k_caldav_toggle_task_async(const char *u) { (void)u; return 0; }
esp_err_t g3k_caldav_create_task_async(const char *s, const char *d) { (void)s; (void)d; return 0; }
esp_err_t g3k_caldav_delete_task_async(const char *u) { (void)u; return 0; }
esp_err_t g3k_caldav_sync_events_async(int y, int m) { (void)y; (void)m; return 0; }
esp_err_t g3k_caldav_sync_events_if_stale_async(int y, int m) { (void)y; (void)m; return 0; }
esp_err_t g3k_caldav_select_task_list(size_t i) { (void)i; return 0; }
void g3k_caldav_load_cache(void) {}
bool g3k_caldav_is_busy(void) { return false; }
bool g3k_caldav_is_syncing(void) { return false; }
void g3k_caldav_get_status(char *out, size_t sz) { snprintf(out, sz, "Synced"); }
uint32_t g3k_caldav_generation(void) { return 1; }
size_t g3k_caldav_get_vtodo_lists(g3k_caldav_list_t *out, size_t max_cnt)
{
    size_t n = sizeof(s_mock_lists) / sizeof(s_mock_lists[0]);
    if (n > max_cnt) n = max_cnt;
    memcpy(out, s_mock_lists, n * sizeof(g3k_caldav_list_t));
    return n;
}
size_t g3k_caldav_get_task_count(void) { return sizeof(s_mock_tasks) / sizeof(s_mock_tasks[0]); }
size_t g3k_caldav_get_tasks(g3k_caldav_task_t *out, size_t max_cnt)
{
    size_t n = sizeof(s_mock_tasks) / sizeof(s_mock_tasks[0]);
    if (n > max_cnt) n = max_cnt;
    memcpy(out, s_mock_tasks, n * sizeof(g3k_caldav_task_t));
    return n;
}
size_t g3k_caldav_get_tasks_snapshot(g3k_caldav_task_t *out, size_t max_cnt, g3k_caldav_task_snap_info_t *info)
{
    size_t n = g3k_caldav_get_tasks(out, max_cnt);
    if (info) {
        memset(info, 0, sizeof(*info));
        snprintf(info->account, sizeof(info->account), "alex@cloud.lab-core.lan");
        snprintf(info->list_href, sizeof(info->list_href), "/dav/alex/field-ops/");
        snprintf(info->list_name, sizeof(info->list_name), "Field Ops");
        info->matches_requested = true;
        info->count = n;
    }
    return n;
}
bool g3k_caldav_is_task_pending(const char *u) { (void)u; return false; }
size_t g3k_caldav_get_events(g3k_caldav_event_t *out, size_t max_cnt, int *y, int *m)
{
    if (y) *y = 2027;
    if (m) *m = 1;
    size_t n = sizeof(s_mock_events) / sizeof(s_mock_events[0]);
    if (n > max_cnt) n = max_cnt;
    memcpy(out, s_mock_events, n * sizeof(g3k_caldav_event_t));
    return n;
}

/* ==================== MOCK TIMER SERVICE ==================== */
static bool s_timer_active = false;

void g3k_timer_svc_init(void) {}
void g3k_timer_svc_tick_at(int64_t a, time_t b) { (void)a; (void)b; }
void g3k_timer_svc_get_snap(g3k_timer_snap_t *out)
{
    memset(out, 0, sizeof(*out));
    out->mode = G3K_TMR_POMODORO;
    out->state = s_timer_active ? G3K_TMR_RUNNING : G3K_TMR_READY;
    out->in_work = true;
    out->cur_round = 2;
    out->total_rounds = 4;
    out->rem_ms = (18 * 60 + 42) * 1000LL;
    out->phase_total_ms = 25 * 60 * 1000LL;
}
bool g3k_timer_svc_is_active(void) { return s_timer_active; }
void g3k_timer_svc_start(g3k_timer_mode_t m) { (void)m; s_timer_active = true; }
void g3k_timer_svc_toggle(g3k_timer_mode_t m) { (void)m; s_timer_active = !s_timer_active; }
void g3k_timer_svc_pause(void) {}
void g3k_timer_svc_resume(void) {}
void g3k_timer_svc_reset(g3k_timer_mode_t m) { (void)m; }
void g3k_timer_svc_skip_phase(void) {}
void g3k_timer_svc_lap(void) {}
bool g3k_timer_svc_get_alert(g3k_timer_alert_t *out) { if (out) memset(out, 0, sizeof(*out)); return false; }
void g3k_timer_svc_dismiss(void) {}
void g3k_timer_svc_snooze_at(time_t w, int m) { (void)w; (void)m; }
void g3k_timer_svc_snooze(int m) { (void)m; }
void g3k_timer_svc_cancel_snooze(void) {}
bool g3k_timer_svc_has_snooze(void) { return false; }
bool g3k_timer_svc_get_next_alarm_at(time_t w, g3k_next_alarm_t *out)
{
    (void)w;
    if (out) {
        memset(out, 0, sizeof(*out));
        out->valid = true;
        out->hour = 7;
        out->minute = 30;
        out->days_away = 1;
        out->minutes_away = 17 * 60;
        snprintf(out->label, sizeof(out->label), "Standup");
    }
    return true;
}
bool g3k_timer_svc_get_next_alarm(g3k_next_alarm_t *out) { return g3k_timer_svc_get_next_alarm_at(0, out); }
int g3k_timer_svc_enabled_alarm_count(void) { return 1; }
void g3k_timer_svc_notify_alarms_changed(void) {}
const char *g3k_timer_svc_ringtone_name(uint8_t r)
{
    static const char *const nm[] = { "Chime", "Beep", "Bell", "Pulse", "Silent" };
    return r < 5 ? nm[r] : "Chime";
}
void g3k_timer_svc_play_ringtone(uint8_t r) { (void)r; }
void g3k_timer_svc_format_repeat(uint8_t m, char *o, size_t s) { (void)m; snprintf(o, s, "Weekdays"); }
void g3k_timer_svc_format_duration(int32_t sec, char *o, size_t s) { snprintf(o, s, "%02d:%02d", sec / 60, sec % 60); }
void g3k_timer_svc_format_badge(char *o, size_t s, g3k_timer_state_t *st)
{
    if (s_timer_active) {
        snprintf(o, s, "18:42");
        if (st) *st = G3K_TMR_RUNNING;
    } else {
        o[0] = '\0';
        if (st) *st = G3K_TMR_READY;
    }
}

/* ==================== HAL & CORE STUBS ==================== */
esp_err_t hal_input_init(lv_display_t *d) { (void)d; return 0; }
lv_group_t *hal_input_get_group(void) { return NULL; }
hal_input_mode_t hal_input_get_mode(void) { return HAL_INPUT_MODE_KEYBOARD; }
bool hal_input_is_key_repeat(void) { return false; }
void hal_input_push_hid_key(uint8_t m, uint8_t k) { (void)m; (void)k; }
void hal_input_push_hid_repeat(uint8_t m, uint8_t k) { (void)m; (void)k; }
void hal_input_push_gamepad_key(uint32_t a, uint8_t b, uint8_t c) { (void)a; (void)b; (void)c; }
void hal_input_push_gamepad_repeat(uint32_t a, uint8_t b, uint8_t c) { (void)a; (void)b; (void)c; }
void hal_input_push_remote_key(uint32_t a, uint8_t b, uint8_t c) { (void)a; (void)b; (void)c; }
void hal_input_push_remote_repeat(uint32_t a, uint8_t b, uint8_t c) { (void)a; (void)b; (void)c; }
void hal_input_push_key(uint32_t k) { (void)k; }
void hal_input_flush(void) {}
void hal_input_push_mouse(int dx, int dy, bool l, int8_t w) { (void)dx; (void)dy; (void)l; (void)w; }
bool hal_input_is_mouse_active(void) { return false; }
void hal_input_set_intercept(hal_key_intercept_cb_t cb, void *ctx) { s_intercept_cb = cb; s_intercept_ctx = ctx; }
void hal_input_set_raw_hid(hal_raw_kbd_cb_t a, hal_raw_mouse_cb_t b, void *c) { (void)a; (void)b; (void)c; }
bool hal_input_is_raw_kbd_active(void) { return false; }
bool hal_input_dispatch_raw_kbd(uint8_t m, const uint8_t k[6], bool t) { (void)m; (void)k; (void)t; return false; }
bool hal_input_dispatch_raw_mouse(uint8_t b, int8_t dx, int8_t dy, int8_t w) { (void)b; (void)dx; (void)dy; (void)w; return false; }
uint32_t hal_input_hid_to_lvkey(uint8_t m, uint8_t c) { (void)m; (void)c; return 0; }

void hal_audio_play(hal_sfx_t sfx) { (void)sfx; }

esp_err_t hal_power_init(void) { return 0; }
esp_err_t hal_power_update_battery(void) { return 0; }
void hal_power_note_activity(void) {}
uint32_t hal_power_idle_ms(void) { return 0; }
bool hal_power_wake_if_asleep(void) { return false; }
void hal_power_set_idle_inhibit(bool i) { (void)i; }
bool hal_power_is_idle_inhibited(void) { return false; }
hal_pwr_state_t hal_power_get_state(void) { return HAL_PWR_AWAKE; }
void hal_power_set_state(hal_pwr_state_t s) { (void)s; }
void hal_power_sleep_manual(void) {}
void hal_power_set_state_cb(hal_pwr_state_cb_t cb) { (void)cb; }
void hal_power_shutdown(void) {}
void hal_power_prepare_brightness(int p) { (void)p; }
bool hal_power_apply_brightness(int p) { (void)p; return false; }
uint32_t hal_power_get_contrast_scale5(void) { return 32U; }
esp_err_t hal_rtc_read(struct tm *t) { (void)t; return 0; }
esp_err_t hal_rtc_write(const struct tm *t) { (void)t; return 0; }
void hal_rtc_apply_timezone(const char *tz) { (void)tz; }

esp_err_t hal_sdcard_mount(void) { return 0; }
esp_err_t hal_sdcard_unmount(void) { return 0; }
esp_err_t hal_sdcard_refresh_stats(void) { return 0; }
bool hal_sdcard_is_mounted(void) { return true; }
void hal_sdcard_ensure_default_dirs(void) {}
void hal_sdcard_start_monitor(void) {}
bool hal_sdcard_io_begin(void) { return true; }
void hal_sdcard_io_end(void) {}
bool hal_sdcard_op_lock(uint32_t ms) { (void)ms; return true; }
void hal_sdcard_op_unlock(void) {}
bool hal_sdcard_save_dcim_file(const char *p, const char *e, const void *d, size_t l, char *o, size_t s)
{ (void)p; (void)e; (void)d; (void)l; (void)o; (void)s; return true; }
bool hal_sdcard_write_file_atomic(const char *path, const void *data, size_t len)
{
    FILE *fp = fopen(path, "wb");
    if (!fp) return false;
    bool ok = (fwrite(data, 1, len, fp) == len);
    fclose(fp);
    return ok;
}

void g3k_ime_init(void) {}
g3k_ime_mode_t g3k_ime_get_mode(void) { return G3K_IME_EN; }
g3k_ime_mode_t g3k_ime_get_cn_scheme(void) { return G3K_IME_PY; }
const char *g3k_ime_mode_label(void) { return "A"; }
void g3k_ime_set_mode(g3k_ime_mode_t m) { (void)m; }
void g3k_ime_set_cn_scheme(g3k_ime_mode_t s) { (void)s; }
void g3k_ime_toggle_cn_en(void) {}
void g3k_ime_toggle_scheme(void) {}
void g3k_ime_cycle_mode(void) {}
bool g3k_ime_is_composing(void) { return false; }
const char *g3k_ime_get_preedit(void) { return ""; }
size_t g3k_ime_get_cand_count(void) { return 0; }
size_t g3k_ime_get_page(void) { return 0; }
size_t g3k_ime_get_page_count(void) { return 0; }
const g3k_ime_cand_t *g3k_ime_get_cand(size_t i) { (void)i; return NULL; }
void g3k_ime_reset(void) {}
g3k_ime_result_t g3k_ime_process_key(uint32_t k, uint8_t m, uint8_t h) { (void)k; (void)m; (void)h; g3k_ime_result_t r = {0}; return r; }
g3k_ime_result_t g3k_ime_pick_page_item(size_t i) { (void)i; g3k_ime_result_t r = {0}; return r; }
bool g3k_ime_turn_page(int d) { (void)d; return false; }

esp_err_t g3k_nextcloud_init(void) { return 0; }
void g3k_nextcloud_resolve_dav_user(const g3k_nextcloud_state_t *n, char *o, size_t s) { (void)n; snprintf(o, s, "alex"); }
void g3k_nextcloud_notify_dirty(void) {}
void g3k_nextcloud_notify_remote_change(void) {}
bool g3k_nextcloud_is_busy(void) { return false; }
const char *g3k_nextcloud_push_status(void) { return "Live"; }
esp_err_t g3k_nextcloud_sync_async(void) { return 0; }
esp_err_t g3k_nextcloud_upload_file_async(const char *p) { (void)p; return 0; }

bool g3k_ssh_key_read_pub(char *pub, size_t psz, char *path, size_t path_sz)
{
    if (pub && psz) snprintf(pub, psz, "ecdsa-sha2-nistp256 AAAA... gadget3000");
    if (path && path_sz) snprintf(path, path_sz, "%s", G3K_SSH_PUBKEY_PATH);
    return true;
}
bool g3k_ssh_key_find_pair(char *priv, size_t psz, char *pub, size_t pub_sz)
{ (void)priv; (void)psz; (void)pub; (void)pub_sz; return true; }
const char *g3k_ssh_key_type_label(void) { return "ECDSA"; }
bool g3k_screenshot_take_async(void) { return true; }
bool g3k_screenshot_is_busy(void) { return false; }

esp_err_t hal_bt_set_enabled(bool e) { (void)e; return 0; }
bool hal_bt_is_enabled(void) { return true; }
esp_err_t hal_bt_scan_start(void) { return 0; }
void hal_bt_scan_stop(void) {}
size_t hal_bt_get_devices(hal_bt_device_t *o, size_t m) { (void)o; (void)m; return 0; }
esp_err_t hal_bt_connect(const hal_bt_device_t *d) { (void)d; return 0; }
esp_err_t hal_bt_connect_addr(const char *a, uint8_t t, const char *n) { (void)a; (void)t; (void)n; return 0; }
esp_err_t hal_bt_disconnect(void) { return 0; }
esp_err_t hal_bt_serial_set_uuids(const char *r, const char *t) { (void)r; (void)t; return 0; }
bool hal_bt_serial_is_ready(void) { return false; }
bool hal_bt_is_connecting(void) { return false; }
const char *hal_bt_serial_active_uuid(void) { return "FFE1"; }
int hal_bt_peer_battery(void) { return -1; }
bool hal_bt_hid_is_connected(void) { return true; }
int hal_bt_hid_battery(void) { return 90; }

bool hal_usb_serial_is_present(void) { return false; }
bool hal_usb_uvc_is_present(void) { return false; }
size_t hal_usb_uvc_get_modes(hal_usb_uvc_mode_t *o, size_t m) { (void)o; (void)m; return 0; }
bool hal_launcher_has_m5launcher(void) { return false; }
void hal_launcher_reboot_to_m5launcher(void) {}
void *g3k_display_get_dpi_fb(size_t *out_sz) { if (out_sz) *out_sz = 0; return NULL; }
void g3k_display_set_touch_enabled(bool e) { (void)e; }
void esp_restart(void) {}

/* Stubs for apps not shown on contact sheet */
void app_settings_embed_create(lv_obj_t *p, void (*f)(void), void (*l)(void)) { (void)p; (void)f; (void)l; }
void app_settings_embed_destroy(void) {}
void app_settings_embed_set_tab(int t) { (void)t; }
void app_settings_embed_set_focused(bool f) { (void)f; }
bool app_settings_embed_is_focused(void) { return false; }
bool app_settings_embed_handle_key(uint32_t k, uint8_t m, uint8_t h) { (void)k; (void)m; (void)h; return false; }
bool app_settings_embed_has_modal(void) { return false; }
void app_settings_embed_update_hints(void) {}

void app_serial_set_next_transport(bool b) { (void)b; }
void app_serial_create(lv_obj_t *p) { (void)p; }
void app_serial_destroy(void) {}
void app_ssh_set_next_launch(int i) { (void)i; }
void app_ssh_debug_dump(void) {}
void app_ssh_create(lv_obj_t *p) { (void)p; }
void app_ssh_destroy(void) {}
void app_telnet_set_next_launch(int i) { (void)i; }
void app_telnet_create(lv_obj_t *p) { (void)p; }
void app_telnet_destroy(void) {}
void app_uvc_create(lv_obj_t *p) { (void)p; }
void app_uvc_destroy(void) {}
void app_video_set_next_launch(int i) { (void)i; }
void app_video_create(lv_obj_t *p) { (void)p; }
void app_video_destroy(void) {}
void app_kvm_create(lv_obj_t *p) { (void)p; }
void app_kvm_destroy(void) {}
bool app_kvm_get_mouse_abs(void) { return true; }
void app_kvm_set_mouse_abs(bool a) { (void)a; }
uint32_t app_kvm_get_baud(void) { return 9600; }
void app_kvm_set_baud(uint32_t b) { (void)b; }
void app_alarm_create(lv_obj_t *p) { (void)p; }
void app_alarm_destroy(void) {}
void app_worldclock_create(lv_obj_t *p) { (void)p; }
void app_worldclock_destroy(void) {}
void app_elf_create(lv_obj_t *p, const char *e) { (void)p; (void)e; }
void app_elf_destroy(void) {}
bool app_elf_is_running(void) { return false; }
bool app_elf_has_live_task(void) { return false; }
bool app_elf_consume_exit(uint32_t i, bool *n) { (void)i; if (n) *n = false; return false; }
void app_elf_request_stop(void) {}
bool app_elf_read_meta(const char *p, g3k_elf_meta_t *out) { (void)p; (void)out; return false; }

/* FreeRTOS / ESP-IDF task shim: run local file/dict scanners synchronously, skip network tasks */
BaseType_t xTaskCreatePinnedToCoreWithCaps(TaskFunction_t fn, const char *name,
                                           uint32_t stack, void *arg,
                                           UBaseType_t prio, TaskHandle_t *out,
                                           BaseType_t core, uint32_t caps)
{
    (void)stack; (void)prio; (void)core; (void)caps;
    if (out) *out = NULL;
    if (name && (strcmp(name, "g3k_weather") == 0 || strcmp(name, "g3k_netdiag") == 0 ||
                 strcmp(name, "fm_image") == 0)) {
        free(arg);
        return pdPASS;
    }
    if (fn) fn(arg);
    return pdPASS;
}
BaseType_t xTaskCreatePinnedToCore(TaskFunction_t fn, const char *name,
                                   uint32_t stack, void *arg,
                                   UBaseType_t prio, TaskHandle_t *out,
                                   BaseType_t core)
{
    return xTaskCreatePinnedToCoreWithCaps(fn, name, stack, arg, prio, out, core, 0);
}
void vTaskDeleteWithCaps(TaskHandle_t t) { (void)t; }
void vTaskDelete(TaskHandle_t t) { (void)t; }

int64_t esp_timer_get_time(void) { return (int64_t)s_tick_ms * 1000LL; }

/* Wi-Fi / Netif mocks for NetDiag link label */
esp_err_t esp_wifi_sta_get_ap_info(wifi_ap_record_t *ap)
{
    memset(ap, 0, sizeof(*ap));
    snprintf((char *)ap->ssid, sizeof(ap->ssid), "StudioLab-5G");
    ap->primary = 44;
    ap->rssi = -52;
    return 0;
}
esp_err_t esp_wifi_get_mac(wifi_interface_t ifx, uint8_t mac[6])
{
    (void)ifx;
    uint8_t m[6] = { 0xE8, 0xF6, 0x0A, 0xE3, 0x02, 0x02 };
    memcpy(mac, m, 6);
    return 0;
}
esp_netif_t *esp_netif_get_handle_from_ifkey(const char *k) { (void)k; return (esp_netif_t *)1; }
esp_err_t esp_netif_get_ip_info(esp_netif_t *n, esp_netif_ip_info_t *ip)
{
    (void)n;
    ip->ip.addr      = (118u << 24) | (42u << 16) | (0u << 8) | 10u;
    ip->netmask.addr = (0u << 24)   | (255u << 16) | (255u << 8) | 255u;
    ip->gw.addr      = (1u << 24)   | (42u << 16) | (0u << 8) | 10u;
    return 0;
}
esp_err_t esp_netif_get_dns_info(esp_netif_t *n, esp_netif_dns_type_t t, esp_netif_dns_info_t *d)
{
    (void)n;
    memset(d, 0, sizeof(*d));
    if (t == ESP_NETIF_DNS_MAIN) d->ip.u_addr.ip4.addr = (10u << 24) | (42u << 16) | (0u << 8) | 10u;
    return 0;
}

static void send_key(uint32_t lv_key, uint8_t mod, uint8_t hid)
{
    if (s_intercept_cb) s_intercept_cb(lv_key, mod, hid, s_intercept_ctx);
}

static void send_text(const char *s)
{
    for (; *s; s++) send_key((uint32_t)(unsigned char)*s, 0, 0);
}

static void capture_suite(const char *out_dir, const char *slug, g3k_theme_id_t theme)
{
    char path[512];
    init_mock_state(theme);
    ui_shell_init();
    sim_pump(6, 50);

    /* 01: Launcher (Markdown selected, showing recent mock notes on right) */
    fprintf(stderr, "  [%s] 01 Launcher\n", slug);
    s_timer_active = false;
    ui_shell_open_app(G3K_APP_LAUNCHER);
    sim_pump(10, 100);
    snprintf(path, sizeof(path), "%s/%s-0.rgba", out_dir, slug);
    save_rgba(path);

    /* 02: Markdown Editor (scroll cursor to top so H1 & checklist show cleanly) */
    fprintf(stderr, "  [%s] 02 Markdown\n", slug);
    char md_path[512];
    snprintf(md_path, sizeof(md_path), "%s/field_notes.md", G3K_DIR_NOTES);
    ui_shell_open_markdown_file(md_path);
    sim_pump(6, 50);
    for (int i = 0; i < 20; i++) send_key(LV_KEY_UP, 0, 0);
    sim_pump(6, 50);
    snprintf(path, sizeof(path), "%s/%s-1.rgba", out_dir, slug);
    save_rgba(path);

    /* 03: File Manager (select field_notes.md so right pane shows live preview) */
    fprintf(stderr, "  [%s] 03 Files\n", slug);
    app_files_set_next_dir(G3K_DIR_NOTES);
    ui_shell_open_app(G3K_APP_FILES);
    sim_pump(6, 50);
    send_key(LV_KEY_DOWN, 0, 0);
    sim_pump(6, 50);
    snprintf(path, sizeof(path), "%s/%s-2.rgba", out_dir, slug);
    save_rgba(path);

    /* 04: ToDo */
    fprintf(stderr, "  [%s] 04 ToDo\n", slug);
    ui_shell_open_app(G3K_APP_TODO);
    sim_pump(8, 50);
    snprintf(path, sizeof(path), "%s/%s-3.rgba", out_dir, slug);
    save_rgba(path);

    /* 05: Weather (with SVG weather icons & whole-hour strip) */
    fprintf(stderr, "  [%s] 05 Weather\n", slug);
    ui_shell_open_app(G3K_APP_WEATHER);
    sim_pump(8, 50);
    snprintf(path, sizeof(path), "%s/%s-4.rgba", out_dir, slug);
    save_rgba(path);

    /* 06: Dictionary (offline .g3kdict search) */
    fprintf(stderr, "  [%s] 06 Dictionary\n", slug);
    ui_shell_open_app(G3K_APP_DICT);
    sim_pump(6, 150);
    send_text("ep");
    sim_pump(8, 150);
    snprintf(path, sizeof(path), "%s/%s-5.rgba", out_dir, slug);
    save_rgba(path);

    /* 07: Calendar */
    fprintf(stderr, "  [%s] 07 Calendar\n", slug);
    ui_shell_open_app(G3K_APP_CALENDAR);
    sim_pump(8, 50);
    snprintf(path, sizeof(path), "%s/%s-6.rgba", out_dir, slug);
    save_rgba(path);

    /* 08: Calculator (live evaluated expressions + history + HEX/BIN16) */
    fprintf(stderr, "  [%s] 08 Calculator\n", slug);
    ui_shell_open_app(G3K_APP_CALC);
    sim_pump(4, 50);
    send_text("2*pi*6371"); send_key(LV_KEY_ENTER, 0, 0);
    send_text("sqrt(144)+3^4"); send_key(LV_KEY_ENTER, 0, 0);
    send_text("sin(30)+cos(60)"); send_key(LV_KEY_ENTER, 0, 0);
    send_text("42*16+255"); send_key(LV_KEY_ENTER, 0, 0);
    sim_pump(6, 50);
    snprintf(path, sizeof(path), "%s/%s-7.rgba", out_dir, slug);
    save_rgba(path);

    /* 09: NetDiag (direct-drawn console with Port Scan + Interface summary) */
    fprintf(stderr, "  [%s] 09 NetDiag\n", slug);
    ui_shell_open_app(G3K_APP_NETDIAG);
    sim_pump(4, 50);
    sim_netdiag_populate_mock();
    sim_pump(6, 50);
    snprintf(path, sizeof(path), "%s/%s-8.rgba", out_dir, slug);
    save_rgba(path);

    /* 10: Timer (Pomodoro active + status bar countdown badge) */
    fprintf(stderr, "  [%s] 10 Timer\n", slug);
    s_timer_active = true;
    app_timer_set_next_tab(APP_TIMER_TAB_POMODORO);
    ui_shell_open_app(G3K_APP_TIMER);
    sim_pump(10, 150);
    snprintf(path, sizeof(path), "%s/%s-9.rgba", out_dir, slug);
    save_rgba(path);
}

int main(int argc, char **argv)
{
    if (argc < 4) {
        fprintf(stderr, "Usage: %s <assets_fonts_dir> <out_dir> <gray|aqua>\n", argv[0]);
        return 1;
    }
    const char *fonts_dir = argv[1];
    const char *out_dir   = argv[2];
    const char *slug      = argv[3];
    g3k_theme_id_t theme  = (strcmp(slug, "aqua") == 0) ? G3K_THEME_AQUA : G3K_THEME_GRAY;

    char fp[512];
    snprintf(fp, sizeof(fp), "%s/Inter-Regular.ttf", fonts_dir);         s_ttf_reg  = load_file(fp);
    snprintf(fp, sizeof(fp), "%s/Inter-SemiBold.ttf", fonts_dir);        s_ttf_semi = load_file(fp);
    snprintf(fp, sizeof(fp), "%s/JetBrainsMono-Regular.ttf", fonts_dir); s_ttf_mono = load_file(fp);
    snprintf(fp, sizeof(fp), "%s/NotoSansSC-Subset.ttf", fonts_dir);     s_ttf_cjk  = load_file(fp);

    lv_init();
    lv_tick_set_cb(sim_tick_cb);

    lv_display_t *disp = lv_display_create(G3K_SCREEN_W, G3K_SCREEN_H);
    lv_display_set_color_format(disp, LV_COLOR_FORMAT_ARGB8888);
    lv_display_set_buffers(disp, s_fb, NULL, sizeof(s_fb), LV_DISPLAY_RENDER_MODE_FULL);
    lv_display_set_flush_cb(disp, sim_flush_cb);

    g3k_fonts_init(s_font_delta);
    init_mock_state(theme);
    g3k_theme_init(disp);

    capture_suite(out_dir, slug, theme);
    return 0;
}
