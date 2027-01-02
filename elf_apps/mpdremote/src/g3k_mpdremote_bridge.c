/*
 * Gadget3000 ELF App Bridge for MPD Remote (adapted from rGnng/mpdtab5).
 * Runs in LVGL-Hosted ELF mode on top of Gadget3000's LVGL 9.6.1 runtime,
 * exposing MPD Server & display settings through Gadget3000's unified HTTP :80
 * Bootstrap configuration interface.
 */

#include "core/g3k_elf_sdk.h"
#include "app_config.h"
#include "cover_gradient.h"
#include "fast_scroll.h"
#include "jpeg_thumbnail.h"
#include "mpd_client.h"
#include "np_battery.h"
#include "player.h"
#include "thumb_cache.h"
#include "ui.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

G3K_ELF_DEFINE_META("mpdremote", "MPD Remote", "1.0.0");

static const g3k_elf_api_t *g_api = NULL;
static volatile bool g_running = true;
static volatile bool g_save_pending = false;
static volatile bool g_ui_cfg_dirty = false;
static int  g_saved_sys_brightness = 80;
static bool g_screen_dimmed = false;

static void fill_ui_config(ui_system_config_t *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->screen_flip                   = g_app_config.screen_flip;
    cfg->wifi_mode                     = 0;
    cfg->sound_enabled                 = g_app_config.sound_enabled;
    cfg->sound_mode                    = g_app_config.sound_mode;
    cfg->volume                        = g_app_config.volume;
    cfg->volume_steps                  = g_app_config.volume_steps;
    cfg->sort_field                    = g_app_config.sort_field;
    cfg->sort_desc                     = g_app_config.sort_desc ? 1 : 0;
    cfg->song_sort_field               = g_app_config.song_sort_field;
    cfg->song_sort_desc                = g_app_config.song_sort_desc ? 1 : 0;
    cfg->menubar_left                  = g_app_config.menubar_left ? 1 : 0;
    cfg->touch_enabled                 = (g_api && g_api->get_touch_enabled) ? (g_api->get_touch_enabled() ? 1 : 0) : 1;
    cfg->pagination_size               = g_app_config.pagination_size;
    cfg->np_bg_mode                    = g_app_config.np_bg_mode;
    cfg->fast_scroll_enabled           = g_app_config.fast_scroll_enabled;
    cfg->fast_scroll_pages             = g_app_config.fast_scroll_pages;
    cfg->fast_scroll_trigger_window_ms = g_app_config.fast_scroll_trigger_window_ms;
    cfg->fast_scroll_hold_ms           = g_app_config.fast_scroll_hold_ms;
    cfg->screen_off_minutes            = g_app_config.screen_off_minutes;
    cfg->theme                         = g_app_config.theme;
}

static void ui_system_config_changed(const ui_system_config_t *cfg)
{
    if (!cfg) return;
    g_app_config.sound_mode                    = (uint8_t)cfg->sound_mode;
    g_app_config.sound_enabled                 = g_app_config.sound_mode != 0;
    g_app_config.volume                        = (uint8_t)cfg->volume;
    g_app_config.volume_steps                  = (cfg->volume_steps == 16 || cfg->volume_steps == 64 ||
                                                  cfg->volume_steps == 2  || cfg->volume_steps == 5)
                                                  ? (uint8_t)cfg->volume_steps : 64;
    g_app_config.sort_field                    = (uint8_t)cfg->sort_field;
    g_app_config.sort_desc                     = cfg->sort_desc != 0;
    g_app_config.song_sort_field               = (uint8_t)cfg->song_sort_field;
    g_app_config.song_sort_desc                = cfg->song_sort_desc != 0;
    g_app_config.menubar_left                  = cfg->menubar_left != 0;
    g_app_config.pagination_size               = (cfg->pagination_size == 64 || cfg->pagination_size == 96)
                                                  ? (uint8_t)cfg->pagination_size : 0;
    g_app_config.np_bg_mode                    = (uint8_t)cfg->np_bg_mode;
    g_app_config.fast_scroll_enabled           = cfg->fast_scroll_enabled;
    g_app_config.fast_scroll_pages             = (uint8_t)cfg->fast_scroll_pages;
    g_app_config.fast_scroll_trigger_window_ms = (uint16_t)fast_scroll_trigger_window_normalize(cfg->fast_scroll_trigger_window_ms);
    g_app_config.fast_scroll_hold_ms           = (uint16_t)fast_scroll_hold_normalize(cfg->fast_scroll_hold_ms);
    g_app_config.screen_off_minutes            = (uint8_t)cfg->screen_off_minutes;
    g_app_config.theme                         = (uint8_t)cfg->theme;
    g_save_pending = true;
}

