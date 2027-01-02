#include "app_config.h"
#include "core/g3k_elf_sdk.h"
#include "fast_scroll.h"
#include "volume_grid.h"
#include "cJSON.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

app_config_t g_app_config;

static char s_library_short[16];
static char s_library_dir[160]    = APP_CONFIG_ROOT;
static char s_library_bin[192]    = APP_CONFIG_ROOT "/library.bin";
static char s_library_stars[192]  = APP_CONFIG_ROOT "/stars.csv";
static char s_artwork_dir[192]    = APP_CONFIG_ROOT "/covers";

static void ensure_dir(const char *path)
{
    struct stat st;
    if (stat(path, &st) != 0) {
        mkdir(path, 0775);
    }
}

static bool is_hex_str(const char *s, size_t n)
{
    if (n == 0) return false;
    for (size_t i = 0; i < n; i++) {
        if (!isxdigit((unsigned char)s[i])) return false;
    }
    return true;
}

static void library_base_id(const char *id, char *out, size_t out_len)
{
    out[0] = '\0';
    if (!id) return;
    for (const char *p = id; *p != '\0'; p++) {
        if (strlen(p) < 36) break;
        if (is_hex_str(p, 8) && p[8] == '-' &&
            is_hex_str(p + 9, 4) && p[13] == '-' &&
            is_hex_str(p + 14, 4) && p[18] == '-' &&
            is_hex_str(p + 19, 4) && p[23] == '-' &&
            is_hex_str(p + 24, 12)) {
            size_t n = out_len > 36 ? 36 : out_len - 1;
            memcpy(out, p, n);
            out[n] = '\0';
            for (size_t i = 0; i < n; i++) out[i] = (char)toupper((unsigned char)out[i]);
            return;
        }
    }
    snprintf(out, out_len, "%s", id);
}

static void library_short_from_id(const char *id, char *out, size_t out_len)
{
    out[0] = '\0';
    if (!id || !id[0]) return;

    /* Match original mpdtab5 layout: prefer the last hyphen-separated 8-hex-digit
     * segment (e.g. "MPD-A1B2C3D4" -> "A1B2C3D4") for FAT 8.3-safe /sdcard/mpd/lib/<short8>/. */
    const char *best = NULL;
    const char *p = id;
    while (*p != '\0') {
        const char *start = p;
        while (*p != '\0' && *p != '-') p++;
        size_t n = (size_t)(p - start);
        if (n == 8 && is_hex_str(start, n)) best = start;
        if (*p == '-') p++;
    }
    if (best != NULL) {
        snprintf(out, out_len, "%.8s", best);
        for (size_t i = 0; out[i] != '\0'; i++) {
            out[i] = (char)toupper((unsigned char)out[i]);
        }
        return;
    }

    /* Fallback: last 8 alphanumeric characters. */
    size_t n = strlen(id);
    size_t used = 0;
    for (size_t i = n; i > 0 && used < 8 && used + 1 < out_len; ) {
        i--;
        if (isalnum((unsigned char)id[i])) {
            memmove(out + 1, out, used);
            out[0] = (char)toupper((unsigned char)id[i]);
            used++;
        }
    }
    out[used] = '\0';
}

static void set_defaults(void)
{
    memset(&g_app_config, 0, sizeof(g_app_config));
    g_app_config.screen_flip                   = 0;
    g_app_config.wifi_mode                     = 0;
    g_app_config.sound_enabled                 = true;
    g_app_config.sound_mode                    = 2;
    g_app_config.volume                        = 50;
    g_app_config.volume_steps                  = 64;
    g_app_config.sort_field                    = 0;
    g_app_config.sort_desc                     = true;
    g_app_config.song_sort_field               = 0;
    g_app_config.song_sort_desc                = true;
    g_app_config.menubar_left                  = true;
    g_app_config.touch_enabled                 = true;
    g_app_config.pagination_size               = 0;
    g_app_config.np_bg_mode                    = 2; /* gradient */
    g_app_config.fast_scroll_enabled           = true;
    g_app_config.fast_scroll_pages             = 2;
    g_app_config.fast_scroll_trigger_window_ms = 550;
    g_app_config.fast_scroll_hold_ms           = 300;
    g_app_config.screen_off_minutes            = 0;
    g_app_config.theme                         = 0;
    g_app_config.iap2_mode                     = true;
}

