#include "hal/hal_wifi.h"
#include "hal/hal_power.h"
#include "core/sys_state.h"

#include <string.h>
#include <time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "bsp/esp-bsp.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "esp_sntp.h"
#include "esp_log.h"

static const char *TAG = "hal_wifi";

static volatile bool      s_inited          = false;
static volatile bool      s_started         = false;
static volatile bool      s_scanning        = false;
static volatile bool      s_user_disconnect = false;
static volatile bool      s_sleep_paused    = false;
static volatile bool      s_usb_paused      = false;

static inline bool wifi_is_paused(void)
{
    return s_sleep_paused || s_usb_paused;
}
static int                s_reconn_attempt  = 0;
static TaskHandle_t       s_reconn_task     = NULL;
static esp_timer_handle_t s_reconn_tmr      = NULL;
static esp_netif_t       *s_sta_netif       = NULL;
static hal_wifi_ap_t      s_scan_list[HAL_WIFI_MAX_APS];
static size_t             s_scan_count      = 0;

static void reconn_tmr_cb(void *arg)
{
    (void)arg;
    if (s_reconn_task) {
        xTaskNotifyGive(s_reconn_task);
    }
}

static void cancel_reconnect(void)
{
    if (s_reconn_tmr) {
        esp_timer_stop(s_reconn_tmr);
    }
}

static void schedule_reconnect(uint32_t delay_ms)
{
    if (!s_reconn_tmr || !s_started || s_user_disconnect || wifi_is_paused() || s_scanning) return;
    esp_timer_stop(s_reconn_tmr);
    esp_timer_start_once(s_reconn_tmr, (uint64_t)delay_ms * 1000ULL);
}

static void wifi_reconn_task(void *arg)
{
    (void)arg;
    while (1) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        if (!s_inited) continue;

        /* Handle asynchronous Wi-Fi sleep / USB-override / wake transitions off the UI & power tasks
         * while leaving the shared ESP32-C6 co-processor and Bluetooth completely active. */
        if (wifi_is_paused()) {
            cancel_reconnect();
            if (s_sleep_paused && esp_sntp_enabled()) esp_sntp_stop();
            if (s_started) {
                s_scanning = false;
                esp_wifi_disconnect();
                esp_wifi_stop();
                s_started = false;
                g3k_state_lock();
                g3k_state_get()->wifi.connected = false;
                g3k_state_get()->wifi.ip_str[0] = '\0';
                g3k_state_get()->wifi.rssi      = 0;
                g3k_state_unlock();
                ESP_LOGI(TAG, "Wi-Fi stopped (%s; Bluetooth kept active)",
                         s_usb_paused ? "USB network priority" : "screen sleep");
            }
            continue;
        }

        g3k_state_lock();
        bool wifi_en      = g3k_state_get()->wifi.enabled;
        bool already_conn = g3k_state_get()->wifi.connected;
        char ssid[64];
        snprintf(ssid, sizeof(ssid), "%s", g3k_state_get()->wifi.ssid);
        g3k_state_unlock();

        if (!wifi_en || s_user_disconnect || s_scanning) continue;

        if (!s_started) {
            s_reconn_attempt = 0;
            esp_err_t serr = esp_wifi_start();
            if (serr == ESP_OK) {
                s_started = true;
                ESP_LOGI(TAG, "Wi-Fi restarted on wake");
            } else {
                ESP_LOGW(TAG, "esp_wifi_start on wake failed (%s)", esp_err_to_name(serr));
            }
            continue;
        }

        if (already_conn || ssid[0] == '\0') continue;

        s_reconn_attempt++;
        ESP_LOGI(TAG, "Auto-reconnecting to '%s' (attempt %d)...", ssid, s_reconn_attempt);
        esp_err_t err = esp_wifi_connect();
        if (err != ESP_OK && err != ESP_ERR_WIFI_STATE) {
            ESP_LOGW(TAG, "esp_wifi_connect failed (%s)", esp_err_to_name(err));
            schedule_reconnect(5000);
        }
    }
}