static void ui_feedback_handler(int type)
{
    if (!g_api || !g_api->play_feedback) return;
    if (!g_app_config.sound_enabled || g_app_config.sound_mode == 0) return;
    switch (type) {
    case UI_FEEDBACK_ACTIVATE: g_api->play_feedback(1); break;
    case UI_FEEDBACK_BACK:     g_api->play_feedback(2); break;
    default:                   g_api->play_feedback(0); break;
    }
}

static void ui_screen_power_handler(bool on)
{
    if (!g_api) return;
    if (!on) {
        if (!g_screen_dimmed) {
            g_saved_sys_brightness = g_api->get_brightness();
            g_screen_dimmed = true;
        }
        g_api->set_brightness(10);
    } else if (g_screen_dimmed) {
        g_screen_dimmed = false;
        g_api->set_brightness(g_saved_sys_brightness);
    }
}

/* ==================== UNIFIED HTTP :80 BOOTSTRAP CONFIG ==================== */
static const g3k_cfg_item_t kCfgItems[] = {
    { "mpd_host",     "MPD Host / IP",   "MPD Server", "Hostname or IPv4 of your MPD / Tracks server",
      G3K_CFG_STRING, 0, 0, 0, NULL, NULL },
    { "mpd_port",     "MPD Port",        "MPD Server", "Default MPD TCP port is 6600",
      G3K_CFG_STRING, 0, 0, 0, NULL, NULL },
    { "mpd_password", "MPD Password",    "MPD Server", "Optional; leave blank to keep existing or use Clear button",
      G3K_CFG_STRING, 0, 0, 0, NULL, NULL },

    { "theme",        "UI Theme",        "Interface",  "Visual skin preset",
      G3K_CFG_SELECT, 0, 2, 1, "Gray|Aqua|Windows 95", NULL },
    { "np_bg",        "Now Playing BG",  "Interface",  "Backdrop style behind album cover",
      G3K_CFG_SELECT, 0, 1, 1, "Theme|Gradient", NULL },
    { "menubar_left", "Menubar on Left", "Interface",  "Place navigation strip on left edge (off = right)",
      G3K_CFG_BOOL, 0, 1, 1, NULL, NULL },
    { "pagination",   "Touch Pagination","Interface",  "Floating page-up/down buttons for touch lists",
      G3K_CFG_SELECT, 0, 2, 1, "Off|64 px|96 px", NULL },
    { "vol_scale",    "Volume Scale",    "Playback",   "MPD mixer volume stepping curve",
      G3K_CFG_SELECT, 0, 3, 1, "1/16 Squared|1/64 Squared|2% Integer|5% Integer", NULL },

    { "resync",       "Resync Library",      "Actions", NULL, G3K_CFG_ACTION, 0, 0, 0, NULL, NULL },
    { "clear_pw",     "Clear MPD Password",  "Actions", NULL, G3K_CFG_ACTION, 0, 0, 0, NULL, NULL },
    { "quit_app",     "Quit to Gadget3000",  "Actions", NULL, G3K_CFG_ACTION, 0, 0, 0, NULL, NULL },
};

