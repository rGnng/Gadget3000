#include "hal/hal_wifi.h"
#include "hal/hal_power.h"
#include "core/sys_state.h"

#include <string.h>
#include <time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "bsp/esp-bsp.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "esp_sntp.h"
#include "esp_log.h"

static const char *TAG = "hal_wifi";

static bool s_inited = false;
static bool s_started = false;
static volatile bool s_scanning = false;
static hal_wifi_ap_t s_scan_list[HAL_WIFI_MAX_APS];
static size_t s_scan_count = 0;

static void sntp_sync_cb(struct timeval *tv)
{
    (void)tv;
    ESP_LOGI(TAG, "SNTP time synchronized");
    time_t now = 0;
    struct tm tm_now = {0};
    time(&now);
    localtime_r(&now, &tm_now);
    hal_rtc_write(&tm_now);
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

    if (persist) {
        g3k_state_lock();
        strncpy(g3k_state_get()->wifi.ssid, ssid, sizeof(g3k_state_get()->wifi.ssid) - 1);
        strncpy(g3k_state_get()->wifi.password, password ? password : "", sizeof(g3k_state_get()->wifi.password) - 1);
        g3k_state_get()->wifi.enabled = true;
        g3k_state_unlock();
        g3k_state_save_wifi();
    }

    if (!s_inited) return ESP_ERR_INVALID_STATE;
    if (!s_started) {
        esp_err_t err = esp_wifi_start();
        if (err == ESP_OK) s_started = true;
    }

    wifi_config_t wcfg = {0};
    strncpy((char *)wcfg.sta.ssid, ssid, sizeof(wcfg.sta.ssid) - 1);
    if (password) {
        strncpy((char *)wcfg.sta.password, password, sizeof(wcfg.sta.password) - 1);
    }
    wcfg.sta.threshold.authmode = (password && password[0]) ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;

    esp_wifi_disconnect();
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wcfg));
    return esp_wifi_connect();
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base == WIFI_EVENT) {
        if (id == WIFI_EVENT_STA_START) {
            ESP_LOGI(TAG, "Wi-Fi STA started");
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
            g3k_state_lock();
            g3k_state_get()->wifi.connected = false;
            g3k_state_get()->wifi.ip_str[0] = '\0';
            g3k_state_get()->wifi.rssi = 0;
            g3k_state_unlock();
        } else if (id == WIFI_EVENT_SCAN_DONE) {
            uint16_t num = HAL_WIFI_MAX_APS;
            wifi_ap_record_t *recs = calloc(num, sizeof(wifi_ap_record_t));
            if (recs) {
                if (esp_wifi_scan_get_ap_records(&num, recs) == ESP_OK) {
                    g3k_state_lock();
                    s_scan_count = num > HAL_WIFI_MAX_APS ? HAL_WIFI_MAX_APS : num;
                    for (size_t i = 0; i < s_scan_count; i++) {
                        strncpy(s_scan_list[i].ssid, (const char *)recs[i].ssid, 32);
                        s_scan_list[i].ssid[32] = '\0';
                        s_scan_list[i].rssi = recs[i].rssi;
                        s_scan_list[i].auth_open = (recs[i].authmode == WIFI_AUTH_OPEN);
                    }
                    g3k_state_unlock();
                }
                free(recs);
            }
            s_scanning = false;
            ESP_LOGI(TAG, "Wi-Fi scan complete: %u APs", (unsigned)s_scan_count);
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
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

    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    err = esp_wifi_init(&cfg);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "esp_wifi_init failed (%s) — check ESP32-C6 co-processor", esp_err_to_name(err));
        return err;
    }

    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));

    s_inited = true;

    g3k_state_lock();
    bool en = g3k_state_get()->wifi.enabled;
    g3k_state_unlock();
    if (en && !s_started) {
        if (esp_wifi_start() == ESP_OK) s_started = true;
    }
    return ESP_OK;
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
        esp_err_t err = esp_wifi_start();
        if (err == ESP_OK) s_started = true;
        return err;
    } else if (!enable && s_started) {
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