static void sntp_sync_cb(struct timeval *tv)
{
    (void)tv;
    ESP_LOGI(TAG, "SNTP time synchronized (stopping periodic SNTP; RX8130CE RTC updated)");
    time_t now = 0;
    struct tm tm_now = {0};
    time(&now);
    localtime_r(&now, &tm_now);
    hal_rtc_write(&tm_now);
    /* Stop periodic hourly SNTP wakes once hardware RTC is synced */
    esp_sntp_stop();
}

void hal_wifi_sync_ntp(void)
{
    g3k_state_lock();
    bool ntp_on = g3k_state_get()->settings.ntp_enabled;
    g3k_state_unlock();
    if (!ntp_on) return;

    if (esp_sntp_enabled()) {
        esp_sntp_restart();
        return;
    }
    esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, "pool.ntp.org");
    esp_sntp_setservername(1, "time.cloudflare.com");
    esp_sntp_set_time_sync_notification_cb(sntp_sync_cb);
    esp_sntp_init();
}

static esp_err_t wifi_connect_internal(const char *ssid, const char *password, bool persist)
{
    if (!ssid || !ssid[0]) return ESP_ERR_INVALID_ARG;

    s_user_disconnect = false;
    s_reconn_attempt  = 0;
    cancel_reconnect();

    if (persist) {
        g3k_state_wifi_remember(ssid, password ? password : "");
        g3k_state_lock();
        g3k_state_get()->wifi.enabled = true;
        g3k_state_unlock();
        g3k_state_save_wifi();
    }

    if (!s_inited) return ESP_ERR_INVALID_STATE;
    if (!s_started) {
        esp_err_t err = esp_wifi_start();
        if (err == ESP_OK) {
            s_started = true;
            /* WIFI_EVENT_STA_START will auto-connect to the just-saved SSID */
            if (persist) return ESP_OK;
        } else {
            return err;
        }
    }

    wifi_config_t wcfg = {0};
    /* IEEE 802.11 SSIDs may be up to 32 raw bytes without NUL terminator in wcfg.sta.ssid[32] */
    size_t slen = strlen(ssid);
    if (slen > sizeof(wcfg.sta.ssid)) slen = sizeof(wcfg.sta.ssid);
    memcpy(wcfg.sta.ssid, ssid, slen);
    if (password) {
        size_t plen = strlen(password);
        if (plen > sizeof(wcfg.sta.password)) plen = sizeof(wcfg.sta.password);
        memcpy(wcfg.sta.password, password, plen);
    }
    wcfg.sta.threshold.authmode = (password && password[0]) ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;

    if (persist) {
        esp_wifi_disconnect();
    }
    esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &wcfg);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "esp_wifi_set_config failed (%s)", esp_err_to_name(err));
        return err;
    }
    return esp_wifi_connect();
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base == WIFI_EVENT) {
        if (id == WIFI_EVENT_STA_START) {
            /* Mark started immediately so auto-connect never re-enters esp_wifi_start() */
            s_started         = true;
            s_user_disconnect = false;
            s_reconn_attempt  = 0;
            ESP_LOGI(TAG, "Wi-Fi STA started");
            if (wifi_is_paused()) {
                if (s_reconn_task) xTaskNotifyGive(s_reconn_task);
                return;
            }
            g3k_state_lock();
            char ssid[64], pass[64];
            snprintf(ssid, sizeof(ssid), "%s", g3k_state_get()->wifi.ssid);
            snprintf(pass, sizeof(pass), "%s", g3k_state_get()->wifi.password);
            g3k_state_unlock();
            if (ssid[0] != '\0') {
                /* Auto-connect without disk/NVS write inside sys_evt task */
                wifi_connect_internal(ssid, pass, false);
            } else {
                /* Fallback: check ESP-IDF Wi-Fi NVS (nvs.net80211) */
                wifi_config_t stored = {0};
                if (esp_wifi_get_config(WIFI_IF_STA, &stored) == ESP_OK && stored.sta.ssid[0] != '\0') {
                    g3k_state_lock();
                    snprintf(g3k_state_get()->wifi.ssid, sizeof(g3k_state_get()->wifi.ssid),
                             "%.*s", 32, (const char *)stored.sta.ssid);
                    snprintf(g3k_state_get()->wifi.password, sizeof(g3k_state_get()->wifi.password),
                             "%.*s", 63, (const char *)stored.sta.password);
                    g3k_state_unlock();
                    esp_wifi_connect();
                }
            }
        } else if (id == WIFI_EVENT_STA_DISCONNECTED) {
            wifi_event_sta_disconnected_t *ev = (wifi_event_sta_disconnected_t *)data;
            uint8_t reason = ev ? ev->reason : 0;

            g3k_state_lock();
            g3k_state_get()->wifi.connected = false;
            g3k_state_get()->wifi.ip_str[0] = '\0';
            g3k_state_get()->wifi.rssi = 0;
            bool has_ssid = (g3k_state_get()->wifi.ssid[0] != '\0');
            g3k_state_unlock();

            ESP_LOGW(TAG, "Wi-Fi disconnected (reason=%u, user=%d, sleep=%d, usb=%d, scan=%d)",
                     (unsigned)reason, (int)s_user_disconnect, (int)s_sleep_paused, (int)s_usb_paused, (int)s_scanning);

            if (s_started && !s_user_disconnect && !wifi_is_paused() && !s_scanning && has_ssid) {
                static const uint32_t k_backoff_ms[5] = { 2000, 3000, 5000, 10000, 15000 };
                int idx = s_reconn_attempt < 5 ? s_reconn_attempt : 4;
                schedule_reconnect(k_backoff_ms[idx]);
            }
        } else if (id == WIFI_EVENT_SCAN_DONE) {
            uint16_t num = HAL_WIFI_MAX_APS;
            wifi_ap_record_t *recs = calloc(num, sizeof(wifi_ap_record_t));
            if (recs) {
                if (esp_wifi_scan_get_ap_records(&num, recs) == ESP_OK) {
                    g3k_state_lock();
                    s_scan_count = 0;
                    for (size_t i = 0; i < num && s_scan_count < HAL_WIFI_MAX_APS; i++) {
                        char nm[33];
                        strncpy(nm, (const char *)recs[i].ssid, 32);
                        nm[32] = '\0';
                        if (!nm[0]) continue; /* Skip hidden/empty SSIDs */
                        /* Deduplicate multi-AP SSIDs, keeping strongest RSSI */
                        bool dup = false;
                        for (size_t j = 0; j < s_scan_count; j++) {
                            if (strcmp(s_scan_list[j].ssid, nm) == 0) {
                                if (recs[i].rssi > s_scan_list[j].rssi) {
                                    s_scan_list[j].rssi = recs[i].rssi;
                                    s_scan_list[j].auth_open = (recs[i].authmode == WIFI_AUTH_OPEN);
                                }
                                dup = true;
                                break;
                            }
                        }
                        if (dup) continue;
                        snprintf(s_scan_list[s_scan_count].ssid, sizeof(s_scan_list[0].ssid), "%s", nm);
                        s_scan_list[s_scan_count].rssi = recs[i].rssi;
                        s_scan_list[s_scan_count].auth_open = (recs[i].authmode == WIFI_AUTH_OPEN);
                        s_scan_count++;
                    }
                    g3k_state_unlock();
                }
                free(recs);
            }
            s_scanning = false;
            ESP_LOGI(TAG, "Wi-Fi scan complete: %u APs", (unsigned)s_scan_count);

            g3k_state_lock();
            bool need_reconn = !g3k_state_get()->wifi.connected && g3k_state_get()->wifi.ssid[0] != '\0';
            g3k_state_unlock();
            if (need_reconn && s_started && !s_user_disconnect && !wifi_is_paused()) {
                schedule_reconnect(1500);
            }
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        cancel_reconnect();
        s_reconn_attempt = 0;

        ip_event_got_ip_t *ev = (ip_event_got_ip_t *)data;
        wifi_ap_record_t ap = {0};
        esp_wifi_sta_get_ap_info(&ap);

        g3k_state_lock();
        g3k_state_t *s = g3k_state_get();
        s->wifi.connected = true;
        s->wifi.rssi = ap.rssi;
        snprintf(s->wifi.ip_str, sizeof(s->wifi.ip_str), IPSTR, IP2STR(&ev->ip_info.ip));
        g3k_state_unlock();

        ESP_LOGI(TAG, "Got IP: %s (RSSI %d)", s->wifi.ip_str, (int)ap.rssi);
        hal_wifi_set_power_save(hal_power_get_state() == HAL_PWR_SLEEP);
        hal_wifi_sync_ntp();
    }
}