static int vol_steps_to_idx(uint8_t s)
{
    switch (s) {
    case 16: return 0;
    case 64: return 1;
    case 2:  return 2;
    case 5:  return 3;
    default: return 1;
    }
}

static uint8_t idx_to_vol_steps(int idx)
{
    static const uint8_t tbl[4] = { 16, 64, 2, 5 };
    return (idx >= 0 && idx < 4) ? tbl[idx] : 64;
}

static bool cfg_get_value(const char *key, char *buf, size_t sz, void *ctx)
{
    (void)ctx;
    if (!key || !buf || sz == 0) return false;
    mpd_config_t mc;
    mpd_client_config(&mc);
    if (strcmp(key, "mpd_host") == 0)     { snprintf(buf, sz, "%s", mc.host); return true; }
    if (strcmp(key, "mpd_port") == 0)     { snprintf(buf, sz, "%u", (unsigned)mc.port); return true; }
    if (strcmp(key, "mpd_password") == 0) { buf[0] = '\0'; return true; } /* Never leak password */
    if (strcmp(key, "theme") == 0)        { snprintf(buf, sz, "%u", (unsigned)g_app_config.theme); return true; }
    if (strcmp(key, "np_bg") == 0)        { snprintf(buf, sz, "%u", g_app_config.np_bg_mode == 0 ? 0u : 1u); return true; }
    if (strcmp(key, "menubar_left") == 0) { snprintf(buf, sz, "%s", g_app_config.menubar_left ? "true" : "false"); return true; }
    if (strcmp(key, "pagination") == 0) {
        int idx = g_app_config.pagination_size == 64 ? 1 : (g_app_config.pagination_size == 96 ? 2 : 0);
        snprintf(buf, sz, "%d", idx);
        return true;
    }
    if (strcmp(key, "vol_scale") == 0)    { snprintf(buf, sz, "%d", vol_steps_to_idx(g_app_config.volume_steps)); return true; }
    return false;
}

static bool parse_bool_val(const char *val)
{
    return val && (strcmp(val, "true") == 0 || strcmp(val, "1") == 0 || strcmp(val, "on") == 0);
}

static bool cfg_set_value(const char *key, const char *val, void *ctx)
{
    (void)ctx;
    if (!key || !val) return false;
    if (strcmp(key, "mpd_host") == 0) {
        mpd_config_t mc;
        mpd_client_config(&mc);
        if (strcmp(mc.host, val) == 0) return true;
        snprintf(mc.host, sizeof(mc.host), "%s", val);
        return mpd_client_configure(&mc) == ESP_OK;
    }
    if (strcmp(key, "mpd_port") == 0) {
        int p = atoi(val);
        if (p < 1 || p > 65535) return false;
        mpd_config_t mc;
        mpd_client_config(&mc);
        if (mc.port == (uint16_t)p) return true;
        mc.port = (uint16_t)p;
        return mpd_client_configure(&mc) == ESP_OK;
    }
    if (strcmp(key, "mpd_password") == 0) {
        if (!val[0]) return true; /* Blank keeps existing password */
        mpd_config_t mc;
        mpd_client_config(&mc);
        if (strcmp(mc.password, val) == 0) return true;
        snprintf(mc.password, sizeof(mc.password), "%s", val);
        return mpd_client_configure(&mc) == ESP_OK;
    }
    if (strcmp(key, "theme") == 0) {
        int t = atoi(val);
        if (t < 0 || t > 2) t = 0;
        g_app_config.theme = (uint8_t)t;
        g_ui_cfg_dirty = true;
        g_save_pending = true;
        return true;
    }
    if (strcmp(key, "np_bg") == 0) {
        int m = atoi(val);
        g_app_config.np_bg_mode = (m == 0) ? 0u : 2u;
        g_ui_cfg_dirty = true;
        g_save_pending = true;
        return true;
    }
    if (strcmp(key, "menubar_left") == 0) {
        g_app_config.menubar_left = parse_bool_val(val);
        g_ui_cfg_dirty = true;
        g_save_pending = true;
        return true;
    }
    if (strcmp(key, "pagination") == 0) {
        int idx = atoi(val);
        g_app_config.pagination_size = (idx == 1) ? 64 : ((idx == 2) ? 96 : 0);
        g_ui_cfg_dirty = true;
        g_save_pending = true;
        return true;
    }
    if (strcmp(key, "vol_scale") == 0) {
        g_app_config.volume_steps = idx_to_vol_steps(atoi(val));
        g_ui_cfg_dirty = true;
        g_save_pending = true;
        return true;
    }
    return false;
}

