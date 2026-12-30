#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    /* Wi-Fi & Network */
    char     hostname[32];      /* mDNS hostname without .local, default "m5cam" */
    char     wifi_ssid[33];
    char     wifi_pass[65];
    bool     ap_always;         /* keep SoftAP active alongside STA */

    /* WireGuard */
    bool     wg_enable;
    char     wg_address[24];    /* e.g. "10.8.0.5/24" */
    char     wg_privkey[48];    /* base64 44 chars */
    char     wg_pubkey[48];     /* peer base64 44 chars */
    char     wg_psk[48];        /* optional base64 44 chars */
    char     wg_endpoint[96];   /* hostname or IP */
    uint16_t wg_port;           /* default 51820 */
    char     wg_allowed[96];    /* comma-separated CIDRs, default "0.0.0.0/0" */
    uint16_t wg_keepalive;      /* seconds, default 25 */
    bool     wg_default_route;  /* route all non-LAN traffic via WG */

    /* Camera */
    uint8_t  cam_framesize;     /* 0=QVGA, 1=VGA, 2=SVGA, 3=640x360(16:9), 4=896x504(16:9) */
    uint8_t  cam_quality;       /* 8..40 (lower = better quality) */
    uint8_t  cam_fps_limit;     /* 0=max, 5, 10, 15, 20 */
    bool     cam_hmirror;
    bool     cam_vflip;
    bool     cam_osd;           /* timestamp superimpose in top-left box */
    bool     cam_rssi;          /* show Wi-Fi RSSI in OSD, default true */
    bool     led_enable;        /* GPIO2 status LED, default true */
    int8_t   tz_offset;         /* UTC offset in hours (-12..+14), default +8 */
    char     ntp_server[64];    /* primary SNTP server, default "pool.ntp.org" */
} app_cfg_t;

void      app_cfg_defaults(app_cfg_t *cfg);
esp_err_t app_cfg_load(app_cfg_t *cfg);
esp_err_t app_cfg_save(const app_cfg_t *cfg);
void      app_cfg_get(app_cfg_t *out);
void      app_cfg_set(const app_cfg_t *in);

#ifdef __cplusplus
}
#endif