esp_err_t hal_wifi_init(void)
{
    if (s_inited) return ESP_OK;

    /* Power on ESP32-C6 wireless co-processor on Tab5 */
    bsp_feature_enable(BSP_FEATURE_WIFI, true);
    vTaskDelay(pdMS_TO_TICKS(100));

    esp_err_t err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) return err;

    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) return err;

    s_sta_netif = esp_netif_create_default_wifi_sta();
    {
        char host[32];
        g3k_state_lock();
        snprintf(host, sizeof(host), "%s", g3k_state_get()->settings.hostname);
        g3k_state_unlock();
        hal_wifi_set_hostname(host[0] ? host : "GADGET3000");
    }

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    err = esp_wifi_init(&cfg);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "esp_wifi_init failed (%s) — check ESP32-C6 co-processor", esp_err_to_name(err));
        return err;
    }

    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));

    const esp_timer_create_args_t targs = {
        .callback = reconn_tmr_cb,
        .name     = "wifi_reconn",
    };
    esp_timer_create(&targs, &s_reconn_tmr);
    if (xTaskCreatePinnedToCoreWithCaps(wifi_reconn_task, "g3k_wifi_rc", 4096, NULL, 3,
                                        &s_reconn_task, 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdTRUE) {
        xTaskCreate(wifi_reconn_task, "g3k_wifi_rc", 4096, NULL, 3, &s_reconn_task);
    }

    s_inited = true;

    g3k_state_lock();
    bool en = g3k_state_get()->wifi.enabled;
    g3k_state_unlock();
    if (en && !s_started && !wifi_is_paused()) {
        s_user_disconnect = false;
        if (esp_wifi_start() == ESP_OK) s_started = true;
    }
    return ESP_OK;
}