static bool cfg_on_action(const char *key, char *msg, size_t sz, void *ctx)
{
    (void)ctx;
    if (!key) return false;
    if (strcmp(key, "resync") == 0) {
        mpd_client_rescan();
        if (msg && sz) snprintf(msg, sz, "Library resync queued");
        return true;
    }
    if (strcmp(key, "clear_pw") == 0) {
        mpd_config_t mc;
        mpd_client_config(&mc);
        mc.password[0] = '\0';
        bool ok = (mpd_client_configure(&mc) == ESP_OK);
        if (msg && sz) snprintf(msg, sz, ok ? "Saved MPD password cleared" : "Failed to save server.json");
        return ok;
    }
    if (strcmp(key, "quit_app") == 0) {
        g_running = false;
        if (g_api) g_api->request_exit();
        if (msg && sz) snprintf(msg, sz, "Exiting MPD Remote...");
        return true;
    }
    return false;
}

static const g3k_cfg_provider_t kCfgProvider = {
    .app_id      = "mpdremote",
    .app_name    = "MPD Remote",
    .app_version = "1.0.0",
    .items       = kCfgItems,
    .item_count  = sizeof(kCfgItems) / sizeof(kCfgItems[0]),
    .get_value   = cfg_get_value,
    .set_value   = cfg_set_value,
    .on_action   = cfg_on_action,
    .ctx         = NULL,
};

/* ==================== KEYBOARD & GAMEPAD INPUT MAPPING ==================== */
static bool hid_code_to_ui_key(uint8_t code, uint8_t mod, ui_key_t *out)
{
    bool shift = (mod & 0x22) != 0;
    if ((code == 0x55 && !shift) || (code == 0x25 && shift)) { *out = UI_KEY_STAR; return true; }
    switch (code) {
    case 0x52: *out = UI_KEY_UP;          return true; /* Up */
    case 0x51: *out = UI_KEY_DOWN;        return true; /* Down */
    case 0x50: *out = UI_KEY_BACK;        return true; /* Left -> Back */
    case 0x4F: *out = UI_KEY_ENTER;       return true; /* Right -> Enter */
    case 0x28: case 0x58: *out = UI_KEY_ENTER; return true; /* Enter */
    case 0x29: case 0x2A: *out = UI_KEY_BACK;  return true; /* Esc / Backspace */
    case 0x4B: case 0x2F: *out = UI_KEY_PAGE_UP;     return true; /* PageUp / [ -> Page Up at current focus */
    case 0x4E: case 0x30: *out = UI_KEY_PAGE_DOWN;   return true; /* PageDown / ] -> Page Down at current focus */
    case 0x06: *out = UI_KEY_CONTEXT;     return true; /* C */
    case 0x2C: *out = UI_KEY_ENTER;       return true; /* Space -> Play/Pause or activate */
    case 0x2D: case 0x56: *out = UI_KEY_SCREEN_PREV; return true; /* - / KP - -> Previous tab */
    case 0x2E: case 0x57: *out = UI_KEY_SCREEN_NEXT; return true; /* = / + / KP + -> Next tab */
    case 0x80:            *out = UI_KEY_VOLUME_UP;   return true; /* HID Vol+ */
    case 0x81:            *out = UI_KEY_VOLUME_DOWN; return true; /* HID Vol- */
    case 0x10: case 0x7F: *out = UI_KEY_MUTE;        return true; /* M / HID Mute */
    case 0x16: *out = UI_KEY_SHUFFLE;     return true; /* S */
    case 0x15: *out = UI_KEY_REPEAT;      return true; /* R */
    case 0x14: *out = UI_KEY_QUEUE;       return true; /* Q */
    case 0x1E: case 0x59: *out = UI_KEY_1; return true;
    case 0x1F: case 0x5A: *out = UI_KEY_2; return true;
    case 0x20: case 0x5B: *out = UI_KEY_3; return true;
    case 0x21: case 0x5C: *out = UI_KEY_4; return true;
    case 0x22: case 0x5D: *out = UI_KEY_5; return true;
    case 0x23: case 0x5E: *out = UI_KEY_6; return true;
    case 0x24: case 0x5F: *out = UI_KEY_7; return true;
    default: return false;
    }
}

