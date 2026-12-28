#include "core/sys_state.h"
#include "core/sd_config.h"
#include "app_config.h"

#include <string.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_memory_utils.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "esp_log.h"

static const char *TAG = "g3k_state";

/* Legacy NVS namespaces migrated onto /sdcard/Gadget3000/config.json */
#define LEGACY_NVS_NS_SYS "g3k_sys"
#define LEGACY_NVS_NS_NC  "g3k_nc"
#define LEGACY_NVS_NS_SSH "g3k_ssh"
#define LEGACY_NVS_NS_VID "g3k_vid"

static g3k_state_t s_state;
static SemaphoreHandle_t s_mutex = NULL;

static void nvs_load_str(nvs_handle_t h, const char *key, char *dst, size_t max_len, const char *def)
{
    size_t len = max_len;
    if (nvs_get_str(h, key, dst, &len) != ESP_OK) {
        strncpy(dst, def, max_len - 1);
        dst[max_len - 1] = '\0';
    }
}

/* Run an NVS write/erase operation safely on an internal-SRAM stack when called
 * from a PSRAM-stack task (e.g. LVGL), avoiding cache_utils stack sanity asserts. */
typedef struct {
    esp_err_t (*fn)(void *arg);
    void *arg;
    esp_err_t res;
    SemaphoreHandle_t done;
} nvs_sram_req_t;

static void nvs_sram_trampoline(void *pv)
{
    nvs_sram_req_t *req = (nvs_sram_req_t *)pv;
    req->res = req->fn(req->arg);
    xSemaphoreGive(req->done);
    vTaskDeleteWithCaps(NULL);
}

