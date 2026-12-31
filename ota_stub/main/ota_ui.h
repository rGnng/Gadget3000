#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    OTA_UI_CONNECTING = 0,
    OTA_UI_READY,
    OTA_UI_FLASHING,
    OTA_UI_DONE,
    OTA_UI_ERROR,
} ota_ui_state_t;

typedef struct {
    ota_ui_state_t state;
    char           hostname[32];
    char           ssid[64];
    char           ip[24];
    char           status_msg[96];
    char           ota0_info[64];
    uint32_t       ota0_max_bytes;
    int8_t         rssi;
    uint32_t       written_bytes;
    uint32_t       total_bytes;
    uint32_t       speed_kbps;
} ota_ui_info_t;

void ota_ui_init(void);
void ota_ui_draw(const ota_ui_info_t *info);
void ota_ui_draw_progress(const ota_ui_info_t *info);