static void dispatch_ui_key(ui_key_t k)
{
    if (!g_api || !g_api->lvgl_lock) return;
    if (g_api->lvgl_lock(100)) {
        ui_handle_key(k);
        g_api->lvgl_unlock();
    }
    g_api->note_activity();
}

/* ==================== ELF ENTRY POINT ==================== */
__attribute__((visibility("default")))
int app_main(int argc, char **argv)
{
    (void)argc;
    (void)argv;

    g_api = g3k_elf_get_api();
    if (!g_api || !g_api->lvgl_enter || !g_api->lvgl_lock) {
        return -1;
    }

    g_running       = true;
    g_save_pending  = false;
    g_ui_cfg_dirty  = false;
    g_screen_dimmed = false;

    g_api->log_info("mpdremote", "Starting MPD Remote ELF (LVGL-hosted)...");

    app_config_init();
    g_app_config.iap2_mode = true;
    mpd_client_init();

    /* Enter Gadget3000 LVGL-hosted full-screen mode */
    if (!g_api->lvgl_enter()) {
        g_api->log_info("mpdremote", "Failed to enter LVGL-hosted screen");
        return -2;
    }

    if (g_api->lvgl_lock(1000)) {
        ui_system_config_t saved_cfg;
        fill_ui_config(&saved_cfg);
        ui_apply_saved_settings(&saved_cfg);
        ui_set_system_config_changed_cb(ui_system_config_changed);
        ui_set_feedback_cb(ui_feedback_handler);
        ui_set_screen_power_cb(ui_screen_power_handler);
        ui_set_afc_sync_mode(false);
        ui_set_artwork_dir(app_config_artwork_dir());
        char np_cache_dir[192];
        snprintf(np_cache_dir, sizeof(np_cache_dir), "%s/np", app_config_library_dir());
        ui_set_np_cache_dir(np_cache_dir);
        ui_set_device_state(true, false, app_config_sd_ready());
        ui_init();

        if (app_config_sd_ready()) {
            thumb_cache_open((uint32_t)player_library_album_count());
            char pack[192];
            snprintf(pack, sizeof(pack), "%s/thumbs.bin", app_config_library_dir());
            ui_set_thumb_pack_path(pack, player_library_album_count());
            g_api->log_info("mpdremote", "Library id=%s dir=%s albums=%d tracks=%d cached_thumbs=%u",
                            app_config_library_id(), app_config_library_dir(),
                            player_library_album_count(), player_library_track_count(),
                            (unsigned)thumb_cache_count());
        }
        lv_indev_t *touch = (lv_indev_t *)(g_api->lvgl_get_touch_indev ? g_api->lvgl_get_touch_indev() : NULL);
        if (touch) ui_attach_touch(touch);
        g_api->lvgl_unlock();
    }

    mpd_client_start();
    g_api->cfg_register(&kCfgProvider);

    /* Main event & status pump loop */
    uint32_t prev_pad = 0;
    uint32_t pad_rep_btn = 0;
    int64_t  pad_rep_at  = 0;
    int64_t  last_status_us = 0;
    char     active_art_dir[160] = {0};

    while (g_running && !g_api->should_exit()) {
        /* Cooperative system menu pause (Heart / Alt+Z) */
        if (g_api->is_paused && g_api->is_paused()) {
            if (g_screen_dimmed) {
                if (g_api->lvgl_lock(100)) {
                    ui_user_activity();
                    g_api->lvgl_unlock();
                } else {
                    g_screen_dimmed = false;
                    g_api->set_brightness(g_saved_sys_brightness);
                }
            }
            bool resumed = g_api->wait_until_resumed();
            if (!resumed || g_api->should_exit()) {
                g_running = false;
                break;
            }
            /* Latch currently held gamepad buttons so menu close button isn't replayed */
            g3k_elf_gamepad_t pad = {0};
            g_api->input_get_gamepad(&pad);
            prev_pad = pad.connected ? pad.buttons : 0;
            pad_rep_btn = 0;
            g_ui_cfg_dirty = true;
            continue;
        }

        /* 1. Keyboard input */
        g3k_elf_kbd_t kbd = {0};
        g_api->input_get_kbd(&kbd);
        for (int i = 0; i < kbd.pressed_cnt && i < 8; i++) {
            ui_key_t k;
            if (hid_code_to_ui_key(kbd.pressed[i], kbd.mod, &k)) {
                dispatch_ui_key(k);
            }
        }

        /* 2. Gamepad input (edge + D-pad repeat) */
        g3k_elf_gamepad_t pad = {0};
        g_api->input_get_gamepad(&pad);
        uint32_t cur_pad = pad.connected ? pad.buttons : 0;
        uint32_t edge = cur_pad & ~prev_pad;
        prev_pad = cur_pad;
        int64_t now = g_api->time_us();

        if (edge & G3K_PAD_UP)     { dispatch_ui_key(UI_KEY_UP);          pad_rep_btn = G3K_PAD_UP;    pad_rep_at = now + 350000; }
        if (edge & G3K_PAD_DOWN)   { dispatch_ui_key(UI_KEY_DOWN);        pad_rep_btn = G3K_PAD_DOWN;  pad_rep_at = now + 350000; }
        if (edge & G3K_PAD_LEFT)   { dispatch_ui_key(UI_KEY_SCREEN_PREV); }
        if (edge & G3K_PAD_RIGHT)  { dispatch_ui_key(UI_KEY_SCREEN_NEXT); }
        if (edge & G3K_PAD_A)      { dispatch_ui_key(UI_KEY_ENTER); }
        if (edge & G3K_PAD_B)      { dispatch_ui_key(UI_KEY_BACK); }
        if (edge & G3K_PAD_X)      { dispatch_ui_key(UI_KEY_CONTEXT); }
        if (edge & G3K_PAD_Y)      { dispatch_ui_key(UI_KEY_QUEUE); }
        if (edge & G3K_PAD_L)      { dispatch_ui_key(UI_KEY_PAGE_UP); }
        if (edge & G3K_PAD_R)      { dispatch_ui_key(UI_KEY_PAGE_DOWN); }
        if (edge & G3K_PAD_L2)     { dispatch_ui_key(UI_KEY_VOLUME_DOWN); }
        if (edge & G3K_PAD_R2)     { dispatch_ui_key(UI_KEY_VOLUME_UP); }
        if (edge & G3K_PAD_SELECT) { dispatch_ui_key(UI_KEY_STAR); }

        if (pad_rep_btn && (cur_pad & pad_rep_btn)) {
            if (now >= pad_rep_at) {
                dispatch_ui_key(pad_rep_btn == G3K_PAD_UP ? UI_KEY_UP : UI_KEY_DOWN);
                pad_rep_at = now + 90000;
            }
        } else {
            pad_rep_btn = 0;
        }

        /* 3. Periodic UI state & config sync (~500 ms) */
        if (g_ui_cfg_dirty || (now - last_status_us) >= 500000LL) {
            last_status_us = now;
            bool cfg_dirty = g_ui_cfg_dirty;
            g_ui_cfg_dirty = false;

            mpd_state_t st = {0};
            bool have_st = mpd_client_get_state(&st);
            mpd_artwork_status_t art_st = {0};
            mpd_client_artwork_status(&art_st);
            bool sd_ok = app_config_sd_ready();
            bool present = have_st && st.identified;
            bool syncing = have_st && (st.library_syncing ||
                (st.connected && sd_ok && art_st.total > art_st.checked));

            char wifi_st[48] = "WiFi";
            char wifi_ip[32] = "--";
            if (g_api->get_wifi_status) {
                g_api->get_wifi_status(wifi_st, sizeof(wifi_st), wifi_ip, sizeof(wifi_ip));
            }

            g3k_elf_battery_t bat = {0};
            g_api->get_battery(&bat);
            np_battery_status_t np_bat = {
                .available  = bat.present,
                .present    = bat.present,
                .low        = bat.present && bat.percent <= 20 && !bat.charging,
                .voltage_mv = bat.voltage_mv,
                .percent    = bat.present ? bat.percent : -1,
                .state      = !bat.present ? NP_BATTERY_ABSENT
                              : (bat.charging ? (bat.percent >= 99 ? NP_BATTERY_FULL : NP_BATTERY_CHARGING)
                                              : NP_BATTERY_DISCHARGING),
            };

            if (g_api->lvgl_lock(200)) {
                if (cfg_dirty) {
                    ui_system_config_t ucfg;
                    fill_ui_config(&ucfg);
                    ui_set_system_config(&ucfg);
                }
                ui_set_network_status(wifi_st, wifi_ip);
                ui_set_np_battery_status(&np_bat);
                ui_set_mpd_status(mpd_client_status());
                if (strcmp(active_art_dir, app_config_artwork_dir()) != 0) {
                    snprintf(active_art_dir, sizeof(active_art_dir), "%s", app_config_artwork_dir());
                    ui_set_artwork_dir(active_art_dir);
                    char cache[192];
                    snprintf(cache, sizeof(cache), "%s/np", app_config_library_dir());
                    ui_set_np_cache_dir(cache);
                }
                ui_set_device_state(true, present, sd_ok);
                ui_set_library_syncing(syncing);
                g_api->lvgl_unlock();
            }

            if (g_save_pending) {
                g_save_pending = false;
                app_config_save();
            }
        }

        g_api->sleep_ms(16);
    }

    /* ==================== CLEAN TEARDOWN BEFORE ELF UNLOAD ==================== */
    g_api->log_info("mpdremote", "Shutting down MPD Remote cleanly...");
    g_api->cfg_unregister();

    if (g_screen_dimmed) {
        g_screen_dimmed = false;
        g_api->set_brightness(g_saved_sys_brightness);
    }

    if (g_save_pending) {
        g_save_pending = false;
        app_config_save();
    }

    /* 1. Stop network & artwork worker threads first */
    mpd_client_stop();

    /* 2. Stop LVGL timers, callbacks, UI worker threads, and free UI resources */
    if (g_api->lvgl_lock(1000)) {
        ui_deinit();
        g_api->lvgl_unlock();
    }

    /* 3. Stop PPA gradient worker, thumbnail cache, and catalog worker */
    cover_gradient_deinit();
    thumb_cache_deinit();
    player_deinit();

    /* 4. Restore Gadget3000 host screen & destroy our LVGL screen */
    g_api->lvgl_leave();

    g_api->log_info("mpdremote", "MPD Remote shutdown complete");
    return 0;
}
