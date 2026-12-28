#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define APP_CONFIG_SD_MOUNT   "/sdcard"
#define APP_CONFIG_ROOT       APP_CONFIG_SD_MOUNT "/mpd"
#define APP_CONFIG_PATH       APP_CONFIG_ROOT "/config.json"

typedef struct {
    uint16_t screen_flip;
    uint8_t  wifi_mode;
    bool     sound_enabled;
    uint8_t  sound_mode;
    uint8_t  volume;
    uint8_t  volume_steps;
    char     ap_ssid[33];
    char     library_id[128];

    uint8_t  sort_field;
    bool     sort_desc;
    uint8_t  song_sort_field;
    bool     song_sort_desc;
    bool     menubar_left;
    bool     touch_enabled;
    uint8_t  pagination_size;
    uint8_t  np_bg_mode;
    bool     fast_scroll_enabled;
    uint8_t  fast_scroll_pages;
    uint16_t fast_scroll_trigger_window_ms;
    uint16_t fast_scroll_hold_ms;
    uint8_t  screen_off_minutes;
    uint8_t  theme;
    bool     debug_log;
    bool     charge_enabled;
    bool     qc_high;
    bool     iap2_mode;
} app_config_t;

extern app_config_t g_app_config;

esp_err_t   app_config_init(void);
esp_err_t   app_config_save(void);
bool        app_config_sd_ready(void);
static inline bool app_config_sd_ensure(void) { return app_config_sd_ready(); }
const char *app_config_library_id(void);
const char *app_config_library_short(void);
const char *app_config_library_dir(void);
const char *app_config_library_bin_path(void);
const char *app_config_library_stars_path(void);
const char *app_config_artwork_dir(void);
esp_err_t   app_config_set_library_id(const char *id);

#ifdef __cplusplus
}
#endif
