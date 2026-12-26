#include "core/sys_state.h"
#include "core/sd_config.h"
#include "app_config.h"

#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "esp_log.h"

static const char *TAG = "g3k_state";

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
    s_state.settings.dim_after_min      = 5;
    s_state.settings.sleep_after_min    = 10;
    s_state.settings.poweroff_after_min = 0;
    s_state.settings.font_delta = 6;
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
    strcpy(s_state.nextcloud.remote_dir, "/Gadget3000");
    s_state.nextcloud.auto_sync = true;
    s_state.nextcloud.status = G3K_NC_UNCONFIGURED;
    strcpy(s_state.nextcloud.last_sync_msg, "Not configured");

    /* Load saved settings from NVS */
    nvs_handle_t h;
    if (nvs_open(G3K_NVS_NS_SYS, NVS_READONLY, &h) == ESP_OK) {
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
        int32_t fd = 6;
        if (nvs_get_i32(h, "fdelta", &fd) == ESP_OK && fd >= 6 && fd <= 12) {
            s_state.settings.font_delta = (fd >= 9) ? 9 : 6;
        }
        if (nvs_get_u8(h, "usbc", &u8) == ESP_OK && u8 <= 1) {
            s_state.settings.usbc_mode = u8;
        }
        if (nvs_get_u8(h, "theme", &u8) == ESP_OK && u8 <= 1) {
            s_state.settings.theme = u8;
        }
        if (nvs_get_u8(h, "snd_en", &u8) == ESP_OK) {
            s_state.settings.sound_enabled = (u8 != 0);
        }
        int32_t vol = 40;
        if (nvs_get_i32(h, "snd_vol", &vol) == ESP_OK && vol >= 0 && vol <= 100) {
            s_state.settings.sound_volume = (int)vol;
        }
        if (nvs_get_u8(h, "ime", &u8) == ESP_OK && u8 <= 1) {
            s_state.settings.ime_scheme = u8;
        }
        if (nvs_get_u8(h, "md_ren", &u8) == ESP_OK) {
            s_state.settings.md_render = (u8 != 0);
        }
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

    if (nvs_open(G3K_NVS_NS_NC, NVS_READONLY, &h) == ESP_OK) {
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

    if (nvs_open(G3K_NVS_NS_SSH, NVS_READONLY, &h) == ESP_OK) {
        typedef struct {
            char     name[32];
            char     host[64];
            uint16_t port;
            char     user[32];
            char     pass[64];
        } g3k_ssh_host_v1_t;
        uint32_t cnt = 0;
        size_t sz = 0;
        if (nvs_get_u32(h, "cnt", &cnt) == ESP_OK && cnt <= G3K_MAX_SSH_HOSTS &&
            nvs_get_blob(h, "profs", NULL, &sz) == ESP_OK && cnt > 0) {
            if (sz == cnt * sizeof(g3k_ssh_host_t)) {
                if (nvs_get_blob(h, "profs", s_state.ssh_hosts, &sz) == ESP_OK) {
                    s_state.ssh_host_count = cnt;
                }
            } else if (sz == cnt * sizeof(g3k_ssh_host_v1_t)) {
                g3k_ssh_host_v1_t *old = calloc(cnt, sizeof(g3k_ssh_host_v1_t));
                if (old && nvs_get_blob(h, "profs", old, &sz) == ESP_OK) {
                    memset(s_state.ssh_hosts, 0, sizeof(s_state.ssh_hosts));
                    for (uint32_t i = 0; i < cnt; i++) {
                        memcpy(s_state.ssh_hosts[i].name, old[i].name, sizeof(old[i].name));
                        memcpy(s_state.ssh_hosts[i].host, old[i].host, sizeof(old[i].host));
                        s_state.ssh_hosts[i].port = old[i].port;
                        memcpy(s_state.ssh_hosts[i].user, old[i].user, sizeof(old[i].user));
                        memcpy(s_state.ssh_hosts[i].pass, old[i].pass, sizeof(old[i].pass));
                        s_state.ssh_hosts[i].mode = G3K_SSH_MODE_SSH;
                    }
                    s_state.ssh_host_count = cnt;
                }
                free(old);
            }
        }
        nvs_close(h);
    }

    if (nvs_open(G3K_NVS_NS_VID, NVS_READONLY, &h) == ESP_OK) {
        uint32_t cnt = 0;
        size_t sz = sizeof(s_state.streams);
        if (nvs_get_u32(h, "cnt", &cnt) == ESP_OK && cnt <= G3K_MAX_STREAMS) {
            if (nvs_get_blob(h, "list", s_state.streams, &sz) == ESP_OK) {
                s_state.stream_count = cnt;
            }
        }
        nvs_close(h);
    }

    ESP_LOGI(TAG, "State initialized (TZ=%s, WiFi SSID='%s', NC='%s')",
             s_state.settings.timezone, s_state.wifi.ssid, s_state.nextcloud.url);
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
    if (p->tab5_kbd_attached || p->keyboard_count > 0) m |= G3K_PERIPH_KEYBOARD;
    if (p->scanner_count > 0)  m |= G3K_PERIPH_SCANNER;
    if (p->mouse_count > 0)    m |= G3K_PERIPH_MOUSE;
    if (p->gamepad_count > 0)  m |= G3K_PERIPH_GAMEPAD;
    if (p->serial_count > 0)   m |= G3K_PERIPH_USB_SERIAL;
    if (p->uvc_count > 0)      m |= G3K_PERIPH_UVC_CAM;
    p->periph_mask = m;
}

int g3k_state_periph_total_count(const g3k_peripherals_t *p)
{
    int n = (p->tab5_kbd_attached ? 1 : 0) +
            p->keyboard_count +
            p->scanner_count +
            p->mouse_count +
            p->gamepad_count +
            p->serial_count;
    return n;
}

static esp_err_t save_settings_nvs(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(G3K_NVS_NS_SYS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;

    g3k_state_lock();
    nvs_set_str(h, "tz", s_state.settings.timezone);
    nvs_set_str(h, "lang", s_state.settings.language);
    nvs_set_u8(h, "ntp", s_state.settings.ntp_enabled ? 1 : 0);
    nvs_set_u8(h, "use24h", s_state.settings.use_24h ? 1 : 0);
    nvs_set_i32(h, "bright", s_state.settings.brightness);
    nvs_set_u16(h, "dim_m", s_state.settings.dim_after_min);
    nvs_set_u16(h, "slp_m", s_state.settings.sleep_after_min);
    nvs_set_u16(h, "off_m", s_state.settings.poweroff_after_min);
    nvs_set_i32(h, "fdelta", s_state.settings.font_delta);
    nvs_set_u8(h, "usbc", s_state.settings.usbc_mode);
    nvs_set_u8(h, "theme", s_state.settings.theme);
    nvs_set_u8(h, "snd_en", s_state.settings.sound_enabled ? 1 : 0);
    nvs_set_i32(h, "snd_vol", s_state.settings.sound_volume);
    nvs_set_u8(h, "ime", s_state.settings.ime_scheme);
    nvs_set_u8(h, "md_ren", s_state.settings.md_render ? 1 : 0);
    nvs_set_i32(h, "ed_zoom", s_state.settings.editor_zoom);
    nvs_set_u32(h, "ser_baud", s_state.settings.serial_baud);
    nvs_set_u8(h, "ser_eol", s_state.settings.serial_eol);
    nvs_set_u8(h, "ser_hex", s_state.settings.serial_hex ? 1 : 0);
    nvs_set_u8(h, "ser_live", s_state.settings.serial_live ? 1 : 0);
    nvs_set_u8(h, "ser_echo", s_state.settings.serial_local_echo ? 1 : 0);
    nvs_set_str(h, "ble_rx", s_state.settings.serial_ble_rx);
    nvs_set_str(h, "ble_tx", s_state.settings.serial_ble_tx);
    nvs_set_str(h, "ble_mac", s_state.settings.serial_ble_mac);
    nvs_set_u8(h, "ble_at", s_state.settings.serial_ble_atype);
    nvs_set_str(h, "ble_nm", s_state.settings.serial_ble_name);
    nvs_set_str(h, "rem_mac", s_state.settings.remote_ble_mac);
    nvs_set_u8(h, "rem_at", s_state.settings.remote_ble_atype);
    nvs_set_str(h, "rem_nm", s_state.settings.remote_ble_name);
    nvs_set_u16(h, "ssh_port", s_state.settings.ssh_default_port);
    nvs_set_u8(h, "ssh_term", s_state.settings.ssh_term_type);
    nvs_set_u16(h, "ssh_ka", s_state.settings.ssh_keepalive);
    nvs_set_u16(h, "ssh_to", s_state.settings.ssh_timeout);
    nvs_set_u8(h, "ssh_live", s_state.settings.ssh_live ? 1 : 0);
    g3k_state_unlock();

    err = nvs_commit(h);
    nvs_close(h);
    return err;
}

static esp_err_t save_wifi_nvs(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(G3K_NVS_NS_WIFI, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;

    g3k_state_lock();
    nvs_set_str(h, "ssid", s_state.wifi.ssid);
    nvs_set_str(h, "pass", s_state.wifi.password);
    nvs_set_u8(h, "en", s_state.wifi.enabled ? 1 : 0);
    g3k_state_unlock();

    err = nvs_commit(h);
    nvs_close(h);
    return err;
}

static esp_err_t save_nc_nvs(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(G3K_NVS_NS_NC, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;

    g3k_state_lock();
    nvs_set_str(h, "url", s_state.nextcloud.url);
    nvs_set_str(h, "user", s_state.nextcloud.username);
    nvs_set_str(h, "pass", s_state.nextcloud.password);
    nvs_set_str(h, "dir", s_state.nextcloud.remote_dir);
    nvs_set_u8(h, "auto_v2", s_state.nextcloud.auto_sync ? 1 : 0);
    g3k_state_unlock();

    err = nvs_commit(h);
    nvs_close(h);
    return err;
}

static esp_err_t save_ssh_nvs(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(G3K_NVS_NS_SSH, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;

    g3k_state_lock();
    nvs_set_u32(h, "cnt", (uint32_t)s_state.ssh_host_count);
    nvs_set_blob(h, "profs", s_state.ssh_hosts, s_state.ssh_host_count * sizeof(g3k_ssh_host_t));
    g3k_state_unlock();

    err = nvs_commit(h);
    nvs_close(h);
    return err;
}

static esp_err_t save_streams_nvs(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(G3K_NVS_NS_VID, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;

    g3k_state_lock();
    nvs_set_u32(h, "cnt", (uint32_t)s_state.stream_count);
    nvs_set_blob(h, "list", s_state.streams, s_state.stream_count * sizeof(g3k_media_stream_t));
    g3k_state_unlock();

    err = nvs_commit(h);
    nvs_close(h);
    return err;
}

esp_err_t g3k_state_load_sd(void)
{
    esp_err_t err = g3k_sd_config_load();
    if (err == ESP_OK) {
        /* Keep NVS fallback synchronized with SD config */
        save_settings_nvs();
        save_wifi_nvs();
        save_nc_nvs();
        save_ssh_nvs();
        save_streams_nvs();
        return ESP_OK;
    }
    if (err == ESP_ERR_NOT_FOUND) {
        /* First run on SD card: materialize current config to /sdcard/Gadget3000/config.json */
        return g3k_sd_config_save();
    }
    return err;
}

esp_err_t g3k_state_save_settings(void)
{
    esp_err_t err = save_settings_nvs();
    g3k_sd_config_save();
    return err;
}

esp_err_t g3k_state_save_wifi(void)
{
    esp_err_t err = save_wifi_nvs();
    g3k_sd_config_save();
    return err;
}

esp_err_t g3k_state_save_nextcloud(void)
{
    esp_err_t err = save_nc_nvs();
    g3k_sd_config_save();
    return err;
}

esp_err_t g3k_state_save_ssh(void)
{
    esp_err_t err = save_ssh_nvs();
    g3k_sd_config_save();
    return err;
}

esp_err_t g3k_state_save_streams(void)
{
    esp_err_t err = save_streams_nvs();
    g3k_sd_config_save();
    return err;
}