static void compute_library_paths(void)
{
    library_short_from_id(g_app_config.library_id, s_library_short, sizeof(s_library_short));
    if (s_library_short[0]) {
        snprintf(s_library_dir, sizeof(s_library_dir), APP_CONFIG_ROOT "/lib/%s", s_library_short);
        snprintf(s_library_bin, sizeof(s_library_bin), "%s/library.bin", s_library_dir);
        snprintf(s_library_stars, sizeof(s_library_stars), "%s/stars.csv", s_library_dir);
        snprintf(s_artwork_dir, sizeof(s_artwork_dir), "%s/covers", s_library_dir);
        if (app_config_sd_ready()) {
            ensure_dir(APP_CONFIG_ROOT);
            ensure_dir(APP_CONFIG_ROOT "/lib");
            ensure_dir(s_library_dir);
            ensure_dir(s_artwork_dir);
        }
    } else {
        snprintf(s_library_dir, sizeof(s_library_dir), APP_CONFIG_ROOT);
        snprintf(s_library_bin, sizeof(s_library_bin), APP_CONFIG_ROOT "/library.bin");
        snprintf(s_library_stars, sizeof(s_library_stars), APP_CONFIG_ROOT "/stars.csv");
        snprintf(s_artwork_dir, sizeof(s_artwork_dir), APP_CONFIG_ROOT "/covers");
        if (app_config_sd_ready()) {
            ensure_dir(APP_CONFIG_ROOT);
            ensure_dir(s_artwork_dir);
        }
    }
}

bool app_config_sd_ready(void)
{
    const g3k_elf_api_t *api = g3k_elf_get_api();
    if (api && api->sd_is_mounted) return api->sd_is_mounted();
    struct stat st;
    return stat(APP_CONFIG_SD_MOUNT, &st) == 0;
}

esp_err_t app_config_init(void)
{
    set_defaults();
    const g3k_elf_api_t *api = g3k_elf_get_api();
    if (api) {
        g_app_config.volume = (uint8_t)api->audio_get_volume();
        if (api->get_touch_enabled) {
            g_app_config.touch_enabled = api->get_touch_enabled();
        }
    }

    if (!app_config_sd_ready()) {
        compute_library_paths();
        return ESP_OK;
    }

    ensure_dir(APP_CONFIG_ROOT);
    FILE *f = fopen(APP_CONFIG_PATH, "rb");
    if (!f) f = fopen(APP_CONFIG_PATH ".bak", "rb");
    if (f) {
        char buf[2048];
        size_t n = fread(buf, 1, sizeof(buf) - 1, f);
        fclose(f);
        buf[n] = '\0';
        cJSON *j = cJSON_Parse(buf);
        if (j) {
            const cJSON *v;
            if ((v = cJSON_GetObjectItemCaseSensitive(j, "sound_mode")) && cJSON_IsNumber(v)) {
                g_app_config.sound_mode = (uint8_t)(v->valueint < 0 ? 0 : (v->valueint > 2 ? 2 : v->valueint));
                g_app_config.sound_enabled = g_app_config.sound_mode != 0;
            }
            if ((v = cJSON_GetObjectItemCaseSensitive(j, "volume_steps")) && cJSON_IsNumber(v)) {
                int s = v->valueint;
                if (s == 16 || s == 64 || s == 2 || s == 5) g_app_config.volume_steps = (uint8_t)s;
            }
            if ((v = cJSON_GetObjectItemCaseSensitive(j, "sort_field")) && cJSON_IsNumber(v))
                g_app_config.sort_field = (uint8_t)v->valueint;
            if ((v = cJSON_GetObjectItemCaseSensitive(j, "sort_desc")) && cJSON_IsBool(v))
                g_app_config.sort_desc = cJSON_IsTrue(v);
            if ((v = cJSON_GetObjectItemCaseSensitive(j, "song_sort_field")) && cJSON_IsNumber(v))
                g_app_config.song_sort_field = (uint8_t)v->valueint;
            if ((v = cJSON_GetObjectItemCaseSensitive(j, "song_sort_desc")) && cJSON_IsBool(v))
                g_app_config.song_sort_desc = cJSON_IsTrue(v);
            if ((v = cJSON_GetObjectItemCaseSensitive(j, "menubar_left")) && cJSON_IsBool(v))
                g_app_config.menubar_left = cJSON_IsTrue(v);
            if ((v = cJSON_GetObjectItemCaseSensitive(j, "pagination_size")) && cJSON_IsNumber(v)) {
                int p = v->valueint;
                g_app_config.pagination_size = (p == 64 || p == 96) ? (uint8_t)p : 0;
            }
            if ((v = cJSON_GetObjectItemCaseSensitive(j, "np_bg_mode")) && cJSON_IsNumber(v)) {
                int m = v->valueint;
                /* Normalize legacy blurred mode (1) and invalid values to Cover Gradient (2). */
                g_app_config.np_bg_mode = (m == 0) ? 0u : 2u;
            }
            if ((v = cJSON_GetObjectItemCaseSensitive(j, "fast_scroll_enabled")) && cJSON_IsBool(v))
                g_app_config.fast_scroll_enabled = cJSON_IsTrue(v);
            if ((v = cJSON_GetObjectItemCaseSensitive(j, "fast_scroll_pages")) && cJSON_IsNumber(v)) {
                int p = v->valueint;
                g_app_config.fast_scroll_pages = (p >= 1 && p <= 5) ? (uint8_t)p : 2;
            }
            if ((v = cJSON_GetObjectItemCaseSensitive(j, "fast_scroll_trigger_window_ms")) && cJSON_IsNumber(v))
                g_app_config.fast_scroll_trigger_window_ms = (uint16_t)fast_scroll_trigger_window_normalize(v->valueint);
            if ((v = cJSON_GetObjectItemCaseSensitive(j, "fast_scroll_hold_ms")) && cJSON_IsNumber(v))
                g_app_config.fast_scroll_hold_ms = (uint16_t)fast_scroll_hold_normalize(v->valueint);
            if ((v = cJSON_GetObjectItemCaseSensitive(j, "screen_off_minutes")) && cJSON_IsNumber(v)) {
                int m = v->valueint;
                g_app_config.screen_off_minutes = (m == 30 || m == 60) ? (uint8_t)m : 0;
            }
            if ((v = cJSON_GetObjectItemCaseSensitive(j, "theme")) && cJSON_IsNumber(v)) {
                int t = v->valueint;
                g_app_config.theme = (t >= 0 && t <= 2) ? (uint8_t)t : 0;
            }
            cJSON_Delete(j);
        }
    }

    compute_library_paths();
    return ESP_OK;
}