esp_err_t hal_wifi_set_hostname(const char *hostname)
{
    if (!hostname || !hostname[0]) hostname = "GADGET3000";
    if (!s_sta_netif) return ESP_ERR_INVALID_STATE;
    esp_err_t err = esp_netif_set_hostname(s_sta_netif, hostname);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "Hostname set to '%s'", hostname);
    }
    return err;
}

esp_err_t hal_wifi_set_enabled(bool enable)
{
    g3k_state_lock();
    g3k_state_get()->wifi.enabled = enable;
    if (!enable) {
        g3k_state_get()->wifi.connected = false;
        g3k_state_get()->wifi.ip_str[0] = '\0';
    }
    g3k_state_unlock();
    g3k_state_save_wifi();

    if (!s_inited) return ESP_ERR_INVALID_STATE;
    if (enable && !s_started) {
        s_user_disconnect = false;
        s_reconn_attempt  = 0;
        if (wifi_is_paused()) return ESP_OK;
        esp_err_t err = esp_wifi_start();
        if (err == ESP_OK) s_started = true;
        return err;
    } else if (!enable && s_started) {
        s_user_disconnect = true;
        cancel_reconnect();
        esp_wifi_disconnect();
        esp_err_t err = esp_wifi_stop();
        s_started = false;
        return err;
    }
    return ESP_OK;
}

