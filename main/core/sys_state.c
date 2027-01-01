#include "core/sys_state.h"
#include "core/sd_config.h"
#include "hal/hal_sdcard.h"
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

static g3k_state_t s_state;
static SemaphoreHandle_t s_mutex = NULL;
static TaskHandle_t      s_sd_save_task = NULL;
static volatile uint32_t s_sd_save_seq  = 0;
static volatile uint32_t s_sd_saved_seq = 0;

static void sd_save_worker(void *arg);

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
    strcpy(s_state.settings.hostname, "GADGET3000");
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
    s_state.settings.telnet_term_type = 1; /* vt100 */
    s_state.settings.telnet_keepalive = 30;
    s_state.settings.telnet_timeout   = 10;
    s_state.settings.telnet_live      = true; /* Real-time default */
    strcpy(s_state.settings.weather_city, "Shanghai");
    s_state.settings.weather_lat      = 31.2304f;
    s_state.settings.weather_lon      = 121.4737f;
    s_state.settings.timer_cd_sec     = 300;
    s_state.settings.timer_pomo_work  = 25;
    s_state.settings.timer_pomo_brk   = 5;
    s_state.settings.timer_pomo_rounds = 4;
    s_state.settings.timer_int_work   = 30;
    s_state.settings.timer_int_rest   = 15;
    s_state.settings.timer_int_rounds = 6;
    s_state.settings.timer_ringtone   = G3K_RING_CHIME;
    s_state.world_cities[0] = (g3k_world_city_t){ "Tokyo",         "JST",   540 };
    s_state.world_cities[1] = (g3k_world_city_t){ "London",        "GMT",     0 };
    s_state.world_cities[2] = (g3k_world_city_t){ "New York",      "EST",  -300 };
    s_state.world_cities[3] = (g3k_world_city_t){ "San Francisco", "PST",  -480 };
    s_state.world_cities[4] = (g3k_world_city_t){ "Sydney",        "AEDT",  660 };
    s_state.world_city_count = 5;
    strcpy(s_state.nextcloud.remote_dir, "/Gadget3000");
    s_state.nextcloud.auto_sync = true;
    s_state.nextcloud.status = G3K_NC_UNCONFIGURED;
    strcpy(s_state.nextcloud.last_sync_msg, "Not configured");

    /* Load essential Wi-Fi credentials & hostname from NVS (works even without SD card) */
    nvs_handle_t h;
    if (nvs_open(G3K_NVS_NS_WIFI, NVS_READONLY, &h) == ESP_OK) {
        nvs_load_str(h, "ssid", s_state.wifi.ssid, sizeof(s_state.wifi.ssid), "");
        nvs_load_str(h, "pass", s_state.wifi.password, sizeof(s_state.wifi.password), "");
        nvs_load_str(h, "host", s_state.settings.hostname, sizeof(s_state.settings.hostname), "GADGET3000");
        uint8_t en = 1;
        if (nvs_get_u8(h, "en", &en) == ESP_OK) s_state.wifi.enabled = (en != 0);
        nvs_close(h);
    }
    if (s_state.wifi.ssid[0] != '\0') {
        g3k_state_wifi_remember(s_state.wifi.ssid, s_state.wifi.password);
    }

    if (!s_sd_save_task) {
        xTaskCreateWithCaps(sd_save_worker, "cfg_save", 6144, NULL, 3,
                            &s_sd_save_task, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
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
    char host[sizeof(s_state.settings.hostname)];
    uint8_t en;

    g3k_state_lock();
    memcpy(ssid, s_state.wifi.ssid, sizeof(ssid));
    memcpy(pass, s_state.wifi.password, sizeof(pass));
    memcpy(host, s_state.settings.hostname, sizeof(host));
    en = s_state.wifi.enabled ? 1 : 0;
    g3k_state_unlock();

    /* Skip flash write when NVS already holds identical Wi-Fi credentials & hostname */
    nvs_handle_t h;
    if (nvs_open(G3K_NVS_NS_WIFI, NVS_READONLY, &h) == ESP_OK) {
        char cur_ssid[sizeof(ssid)] = {0};
        char cur_pass[sizeof(pass)] = {0};
        char cur_host[sizeof(host)] = {0};
        uint8_t cur_en = 2;
        size_t s_len = sizeof(cur_ssid);
        size_t p_len = sizeof(cur_pass);
        size_t h_len = sizeof(cur_host);
        bool same = (nvs_get_str(h, "ssid", cur_ssid, &s_len) == ESP_OK) &&
                    (nvs_get_str(h, "pass", cur_pass, &p_len) == ESP_OK) &&
                    (nvs_get_str(h, "host", cur_host, &h_len) == ESP_OK) &&
                    (nvs_get_u8(h, "en", &cur_en) == ESP_OK) &&
                    (strcmp(cur_ssid, ssid) == 0) &&
                    (strcmp(cur_pass, pass) == 0) &&
                    (strcmp(cur_host, host) == 0) &&
                    (cur_en == en);
        nvs_close(h);
        if (same) return ESP_OK;
    }

    esp_err_t err = nvs_open(G3K_NVS_NS_WIFI, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;

    nvs_set_str(h, "ssid", ssid);
    nvs_set_str(h, "pass", pass);
    nvs_set_str(h, "host", host);
    nvs_set_u8(h, "en", en);

    err = nvs_commit(h);
    nvs_close(h);
    return err;
}

static esp_err_t save_wifi_nvs(void)
{
    return run_nvs_on_internal_stack(save_wifi_nvs_impl, NULL);
}

esp_err_t g3k_state_sync_ota_nvs(void)
{
    return save_wifi_nvs();
}

static bool s_sd_loaded = false;

static void sd_save_worker(void *arg)
{
    (void)arg;
    uint32_t fail_backoff_ms = 0;

    while (1) {
        bool pending = s_sd_loaded && (s_sd_save_seq != s_sd_saved_seq);
        TickType_t wait_ticks = (pending && fail_backoff_ms > 0)
                                ? pdMS_TO_TICKS(fail_backoff_ms) : portMAX_DELAY;
        uint32_t notified = ulTaskNotifyTake(pdTRUE, wait_ticks);

        /* Debounce burst edits, but skip extra debounce when waking from a failure backoff */
        if (notified > 0) {
            TickType_t start_tick = xTaskGetTickCount();
            while (1) {
                if (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(350)) == 0) {
                    break; /* Quiet for 350ms -> commit */
                }
                if ((xTaskGetTickCount() - start_tick) >= pdMS_TO_TICKS(1500)) {
                    break; /* Max coalesce window reached */
                }
            }
        }

        uint32_t target = s_sd_save_seq;
        if (!s_sd_loaded || target == s_sd_saved_seq) {
            fail_backoff_ms = 0;
            continue;
        }

        if (!hal_sdcard_is_mounted()) {
            /* Sleep indefinitely while SD is offline; hal_sdcard remount or next edit wakes us */
            fail_backoff_ms = 0;
            continue;
        }

        if (g3k_sd_config_save() == ESP_OK) {
            s_sd_saved_seq  = target;
            fail_backoff_ms = 0;
            if (s_sd_save_seq != s_sd_saved_seq) {
                xTaskNotifyGive(s_sd_save_task);
            }
        } else {
            /* Back off exponentially on persistent I/O failure instead of spinning every 350ms */
            fail_backoff_ms = (fail_backoff_ms == 0) ? 1000 : (fail_backoff_ms * 2);
            if (fail_backoff_ms > 30000) fail_backoff_ms = 30000;
        }
    }
}

bool g3k_state_is_sd_loaded(void)
{
    return s_sd_loaded;
}

void g3k_state_flush_sd(void)
{
    if (!s_sd_loaded) return;
    uint32_t target = s_sd_save_seq;
    if (target != s_sd_saved_seq) {
        if (g3k_sd_config_save() == ESP_OK) {
            s_sd_saved_seq = target;
        } else if (s_sd_save_task) {
            xTaskNotifyGive(s_sd_save_task);
        }
    }
}

static esp_err_t save_sd_if_ready(void)
{
    if (!s_sd_loaded) return ESP_ERR_INVALID_STATE;
    if (s_sd_save_task) {
        s_sd_save_seq++;
        xTaskNotifyGive(s_sd_save_task);
        return ESP_OK;
    }
    return g3k_sd_config_save();
}

esp_err_t g3k_state_load_sd(void)
{
    esp_err_t err = g3k_sd_config_load();
    if (err == ESP_OK) {
        s_sd_loaded = true;
        /* Keep essential Wi-Fi credentials synced to NVS (only writes if changed) */
        save_wifi_nvs();
        return ESP_OK;
    }
    if (err == ESP_ERR_NOT_FOUND) {
        /* Confirmed first run on this SD card (ENOENT): materialize default config.json */
        esp_err_t serr = g3k_sd_config_save();
        if (serr == ESP_OK) {
            s_sd_loaded = true;
            save_wifi_nvs();
        }
        return serr;
    }
    return err;
}

esp_err_t g3k_state_save_settings(void)
{
    return save_sd_if_ready();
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
    save_sd_if_ready();
    return err;
}

esp_err_t g3k_state_save_nextcloud(void)
{
    return save_sd_if_ready();
}

esp_err_t g3k_state_save_ssh(void)
{
    return save_sd_if_ready();
}

esp_err_t g3k_state_save_telnet(void)
{
    return save_sd_if_ready();
}

esp_err_t g3k_state_save_streams(void)
{
    return save_sd_if_ready();
}

esp_err_t g3k_state_save_timer(void)
{
    return save_sd_if_ready();
}

esp_err_t g3k_state_save_world_clocks(void)
{
    return save_sd_if_ready();
}
