#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <time.h>
#include "esp_err.h"
#include "app_config.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    WG_STATE_OFF = 0,
    WG_STATE_WAIT_WIFI,
    WG_STATE_WAIT_TIME,
    WG_STATE_CONNECTING,
    WG_STATE_UP,
    WG_STATE_ERROR,
} wg_state_t;

typedef struct {
    bool       wifi_connected;
    char       wifi_ip[16];
    int8_t     wifi_rssi;
    bool       ap_active;
    char       ap_ssid[24];
    bool       time_synced;
    wg_state_t wg_state;
    char       wg_ip[16];
    char       wg_err[48];
    time_t     wg_last_handshake;
} app_net_status_t;

esp_err_t   app_net_init(const app_cfg_t *cfg);
esp_err_t   app_net_set_hostname(const char *hostname);
esp_err_t   app_net_set_ap(bool enable);
esp_err_t   app_net_set_wifi_sta(const char *ssid, const char *pass);
void        app_net_get_status(app_net_status_t *out);
const char *app_net_wg_state_str(wg_state_t st);

#ifdef __cplusplus
}
#endif