esp_err_t hal_wifi_connect(const char *ssid, const char *password)
{
    return wifi_connect_internal(ssid, password, true);
}

esp_err_t hal_wifi_disconnect(void)
{
    s_user_disconnect = true;
    cancel_reconnect();
    if (!s_inited || !s_started) return ESP_OK;
    return esp_wifi_disconnect();
}

esp_err_t hal_wifi_scan_start(void)
{
    if (!s_inited || !s_started) return ESP_ERR_INVALID_STATE;
    if (s_scanning) return ESP_OK;
    s_scanning = true;
    wifi_scan_config_t scfg = { .show_hidden = false };
    esp_err_t err = esp_wifi_scan_start(&scfg, false);
    if (err != ESP_OK) s_scanning = false;
    return err;
}

bool hal_wifi_is_scanning(void)
{
    return s_scanning;
}

size_t hal_wifi_get_scan_results(hal_wifi_ap_t *out, size_t max_count)
{
    g3k_state_lock();
    size_t n = s_scan_count < max_count ? s_scan_count : max_count;
    if (out && n > 0) {
        memcpy(out, s_scan_list, n * sizeof(hal_wifi_ap_t));
    }
    g3k_state_unlock();
    return n;
}

void hal_wifi_set_power_save(bool deep_ps)
{
    if (!s_inited || !s_started) return;
    wifi_ps_type_t mode = deep_ps ? WIFI_PS_MAX_MODEM : WIFI_PS_NONE;
    esp_err_t err = esp_wifi_set_ps(mode);
    if (err != ESP_OK && !deep_ps) {
        /* Fallback to MIN_MODEM only if slave BT coex refuses WIFI_PS_NONE */
        mode = WIFI_PS_MIN_MODEM;
        err = esp_wifi_set_ps(mode);
    }
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "Wi-Fi PS -> %s",
                 mode == WIFI_PS_MAX_MODEM ? "MAX_MODEM" :
                 (mode == WIFI_PS_MIN_MODEM ? "MIN_MODEM" : "NONE"));
    }
    if (!deep_ps && !s_user_disconnect && !wifi_is_paused() && !s_scanning) {
        g3k_state_lock();
        bool need_reconn = !g3k_state_get()->wifi.connected && g3k_state_get()->wifi.ssid[0] != '\0';
        g3k_state_unlock();
        if (need_reconn) {
            s_reconn_attempt = 0;
            schedule_reconnect(300);
        }
    }
}

void hal_wifi_set_sleep(bool sleeping)
{
    if (!s_inited) {
        s_sleep_paused = sleeping;
        return;
    }
    if (sleeping) {
        if (!s_sleep_paused) {
            s_sleep_paused = true;
            cancel_reconnect();
            if (s_reconn_task) xTaskNotifyGive(s_reconn_task);
        }
    } else {
        bool was_paused = s_sleep_paused;
        s_sleep_paused = false;
        if (was_paused) {
            if (!s_usb_paused && s_reconn_task) xTaskNotifyGive(s_reconn_task);
        } else if (!s_usb_paused) {
            hal_wifi_set_power_save(false);
        }
    }
}

void hal_wifi_set_usb_override(bool usb_active)
{
    if (!s_inited) {
        s_usb_paused = usb_active;
        return;
    }
    if (usb_active) {
        if (!s_usb_paused) {
            s_usb_paused = true;
            cancel_reconnect();
            if (s_reconn_task) xTaskNotifyGive(s_reconn_task);
        }
    } else {
        bool was_paused = s_usb_paused;
        s_usb_paused = false;
        if (was_paused && !s_sleep_paused) {
            if (s_reconn_task) xTaskNotifyGive(s_reconn_task);
        }
    }
}

bool hal_wifi_is_usb_paused(void)
{
    return s_usb_paused;
}
