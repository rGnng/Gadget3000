#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define HAL_WIFI_MAX_APS 24

typedef struct {
    char   ssid[33];
    int8_t rssi;
    bool   auth_open;
} hal_wifi_ap_t;

esp_err_t hal_wifi_init(void);
esp_err_t hal_wifi_set_hostname(const char *hostname);
esp_err_t hal_wifi_set_enabled(bool enable);
esp_err_t hal_wifi_connect(const char *ssid, const char *password);
esp_err_t hal_wifi_disconnect(void);

/* Async scan; poll results via hal_wifi_get_scan_results */
esp_err_t hal_wifi_scan_start(void);
bool      hal_wifi_is_scanning(void);
size_t    hal_wifi_get_scan_results(hal_wifi_ap_t *out, size_t max_count);

/* SNTP sync */
void      hal_wifi_sync_ntp(void);

/* Power save mode (false = MIN_MODEM awake, true = MAX_MODEM sleep) */
void      hal_wifi_set_power_save(bool deep_ps);

/* Disconnect & stop Wi-Fi STA radio on screen sleep (without affecting BT or saved settings),
 * and automatically restart & reconnect when waking back up. */
void      hal_wifi_set_sleep(bool sleeping);

/* Pause Wi-Fi STA radio while USB network (iPhone/CDC-ECM) has higher priority to save power,
 * and automatically restore Wi-Fi when USB network disconnects. */
void      hal_wifi_set_usb_override(bool usb_active);
bool      hal_wifi_is_usb_paused(void);

#ifdef __cplusplus
}
#endif