static esp_err_t run_nvs_on_internal_stack(esp_err_t (*fn)(void *), void *arg)
{
    volatile int stack_probe = 0;
    if (!esp_ptr_external_ram((const void *)&stack_probe)) {
        return fn(arg);
    }

    nvs_sram_req_t req = {
        .fn   = fn,
        .arg  = arg,
        .res  = ESP_ERR_NO_MEM,
        .done = xSemaphoreCreateBinary(),
    };
    if (!req.done) return ESP_ERR_NO_MEM;

    BaseType_t ok = xTaskCreateWithCaps(nvs_sram_trampoline, "g3k_nvs", 4096,
                                        &req, 5, NULL,
                                        MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (ok == pdPASS) {
        xSemaphoreTake(req.done, portMAX_DELAY);
    }
    vSemaphoreDelete(req.done);
    return req.res;
}

esp_err_t g3k_state_init(void)
{
    if (!s_mutex) {
        s_mutex = xSemaphoreCreateRecursiveMutex();
    }
    memset(&s_state, 0, sizeof(s_state));

    /* Defaults */
    s_state.wifi.enabled = true;
    s_state.bt.enabled = false;
    s_state.battery.percent = 100;
    s_state.battery.voltage_v = 7.80f;
    s_state.settings.brightness = 85;
    s_state.settings.touch_enabled = true;
    s_state.settings.dim_after_min      = 5;
    s_state.settings.sleep_after_min    = 10;
    s_state.settings.poweroff_after_min = 0;
    s_state.settings.font_delta = 9;
    s_state.settings.usbc_mode     = G3K_USBC_SERIAL_JTAG;
    s_state.settings.theme         = G3K_THEME_GRAY;
    s_state.settings.sound_enabled = true;
    s_state.settings.sound_volume  = 40;
    s_state.settings.md_render     = true;
    s_state.settings.ntp_enabled = true;
    s_state.settings.use_24h = true;
    strcpy(s_state.settings.timezone, "UTC0");
    strcpy(s_state.settings.language, "en");
    s_state.settings.serial_baud       = 115200;
    s_state.settings.serial_eol        = 1; /* CRLF */
    s_state.settings.serial_hex        = false;
    s_state.settings.serial_live       = true; /* Real-time minicom style default */
    s_state.settings.serial_local_echo = false;
    strcpy(s_state.settings.serial_ble_rx, "0000ffe1-0000-1000-8000-00805f9b34fb");
    strcpy(s_state.settings.serial_ble_tx, "0000ffe1-0000-1000-8000-00805f9b34fb");
    s_state.settings.ssh_default_port = 22;
    s_state.settings.ssh_term_type    = 1; /* vt100 */
    s_state.settings.ssh_keepalive    = 30;
    s_state.settings.ssh_timeout      = 10;
    s_state.settings.ssh_live         = true; /* Real-time PTY default */
    strcpy(s_state.settings.weather_city, "Shanghai");
    s_state.settings.weather_lat      = 31.2304f;
    s_state.settings.weather_lon      = 121.4737f;
    strcpy(s_state.nextcloud.remote_dir, "/Gadget3000");
    s_state.nextcloud.auto_sync = true;
    s_state.nextcloud.status = G3K_NC_UNCONFIGURED;
    strcpy(s_state.nextcloud.last_sync_msg, "Not configured");

    /* Load essential Wi-Fi credentials from NVS (works even without SD card) */
    nvs_handle_t h;
    if (nvs_open(G3K_NVS_NS_WIFI, NVS_READONLY, &h) == ESP_OK) {
        nvs_load_str(h, "ssid", s_state.wifi.ssid, sizeof(s_state.wifi.ssid), "");
        nvs_load_str(h, "pass", s_state.wifi.password, sizeof(s_state.wifi.password), "");
        uint8_t en = 1;
        if (nvs_get_u8(h, "en", &en) == ESP_OK) s_state.wifi.enabled = (en != 0);
        nvs_close(h);
    }
    /* Inherit Wi-Fi credentials from Tab5Launcher NVS ("tab5ui") if none saved yet */
    if (s_state.wifi.ssid[0] == '\0' && nvs_open("tab5ui", NVS_READONLY, &h) == ESP_OK) {
        nvs_load_str(h, "wifi_ssid", s_state.wifi.ssid, sizeof(s_state.wifi.ssid), "");
        nvs_load_str(h, "wifi_pwd",  s_state.wifi.password, sizeof(s_state.wifi.password), "");
        nvs_close(h);
    }
    if (s_state.wifi.ssid[0] != '\0') {
        g3k_state_wifi_remember(s_state.wifi.ssid, s_state.wifi.password);
    }

    ESP_LOGI(TAG, "State initialized (WiFi SSID='%s', config primary=%s)",
             s_state.wifi.ssid, G3K_CONFIG_PATH);
    return ESP_OK;
}

void g3k_state_lock(void)
{
    if (s_mutex) xSemaphoreTakeRecursive(s_mutex, portMAX_DELAY);
}

void g3k_state_unlock(void)
{
    if (s_mutex) xSemaphoreGiveRecursive(s_mutex);
}

g3k_state_t *g3k_state_get(void)
{
    return &s_state;
}

void g3k_state_update_periph_mask(g3k_peripherals_t *p)
{
    uint32_t m = G3K_PERIPH_NONE;
    if (p->keyboard_count > 0) m |= G3K_PERIPH_KEYBOARD;
    if (p->scanner_count > 0)  m |= G3K_PERIPH_SCANNER;
    if (p->mouse_count > 0)    m |= G3K_PERIPH_MOUSE;
    if (p->gamepad_count > 0)  m |= G3K_PERIPH_GAMEPAD;
    if (p->serial_count > 0)   m |= G3K_PERIPH_USB_SERIAL;
    if (p->uvc_count > 0)      m |= G3K_PERIPH_UVC_CAM;
    p->periph_mask = m;
}

int g3k_state_periph_total_count(const g3k_peripherals_t *p)
{
    int n = p->keyboard_count +
            p->scanner_count +
            p->mouse_count +
            p->gamepad_count +
            p->serial_count +
            p->uvc_count;
    return n;
}

static esp_err_t save_wifi_nvs_impl(void *arg)
{
    (void)arg;
    char ssid[sizeof(s_state.wifi.ssid)];
    char pass[sizeof(s_state.wifi.password)];
    uint8_t en;

    g3k_state_lock();
    memcpy(ssid, s_state.wifi.ssid, sizeof(ssid));
    memcpy(pass, s_state.wifi.password, sizeof(pass));
    en = s_state.wifi.enabled ? 1 : 0;
    g3k_state_unlock();

    /* Skip flash write when NVS already holds identical Wi-Fi credentials */
    nvs_handle_t h;
    if (nvs_open(G3K_NVS_NS_WIFI, NVS_READONLY, &h) == ESP_OK) {
        char cur_ssid[sizeof(ssid)] = {0};
        char cur_pass[sizeof(pass)] = {0};
        uint8_t cur_en = 2;
        size_t s_len = sizeof(cur_ssid);
        size_t p_len = sizeof(cur_pass);
        bool same = (nvs_get_str(h, "ssid", cur_ssid, &s_len) == ESP_OK) &&
                    (nvs_get_str(h, "pass", cur_pass, &p_len) == ESP_OK) &&
                    (nvs_get_u8(h, "en", &cur_en) == ESP_OK) &&
                    (strcmp(cur_ssid, ssid) == 0) &&
                    (strcmp(cur_pass, pass) == 0) &&
                    (cur_en == en);
        nvs_close(h);
        if (same) return ESP_OK;
    }

    esp_err_t err = nvs_open(G3K_NVS_NS_WIFI, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;

    nvs_set_str(h, "ssid", ssid);
    nvs_set_str(h, "pass", pass);
    nvs_set_u8(h, "en", en);

    err = nvs_commit(h);
    nvs_close(h);
    return err;
}

static esp_err_t save_wifi_nvs(void)
{
    return run_nvs_on_internal_stack(save_wifi_nvs_impl, NULL);
}

/* One-time legacy NVS reader: only used when /sdcard/Gadget3000/config.json
 * does not exist yet so existing user settings migrate cleanly onto SD. */
static void load_legacy_nvs_for_migration(void)
{
    nvs_handle_t h;
    g3k_state_lock();

    if (nvs_open(LEGACY_NVS_NS_SYS, NVS_READONLY, &h) == ESP_OK) {
        nvs_load_str(h, "tz", s_state.settings.timezone, sizeof(s_state.settings.timezone), "UTC0");
        nvs_load_str(h, "lang", s_state.settings.language, sizeof(s_state.settings.language), "en");
        uint8_t u8 = 0;
        if (nvs_get_u8(h, "ntp", &u8) == ESP_OK) s_state.settings.ntp_enabled = (u8 != 0);
        if (nvs_get_u8(h, "use24h", &u8) == ESP_OK) s_state.settings.use_24h = (u8 != 0);
        int32_t br = 85;
        if (nvs_get_i32(h, "bright", &br) == ESP_OK && br >= 10 && br <= 100) {
            s_state.settings.brightness = (int)br;
        }
        uint16_t pm = 0;
        if (nvs_get_u16(h, "dim_m", &pm) == ESP_OK && pm <= 120) s_state.settings.dim_after_min = pm;
        if (nvs_get_u16(h, "slp_m", &pm) == ESP_OK && pm <= 240) s_state.settings.sleep_after_min = pm;
        if (nvs_get_u16(h, "off_m", &pm) == ESP_OK && pm <= 480) s_state.settings.poweroff_after_min = pm;
        int32_t fd = 9;
        if (nvs_get_i32(h, "fdelta", &fd) == ESP_OK && fd >= 6 && fd <= 15) {
            s_state.settings.font_delta = (fd >= 12) ? 12 : 9;
        }
        if (nvs_get_u8(h, "usbc", &u8) == ESP_OK && u8 <= 1) s_state.settings.usbc_mode = u8;
        if (nvs_get_u8(h, "theme", &u8) == ESP_OK && u8 <= 1) s_state.settings.theme = u8;
        if (nvs_get_u8(h, "snd_en", &u8) == ESP_OK) s_state.settings.sound_enabled = (u8 != 0);
        int32_t vol = 40;
        if (nvs_get_i32(h, "snd_vol", &vol) == ESP_OK && vol >= 0 && vol <= 100) {
            s_state.settings.sound_volume = (int)vol;
        }
        if (nvs_get_u8(h, "ime", &u8) == ESP_OK && u8 <= 1) s_state.settings.ime_scheme = u8;
        if (nvs_get_u8(h, "md_ren", &u8) == ESP_OK) s_state.settings.md_render = (u8 != 0);
        int32_t ezoom = 0;
        if (nvs_get_i32(h, "ed_zoom", &ezoom) == ESP_OK && ezoom >= -8 && ezoom <= 16) {
            s_state.settings.editor_zoom = (int)ezoom;
        }
        uint32_t u32 = 0;
        if (nvs_get_u32(h, "ser_baud", &u32) == ESP_OK && u32 >= 1200 && u32 <= 2000000) {
            s_state.settings.serial_baud = u32;
        }
        if (nvs_get_u8(h, "ser_eol", &u8) == ESP_OK && u8 <= 3) s_state.settings.serial_eol = u8;
        if (nvs_get_u8(h, "ser_hex", &u8) == ESP_OK) s_state.settings.serial_hex = (u8 != 0);
        if (nvs_get_u8(h, "ser_live", &u8) == ESP_OK) s_state.settings.serial_live = (u8 != 0);
        if (nvs_get_u8(h, "ser_echo", &u8) == ESP_OK) s_state.settings.serial_local_echo = (u8 != 0);
        nvs_load_str(h, "ble_rx", s_state.settings.serial_ble_rx, sizeof(s_state.settings.serial_ble_rx),
                     "0000ffe1-0000-1000-8000-00805f9b34fb");
        nvs_load_str(h, "ble_tx", s_state.settings.serial_ble_tx, sizeof(s_state.settings.serial_ble_tx),
                     "0000ffe1-0000-1000-8000-00805f9b34fb");
        nvs_load_str(h, "ble_mac", s_state.settings.serial_ble_mac, sizeof(s_state.settings.serial_ble_mac), "");
        if (nvs_get_u8(h, "ble_at", &u8) == ESP_OK) s_state.settings.serial_ble_atype = u8;
        nvs_load_str(h, "ble_nm", s_state.settings.serial_ble_name, sizeof(s_state.settings.serial_ble_name), "");
        nvs_load_str(h, "rem_mac", s_state.settings.remote_ble_mac, sizeof(s_state.settings.remote_ble_mac), "");
        if (nvs_get_u8(h, "rem_at", &u8) == ESP_OK) s_state.settings.remote_ble_atype = u8;
        nvs_load_str(h, "rem_nm", s_state.settings.remote_ble_name, sizeof(s_state.settings.remote_ble_name), "");
        uint16_t u16 = 0;
        if (nvs_get_u16(h, "ssh_port", &u16) == ESP_OK && u16 > 0) s_state.settings.ssh_default_port = u16;
        if (nvs_get_u8(h, "ssh_term", &u8) == ESP_OK && u8 <= 2) s_state.settings.ssh_term_type = u8;
        if (nvs_get_u16(h, "ssh_ka", &u16) == ESP_OK) s_state.settings.ssh_keepalive = u16;
        if (nvs_get_u16(h, "ssh_to", &u16) == ESP_OK && u16 >= 3 && u16 <= 120) s_state.settings.ssh_timeout = u16;
        if (nvs_get_u8(h, "ssh_live", &u8) == ESP_OK) s_state.settings.ssh_live = (u8 != 0);
        nvs_close(h);
    }

    if (nvs_open(LEGACY_NVS_NS_NC, NVS_READONLY, &h) == ESP_OK) {
        nvs_load_str(h, "url", s_state.nextcloud.url, sizeof(s_state.nextcloud.url), "");
        nvs_load_str(h, "user", s_state.nextcloud.username, sizeof(s_state.nextcloud.username), "");
        nvs_load_str(h, "pass", s_state.nextcloud.password, sizeof(s_state.nextcloud.password), "");
        nvs_load_str(h, "dir", s_state.nextcloud.remote_dir, sizeof(s_state.nextcloud.remote_dir), "/Gadget3000");
        uint8_t auto_s = 1;
        if (nvs_get_u8(h, "auto_v2", &auto_s) == ESP_OK) s_state.nextcloud.auto_sync = (auto_s != 0);
        if (s_state.nextcloud.url[0] != '\0') {
            s_state.nextcloud.status = G3K_NC_IDLE;
            strcpy(s_state.nextcloud.last_sync_msg, "Ready");
        }
        nvs_close(h);
    }

    if (nvs_open(LEGACY_NVS_NS_SSH, NVS_READONLY, &h) == ESP_OK) {
        uint32_t cnt = 0;
        size_t sz = 0;
        if (nvs_get_u32(h, "cnt", &cnt) == ESP_OK && cnt <= G3K_MAX_SSH_HOSTS &&
            nvs_get_blob(h, "profs", NULL, &sz) == ESP_OK && cnt > 0 &&
            sz == cnt * sizeof(g3k_ssh_host_t)) {
            if (nvs_get_blob(h, "profs", s_state.ssh_hosts, &sz) == ESP_OK) {
                s_state.ssh_host_count = cnt;
            }
        }
        nvs_close(h);
    }

    if (nvs_open(LEGACY_NVS_NS_VID, NVS_READONLY, &h) == ESP_OK) {
        uint32_t cnt = 0;
        size_t sz = sizeof(s_state.streams);
        if (nvs_get_u32(h, "cnt", &cnt) == ESP_OK && cnt <= G3K_MAX_STREAMS) {
            if (nvs_get_blob(h, "list", s_state.streams, &sz) == ESP_OK) {
                s_state.stream_count = cnt;
            }
        }
        nvs_close(h);
    }

    g3k_state_unlock();
}

static esp_err_t erase_legacy_nvs_impl(void *arg)
{
    (void)arg;
    static const char *k_legacy_ns[] = {
        LEGACY_NVS_NS_SYS,
        LEGACY_NVS_NS_NC,
        LEGACY_NVS_NS_SSH,
        LEGACY_NVS_NS_VID,
    };

    int cleaned = 0;
    for (size_t i = 0; i < sizeof(k_legacy_ns) / sizeof(k_legacy_ns[0]); i++) {
        /* Check if namespace has any entries before opening RW to avoid flash wear */
        nvs_iterator_t it = NULL;
        esp_err_t find_err = nvs_entry_find("nvs", k_legacy_ns[i], NVS_TYPE_ANY, &it);
        if (it) nvs_release_iterator(it);
        if (find_err != ESP_OK) continue;

        nvs_handle_t h;
        if (nvs_open(k_legacy_ns[i], NVS_READWRITE, &h) == ESP_OK) {
            if (nvs_erase_all(h) == ESP_OK && nvs_commit(h) == ESP_OK) {
                cleaned++;
                ESP_LOGI(TAG, "Reclaimed legacy NVS namespace '%s'", k_legacy_ns[i]);
            }
            nvs_close(h);
        }
    }

    nvs_stats_t st;
    if (nvs_get_stats(NULL, &st) == ESP_OK) {
        ESP_LOGI(TAG, "NVS usage: used=%u free=%u total=%u entries (cleaned=%d legacy ns)",
                 (unsigned)st.used_entries, (unsigned)st.free_entries,
                 (unsigned)st.total_entries, cleaned);
    }
    return ESP_OK;
}

static void erase_legacy_nvs_namespaces(void)
{
    run_nvs_on_internal_stack(erase_legacy_nvs_impl, NULL);
}

esp_err_t g3k_state_load_sd(void)
{
    esp_err_t err = g3k_sd_config_load();
    if (err == ESP_OK) {
        /* Keep essential Wi-Fi credentials synced to NVS (only writes if changed) */
        save_wifi_nvs();
        /* Reclaim any legacy non-Wi-Fi Gadget3000 NVS entries */
        erase_legacy_nvs_namespaces();
        return ESP_OK;
    }
    if (err == ESP_ERR_NOT_FOUND) {
        /* First run on this SD card: migrate any legacy NVS settings to config.json */
        load_legacy_nvs_for_migration();
        esp_err_t serr = g3k_sd_config_save();
        if (serr == ESP_OK) {
            save_wifi_nvs();
            erase_legacy_nvs_namespaces();
        }
        return serr;
    }
    return err;
}

esp_err_t g3k_state_save_settings(void)
{
    return g3k_sd_config_save();
}

void g3k_state_wifi_remember(const char *ssid, const char *password)
{
    if (!ssid || !ssid[0]) return;
    if (!password) password = "";

    g3k_state_lock();
    g3k_wifi_state_t *w = &s_state.wifi;
    char s_copy[sizeof(w->ssid)];
    char p_copy[sizeof(w->password)];
    snprintf(s_copy, sizeof(s_copy), "%s", ssid);
    snprintf(p_copy, sizeof(p_copy), "%s", password);

    snprintf(w->ssid, sizeof(w->ssid), "%s", s_copy);
    snprintf(w->password, sizeof(w->password), "%s", p_copy);

    size_t pos = w->saved_count;
    for (size_t i = 0; i < w->saved_count; i++) {
        if (strcmp(w->saved[i].ssid, s_copy) == 0) {
            pos = i;
            break;
        }
    }

    if (pos < w->saved_count) {
        if (pos > 0) {
            memmove(&w->saved[1], &w->saved[0], pos * sizeof(g3k_wifi_cred_t));
        }
    } else {
        size_t keep = w->saved_count < (G3K_MAX_SAVED_WIFI - 1)
                      ? w->saved_count : (G3K_MAX_SAVED_WIFI - 1);
        if (keep > 0) {
            memmove(&w->saved[1], &w->saved[0], keep * sizeof(g3k_wifi_cred_t));
        }
        w->saved_count = keep + 1;
    }

    snprintf(w->saved[0].ssid, sizeof(w->saved[0].ssid), "%s", s_copy);
    snprintf(w->saved[0].password, sizeof(w->saved[0].password), "%s", p_copy);
    g3k_state_unlock();
}

bool g3k_state_wifi_find_saved(const char *ssid, char *pass_out, size_t pass_sz)
{
    if (!ssid || !ssid[0]) return false;
    bool found = false;
    g3k_state_lock();
    const g3k_wifi_state_t *w = &s_state.wifi;
    for (size_t i = 0; i < w->saved_count; i++) {
        if (strcmp(w->saved[i].ssid, ssid) == 0) {
            if (pass_out && pass_sz > 0) {
                snprintf(pass_out, pass_sz, "%s", w->saved[i].password);
            }
            found = true;
            break;
        }
    }
    g3k_state_unlock();
    return found;
}

bool g3k_state_wifi_forget(const char *ssid)
{
    if (!ssid || !ssid[0]) return false;
    bool removed = false;
    g3k_state_lock();
    g3k_wifi_state_t *w = &s_state.wifi;
    for (size_t i = 0; i < w->saved_count; i++) {
        if (strcmp(w->saved[i].ssid, ssid) == 0) {
            if (i + 1 < w->saved_count) {
                memmove(&w->saved[i], &w->saved[i + 1],
                        (w->saved_count - i - 1) * sizeof(g3k_wifi_cred_t));
            }
            w->saved_count--;
            memset(&w->saved[w->saved_count], 0, sizeof(g3k_wifi_cred_t));
            removed = true;
            break;
        }
    }
    if (removed && strcmp(w->ssid, ssid) == 0) {
        w->ssid[0]     = '\0';
        w->password[0] = '\0';
    }
    g3k_state_unlock();
    return removed;
}

esp_err_t g3k_state_save_wifi(void)
{
    esp_err_t err = save_wifi_nvs();
    g3k_sd_config_save();
    return err;
}

esp_err_t g3k_state_save_nextcloud(void)
{
    return g3k_sd_config_save();
}

esp_err_t g3k_state_save_ssh(void)
{
    return g3k_sd_config_save();
}

esp_err_t g3k_state_save_streams(void)
{
    return g3k_sd_config_save();
}