esp_err_t app_config_save(void)
{
    if (!app_config_sd_ready()) return ESP_ERR_INVALID_STATE;
    ensure_dir(APP_CONFIG_ROOT);

    cJSON *j = cJSON_CreateObject();
    if (!j) return ESP_ERR_NO_MEM;
    cJSON_AddNumberToObject(j, "sound_mode",                    g_app_config.sound_mode);
    cJSON_AddNumberToObject(j, "volume_steps",                  g_app_config.volume_steps);
    cJSON_AddNumberToObject(j, "sort_field",                    g_app_config.sort_field);
    cJSON_AddBoolToObject  (j, "sort_desc",                     g_app_config.sort_desc);
    cJSON_AddNumberToObject(j, "song_sort_field",               g_app_config.song_sort_field);
    cJSON_AddBoolToObject  (j, "song_sort_desc",                g_app_config.song_sort_desc);
    cJSON_AddBoolToObject  (j, "menubar_left",                  g_app_config.menubar_left);
    cJSON_AddNumberToObject(j, "pagination_size",               g_app_config.pagination_size);
    cJSON_AddNumberToObject(j, "np_bg_mode",                    g_app_config.np_bg_mode);
    cJSON_AddBoolToObject  (j, "fast_scroll_enabled",           g_app_config.fast_scroll_enabled);
    cJSON_AddNumberToObject(j, "fast_scroll_pages",             g_app_config.fast_scroll_pages);
    cJSON_AddNumberToObject(j, "fast_scroll_trigger_window_ms", g_app_config.fast_scroll_trigger_window_ms);
    cJSON_AddNumberToObject(j, "fast_scroll_hold_ms",           g_app_config.fast_scroll_hold_ms);
    cJSON_AddNumberToObject(j, "screen_off_minutes",            g_app_config.screen_off_minutes);
    cJSON_AddNumberToObject(j, "theme",                         g_app_config.theme);

    char *text = cJSON_PrintUnformatted(j);
    cJSON_Delete(j);
    if (!text) return ESP_ERR_NO_MEM;

    FILE *f = fopen(APP_CONFIG_PATH ".tmp", "wb");
    bool ok = false;
    if (f) {
        size_t len = strlen(text);
        ok = (fwrite(text, 1, len, f) == len);
        ok = (fflush(f) == 0) && ok;
        ok = (fclose(f) == 0) && ok;
    }
    free(text);
    if (!ok) {
        remove(APP_CONFIG_PATH ".tmp");
        return ESP_FAIL;
    }
    remove(APP_CONFIG_PATH ".bak");
    rename(APP_CONFIG_PATH, APP_CONFIG_PATH ".bak");
    if (rename(APP_CONFIG_PATH ".tmp", APP_CONFIG_PATH) != 0) {
        rename(APP_CONFIG_PATH ".bak", APP_CONFIG_PATH);
        return ESP_FAIL;
    }
    return ESP_OK;
}

const char *app_config_library_id(void)         { return g_app_config.library_id; }
const char *app_config_library_short(void)      { return s_library_short; }
const char *app_config_library_dir(void)        { return s_library_dir; }
const char *app_config_library_bin_path(void)   { return s_library_bin; }
const char *app_config_library_stars_path(void) { return s_library_stars; }
const char *app_config_artwork_dir(void)        { return s_artwork_dir; }

esp_err_t app_config_set_library_id(const char *id)
{
    char base[128];
    library_base_id(id, base, sizeof(base));
    snprintf(g_app_config.library_id, sizeof(g_app_config.library_id), "%s", base);
    compute_library_paths();
    return ESP_OK;
}
