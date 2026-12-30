#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define APP_OSD_PREFIX_MAX 6144
#define APP_OSD_SUFFIX_MAX 3072

typedef struct {
    uint8_t        prefix[APP_OSD_PREFIX_MAX];
    size_t         prefix_len;
    const uint8_t *mid;
    size_t         mid_len;
    uint8_t        suffix[APP_OSD_SUFFIX_MAX];
    size_t         suffix_len;
} app_osd_frame_t;

void app_osd_init(void);

/* Patch a hardware-encoded baseline JPEG frame with:
 * - Top-left compact box: timestamp + hostname
 * - Bottom-right compact box (when show_status==true): 3-bar Wi-Fi RSSI icon + optional VPN badge
 *   (wg_enable && !wg_up -> gray "VPN"; wg_enable && wg_up -> bright white "VPN")
 * Middle 90%+ of JPEG bytes remain zero-copy untouched. */
void app_osd_patch_jpeg(const uint8_t *jpg, size_t jpg_len,
                        bool enable, int8_t tz_offset_hours, const char *hostname,
                        bool show_status, bool wifi_ok, int8_t rssi_dbm,
                        bool wg_enable, bool wg_up,
                        app_osd_frame_t *out);

#ifdef __cplusplus
}
#endif
