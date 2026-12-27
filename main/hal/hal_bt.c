#include "hal/hal_bt.h"
#include "hal/hal_remote.h"
#include "core/sys_state.h"

#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include <stdio.h>
#include <ctype.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_timer.h"
#include "esp_log.h"

#if CONFIG_BT_NIMBLE_ENABLED
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "services/gap/ble_svc_gap.h"
#if CONFIG_ESP_HOSTED_ENABLE_BT_NIMBLE
#include "esp_hosted.h"
#endif
void ble_store_config_init(void);
#endif

static const char *TAG = "hal_bt";

static hal_bt_device_t s_devices[HAL_BT_MAX_DEVICES];
static size_t s_dev_count = 0;
static hal_bt_rx_cb_t s_rx_cb = NULL;
static void *s_rx_ctx = NULL;

#if CONFIG_BT_NIMBLE_ENABLED
#define MAX_DISC_SVCS   20
#define MAX_HID_REPORTS 8

typedef struct {
    uint16_t start_h;
    uint16_t end_h;
} disc_svc_range_t;

typedef struct {
    uint16_t val_handle;
    uint16_t end_handle;
    uint16_t cccd_handle;
    uint16_t ref_handle;
    uint8_t  report_id;
    uint8_t  report_type; /* 1=Input, 2=Output, 3=Feature */
} hid_report_t;

typedef enum {
    CONN_INTENT_NONE = 0,
    CONN_INTENT_SERIAL,
    CONN_INTENT_HID,
} conn_intent_t;

static bool     s_nimble_started = false;
static bool     s_synced         = false;
static bool     s_pending_scan   = false;
static bool     s_has_pend_conn  = false;
static hal_bt_device_t s_pend_dev;
static bool     s_has_pend_hid   = false;
static hal_bt_device_t s_pend_hid_dev;
static bool     s_connecting     = false;
static bool     s_hid_connecting = false;
static bool     s_hid_bg_conn    = false;
static conn_intent_t s_conn_intent = CONN_INTENT_NONE;
static bool     s_ctrl_inited    = false;
static bool     s_ctrl_enabled   = false;
static uint8_t  s_own_addr_type  = BLE_OWN_ADDR_PUBLIC;
static bool     s_reconn_task_started = false;

/* Connection Slot 1: BLE Serial */
static uint16_t s_conn_handle    = BLE_HS_CONN_HANDLE_NONE;
static uint16_t s_tx_val_handle  = 0;
static uint8_t  s_tx_props       = 0;
static uint16_t s_rx_val_handle  = 0;
static uint16_t s_rx_end_handle  = 0;
static uint8_t  s_rx_props       = 0;
static uint16_t s_rx_cccd_handle = 0;

/* BLE Serial Battery Service (0x180F -> 0x2A19) */
static uint16_t s_bat_val_handle  = 0;
static uint16_t s_bat_end_handle  = 0;
static uint16_t s_bat_cccd_handle = 0;
static volatile int s_peer_bat_pct = -1;

/* BLE Serial fallback handles */
static uint16_t s_fb_tx_handle   = 0;
static uint8_t  s_fb_tx_props    = 0;
static uint16_t s_fb_rx_handle   = 0;
static uint16_t s_fb_rx_end      = 0;
static uint8_t  s_fb_rx_props    = 0;
static uint16_t s_gen_tx_handle  = 0;
static uint8_t  s_gen_tx_props   = 0;
static uint16_t s_gen_rx_handle  = 0;
static uint16_t s_gen_rx_end     = 0;
static uint8_t  s_gen_rx_props   = 0;
static bool     s_disc_done      = false;
static char     s_active_uuid[16] = "";
static char     s_fb_uuid[16]     = "";
static char     s_gen_uuid[16]    = "";

/* Sequential GATT discovery queue for BLE Serial */
static disc_svc_range_t s_svcs[MAX_DISC_SVCS];
static size_t s_svc_cnt = 0;
static size_t s_svc_idx = 0;

/* Connection Slot 2: BLE HID Remote (Ugoos UR02 / HOGP) */
static uint16_t     s_hid_conn_handle   = BLE_HS_CONN_HANDLE_NONE;
static uint16_t     s_hid_svc_start     = 0;
static uint16_t     s_hid_svc_end       = 0;
static uint16_t     s_hid_bat_svc_start = 0;
static uint16_t     s_hid_bat_svc_end   = 0;
static uint16_t     s_hid_bat_val_h     = 0;
static uint16_t     s_hid_bat_end_h     = 0;
static uint16_t     s_hid_bat_cccd_h    = 0;
static volatile int s_hid_bat_pct       = -1;
static uint16_t     s_hid_ver_svc_start = 0;
static uint16_t     s_hid_ver_svc_end   = 0;
static uint16_t     s_hid_ver_ntf_h     = 0;
static uint16_t     s_hid_ver_ntf_end   = 0;
static uint16_t     s_hid_ver_cccd_h    = 0;
static uint16_t     s_hid_ver_wr_h      = 0;
static uint8_t      s_hid_ver_wr_props  = 0;
static volatile uint32_t s_hid_fw_ver   = 0;
static char         s_hid_ver_raw_hex[64] = "";
static hid_report_t s_hid_reports[MAX_HID_REPORTS];
static size_t       s_hid_rep_cnt       = 0;
static size_t       s_hid_step_idx      = 0;
static bool         s_hid_disc_started  = false;
static bool         s_hid_ready         = false;
static bool         s_hid_repaired_once = false;
static bool         s_hid_used_cache    = false;
static volatile bool s_hid_got_notify   = false;
static hal_bt_device_t s_hid_cur_dev;
static SemaphoreHandle_t s_reconn_sem   = NULL;
static esp_timer_handle_t s_hid_post_tmr = NULL;
static uint32_t s_hid_reconn_backoff_ms = 150;

/* Fast initial connection interval (7.5-11.25ms) + Wi-Fi-friendly 25% duty scan (60ms/15ms) */
static const struct ble_gap_conn_params k_hid_bg_conn_params = {
    .scan_itvl           = 96,   /* 60 ms (96 * 0.625 ms) */
    .scan_window         = 24,   /* 15 ms (25% duty cycle for smooth C6 Wi-Fi coex) */
    .itvl_min            = 6,    /* 7.5 ms fast handshake */
    .itvl_max            = 9,    /* 11.25 ms */
    .latency             = 0,
    .supervision_timeout = 400,  /* 4.0 s */
    .min_ce_len          = 0,
    .max_ce_len          = 0,
};

static const struct ble_gap_conn_params k_hid_fg_conn_params = {
    .scan_itvl           = 48,   /* 30 ms */
    .scan_window         = 24,   /* 15 ms (50% duty for manual pairing) */
    .itvl_min            = 6,    /* 7.5 ms */
    .itvl_max            = 9,    /* 11.25 ms */
    .latency             = 0,
    .supervision_timeout = 400,  /* 4.0 s */
    .min_ce_len          = 0,
    .max_ce_len          = 0,
};

static void signal_hid_reconnect(uint32_t delay_ms)
{
    s_hid_reconn_backoff_ms = delay_ms;
    if (s_reconn_sem) {
        xSemaphoreGive(s_reconn_sem);
    }
}

/* Configured target UUIDs (default: HM-10 / transparent BLE UART 0xFFE1) */
static ble_uuid_any_t s_cfg_rx_uuid = { .u16 = BLE_UUID16_INIT(0xFFE1) };
static ble_uuid_any_t s_cfg_tx_uuid = { .u16 = BLE_UUID16_INIT(0xFFE1) };

/* Standard BLE UUIDs */
static const ble_uuid16_t  s_hm10_svc_uuid  = BLE_UUID16_INIT(0xFFE0);
static const ble_uuid16_t  s_hm10_chr_uuid  = BLE_UUID16_INIT(0xFFE1);
static const ble_uuid16_t  s_bt580_svc_uuid = BLE_UUID16_INIT(0xFFF0);
static const ble_uuid16_t  s_bt580_chr_uuid = BLE_UUID16_INIT(0xFFF6);
static const ble_uuid16_t  s_hid_svc_uuid   = BLE_UUID16_INIT(0x1812);
static const ble_uuid128_t s_nus_svc_uuid = BLE_UUID128_INIT(
    0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0,
    0x93, 0xf3, 0xa3, 0xb5, 0x01, 0x00, 0x40, 0x6e);
static const ble_uuid128_t s_nus_rx_uuid = BLE_UUID128_INIT( /* Write to peripheral */
    0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0,
    0x93, 0xf3, 0xa3, 0xb5, 0x02, 0x00, 0x40, 0x6e);
static const ble_uuid128_t s_nus_tx_uuid = BLE_UUID128_INIT( /* Notify from peripheral */
    0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0,
    0x93, 0xf3, 0xa3, 0xb5, 0x03, 0x00, 0x40, 0x6e);

static int hex_nibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

static bool parse_ble_uuid(const char *str, ble_uuid_any_t *out)
{
    if (!str || !out) return false;
    while (*str && isspace((unsigned char)*str)) str++;
    if (str[0] == '0' && (str[1] == 'x' || str[1] == 'X')) str += 2;

    uint8_t bytes[16];
    size_t nibs = 0;
    uint8_t cur = 0;
    for (const char *p = str; *p && !isspace((unsigned char)*p); p++) {
        if (*p == '-') continue;
        int v = hex_nibble(*p);
        if (v < 0) return false;
        if ((nibs & 1) == 0) {
            cur = (uint8_t)(v << 4);
        } else {
            if (nibs / 2 >= 16) return false;
            bytes[nibs / 2] = (uint8_t)(cur | v);
        }
        nibs++;
    }

    if (nibs == 4) {
        out->u16.u.type = BLE_UUID_TYPE_16;
        out->u16.value  = (uint16_t)((bytes[0] << 8) | bytes[1]);
        return true;
    }
    if (nibs == 32) {
        static const uint8_t k_bt_base[12] = {
            0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0x80, 0x5f, 0x9b, 0x34, 0xfb
        };
        if (bytes[0] == 0x00 && bytes[1] == 0x00 && memcmp(bytes + 4, k_bt_base, 12) == 0) {
            out->u16.u.type = BLE_UUID_TYPE_16;
            out->u16.value  = (uint16_t)((bytes[2] << 8) | bytes[3]);
            return true;
        }
        out->u128.u.type = BLE_UUID_TYPE_128;
        for (int i = 0; i < 16; i++) {
            out->u128.value[i] = bytes[15 - i];
        }
        return true;
    }
    return false;
}

static bool parse_mac_str(const char *mac, uint8_t out[6])
{
    if (!mac || !out) return false;
    unsigned b[6];
    if (sscanf(mac, "%2x:%2x:%2x:%2x:%2x:%2x",
               &b[5], &b[4], &b[3], &b[2], &b[1], &b[0]) != 6) {
        return false;
    }
    for (int i = 0; i < 6; i++) out[i] = (uint8_t)b[i];
    return true;
}

static void fmt_addr(const uint8_t a[6], char out[24])
{
    snprintf(out, 24, "%02X:%02X:%02X:%02X:%02X:%02X",
             a[5], a[4], a[3], a[2], a[1], a[0]);
}

static bool name_looks_like_hid_remote(const char *name)
{
    if (!name || !name[0]) return false;
    if (strncasecmp(name, "UR02", 4) == 0) return true;
    if (strcasestr(name, "Ugoos") != NULL) return true;
    if (strcasestr(name, "Remote") != NULL) return true;
    return false;
}

static void sync_bt_connected_state(void)
{
    bool ser_up = (s_conn_handle != BLE_HS_CONN_HANDLE_NONE);
    bool hid_up = (s_hid_conn_handle != BLE_HS_CONN_HANDLE_NONE);
    g3k_state_lock();
    g3k_state_get()->bt.connected     = ser_up || hid_up;
    g3k_state_get()->bt.hid_connected = hid_up;
    if (!hid_up) {
        g3k_state_get()->bt.hid_battery = -1;
    }
    g3k_state_unlock();
}

static void cancel_bg_hid_connect(void)
{
    if (s_conn_intent == CONN_INTENT_HID && s_hid_bg_conn) {
        ble_gap_conn_cancel();
        s_hid_connecting = false;
        s_hid_bg_conn    = false;
        s_conn_intent    = CONN_INTENT_NONE;
    }
}

/* ==================== BLE SERIAL GATT PIPELINE ==================== */
static int on_bat_dsc_disc(uint16_t conn_handle, const struct ble_gatt_error *error,
                           uint16_t chr_val_handle, const struct ble_gatt_dsc *dsc, void *arg)
{
    (void)chr_val_handle; (void)arg;
    if (error->status == 0 && dsc) {
        if (s_bat_cccd_handle == 0 && ble_uuid_u16(&dsc->uuid.u) == BLE_GATT_DSC_CLT_CFG_UUID16) {
            s_bat_cccd_handle = dsc->handle;
        }
        return 0;
    }
    if (s_bat_cccd_handle != 0) {
        uint8_t en[2] = { 0x01, 0x00 };
        ble_gattc_write_flat(conn_handle, s_bat_cccd_handle, en, sizeof(en), NULL, NULL);
        ESP_LOGI(TAG, "Subscribed to BLE serial peer battery notifications (CCCD=0x%04X)", s_bat_cccd_handle);
    }
    return 0;
}

static int on_bat_read(uint16_t conn_handle, const struct ble_gatt_error *error,
                       struct ble_gatt_attr *attr, void *arg)
{
    (void)arg;
    if (error->status == 0 && attr && attr->om) {
        uint8_t val = 0;
        uint16_t len = 0;
        if (ble_hs_mbuf_to_flat(attr->om, &val, 1, &len) == 0 && len == 1 && val <= 100) {
            s_peer_bat_pct = (int)val;
            ESP_LOGI(TAG, "BLE peer battery: %d%%", s_peer_bat_pct);
        }
    }
    if (s_bat_val_handle != 0 && s_bat_end_handle > s_bat_val_handle) {
        ble_gattc_disc_all_dscs(conn_handle, s_bat_val_handle, s_bat_end_handle, on_bat_dsc_disc, NULL);
    }
    return 0;
}

static void start_bat_read(uint16_t conn_handle)
{
    if (s_bat_val_handle != 0) {
        ble_gattc_read(conn_handle, s_bat_val_handle, on_bat_read, NULL);
    }
}

static int on_cccd_write(uint16_t conn_handle, const struct ble_gatt_error *error,
                         struct ble_gatt_attr *attr, void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "CCCD write handle=0x%04X status=%d", attr ? attr->handle : 0, error ? error->status : -1);
    s_disc_done = true;
    start_bat_read(conn_handle);
    return 0;
}

static int on_dsc_disc(uint16_t conn_handle, const struct ble_gatt_error *error,
                       uint16_t chr_val_handle, const struct ble_gatt_dsc *dsc, void *arg)
{
    (void)chr_val_handle;
    (void)arg;
    if (error->status == 0 && dsc) {
        if (s_rx_cccd_handle == 0 && ble_uuid_u16(&dsc->uuid.u) == BLE_GATT_DSC_CLT_CFG_UUID16) {
            s_rx_cccd_handle = dsc->handle;
            ESP_LOGI(TAG, "Found CCCD handle=0x%04X for RX=0x%04X", s_rx_cccd_handle, s_rx_val_handle);
        }
        return 0;
    }

    if (s_rx_cccd_handle != 0) {
        uint8_t sub_val[2] = { 0x01, 0x00 };
        if (!(s_rx_props & BLE_GATT_CHR_PROP_NOTIFY) &&
            (s_rx_props & BLE_GATT_CHR_PROP_INDICATE)) {
            sub_val[0] = 0x02;
        }
        int rc = ble_gattc_write_flat(conn_handle, s_rx_cccd_handle, sub_val, sizeof(sub_val),
                                      on_cccd_write, NULL);
        ESP_LOGI(TAG, "Subscribing BLE RX CCCD=0x%04X mode=%u -> rc=%d", s_rx_cccd_handle, sub_val[0], rc);
        if (rc != 0) { s_disc_done = true; start_bat_read(conn_handle); }
    } else {
        ESP_LOGW(TAG, "No CCCD found for RX=0x%04X (status=%d)", s_rx_val_handle, error->status);
        s_disc_done = true;
        start_bat_read(conn_handle);
    }
    return 0;
}

static void fmt_short_ble_uuid(const ble_uuid_t *u, char out[16])
{
    if (!u) { out[0] = '\0'; return; }
    if (ble_uuid_cmp(u, &s_nus_rx_uuid.u) == 0 || ble_uuid_cmp(u, &s_nus_tx_uuid.u) == 0) {
        strcpy(out, "NUS");
        return;
    }
    uint16_t u16 = ble_uuid_u16(u);
    if (u16 != 0) {
        snprintf(out, 16, "%04X", (unsigned)u16);
        return;
    }
    char full[BLE_UUID_STR_LEN];
    ble_uuid_to_str(u, full);
    snprintf(out, 16, "%.8s", full);
}

static void finish_chr_discovery(uint16_t conn_handle)
{
    if (s_tx_val_handle == 0 && s_fb_tx_handle != 0) {
        s_tx_val_handle = s_fb_tx_handle;
        s_tx_props      = s_fb_tx_props;
        if (s_fb_uuid[0]) snprintf(s_active_uuid, sizeof(s_active_uuid), "%s", s_fb_uuid);
        ESP_LOGI(TAG, "Using fallback UART TX handle=0x%04X (%s)", s_tx_val_handle, s_active_uuid);
    }
    if (s_rx_val_handle == 0 && s_fb_rx_handle != 0) {
        s_rx_val_handle = s_fb_rx_handle;
        s_rx_end_handle = s_fb_rx_end;
        s_rx_props      = s_fb_rx_props;
        if (!s_active_uuid[0] && s_fb_uuid[0]) snprintf(s_active_uuid, sizeof(s_active_uuid), "%s", s_fb_uuid);
        ESP_LOGI(TAG, "Using fallback UART RX handle=0x%04X", s_rx_val_handle);
    }
    if (s_tx_val_handle == 0 && s_gen_tx_handle != 0) {
        s_tx_val_handle = s_gen_tx_handle;
        s_tx_props      = s_gen_tx_props;
        if (s_gen_uuid[0]) snprintf(s_active_uuid, sizeof(s_active_uuid), "%s", s_gen_uuid);
        ESP_LOGI(TAG, "Using generic TX handle=0x%04X (%s)", s_tx_val_handle, s_active_uuid);
    }
    if (s_rx_val_handle == 0 && s_gen_rx_handle != 0) {
        s_rx_val_handle = s_gen_rx_handle;
        s_rx_end_handle = s_gen_rx_end;
        s_rx_props      = s_gen_rx_props;
        ESP_LOGI(TAG, "Using generic RX handle=0x%04X", s_rx_val_handle);
    }

    ESP_LOGI(TAG, "BLE serial discovery complete: TX=0x%04X (props=0x%02X) RX=0x%04X (props=0x%02X, end=0x%04X)",
             s_tx_val_handle, s_tx_props, s_rx_val_handle, s_rx_props, s_rx_end_handle);

    if (s_rx_val_handle != 0 && s_rx_end_handle > s_rx_val_handle) {
        int rc = ble_gattc_disc_all_dscs(conn_handle, s_rx_val_handle, s_rx_end_handle, on_dsc_disc, NULL);
        if (rc != 0) {
            ESP_LOGW(TAG, "ble_gattc_disc_all_dscs rc=%d", rc);
            s_disc_done = true;
            start_bat_read(conn_handle);
        }
    } else {
        s_disc_done = true;
        start_bat_read(conn_handle);
    }
}

static void disc_next_svc_chrs(uint16_t conn_handle);

static int on_chr_disc(uint16_t conn_handle, const struct ble_gatt_error *error,
                       const struct ble_gatt_chr *chr, void *arg)
{
    uint16_t end_h = (uint16_t)(uintptr_t)arg;
    if (error->status == 0 && chr) {
        char ustr[BLE_UUID_STR_LEN];
        ble_uuid_to_str(&chr->uuid.u, ustr);
        ESP_LOGI(TAG, "  CHR uuid=%s val_h=0x%04X props=0x%02X", ustr, chr->val_handle, chr->properties);

        if (ble_uuid_cmp(&chr->uuid.u, &s_cfg_tx_uuid.u) == 0) {
            s_tx_val_handle = chr->val_handle;
            s_tx_props      = chr->properties;
            fmt_short_ble_uuid(&chr->uuid.u, s_active_uuid);
        }
        if (ble_uuid_cmp(&chr->uuid.u, &s_cfg_rx_uuid.u) == 0) {
            s_rx_val_handle = chr->val_handle;
            s_rx_end_handle = end_h;
            s_rx_props      = chr->properties;
            if (!s_active_uuid[0]) fmt_short_ble_uuid(&chr->uuid.u, s_active_uuid);
        }

        if (ble_uuid_cmp(&chr->uuid.u, &s_hm10_chr_uuid.u) == 0 ||
            ble_uuid_cmp(&chr->uuid.u, &s_bt580_chr_uuid.u) == 0) {
            if (s_fb_tx_handle == 0) {
                s_fb_tx_handle = chr->val_handle;
                s_fb_tx_props  = chr->properties;
                fmt_short_ble_uuid(&chr->uuid.u, s_fb_uuid);
            }
            if (s_fb_rx_handle == 0) { s_fb_rx_handle = chr->val_handle; s_fb_rx_end = end_h; s_fb_rx_props = chr->properties; }
        } else if (ble_uuid_cmp(&chr->uuid.u, &s_nus_rx_uuid.u) == 0) {
            if (s_fb_tx_handle == 0) { s_fb_tx_handle = chr->val_handle; s_fb_tx_props = chr->properties; strcpy(s_fb_uuid, "NUS"); }
        } else if (ble_uuid_cmp(&chr->uuid.u, &s_nus_tx_uuid.u) == 0) {
            if (s_fb_rx_handle == 0) { s_fb_rx_handle = chr->val_handle; s_fb_rx_end = end_h; s_fb_rx_props = chr->properties; }
        }

        uint16_t u16 = ble_uuid_u16(&chr->uuid.u);
        if (u16 == 0x2A19) {
            s_bat_val_handle = chr->val_handle;
            s_bat_end_handle = end_h;
        }

        bool is_std_sig = (u16 >= 0x2A00 && u16 <= 0x2AFF);
        if (!is_std_sig) {
            if (s_gen_tx_handle == 0 &&
                (chr->properties & (BLE_GATT_CHR_PROP_WRITE | BLE_GATT_CHR_PROP_WRITE_NO_RSP))) {
                s_gen_tx_handle = chr->val_handle;
                s_gen_tx_props  = chr->properties;
                fmt_short_ble_uuid(&chr->uuid.u, s_gen_uuid);
            }
            if (s_gen_rx_handle == 0 &&
                (chr->properties & (BLE_GATT_CHR_PROP_NOTIFY | BLE_GATT_CHR_PROP_INDICATE))) {
                s_gen_rx_handle = chr->val_handle;
                s_gen_rx_end    = end_h;
                s_gen_rx_props  = chr->properties;
            }
        }
    } else {
        s_svc_idx++;
        disc_next_svc_chrs(conn_handle);
    }
    return 0;
}

static void disc_next_svc_chrs(uint16_t conn_handle)
{
    while (s_svc_idx < s_svc_cnt) {
        disc_svc_range_t r = s_svcs[s_svc_idx];
        if (r.end_h > r.start_h) {
            int rc = ble_gattc_disc_all_chrs(conn_handle, r.start_h, r.end_h,
                                             on_chr_disc, (void *)(uintptr_t)r.end_h);
            if (rc == 0) return;
            ESP_LOGW(TAG, "disc_all_chrs [0x%04X..0x%04X] rc=%d", r.start_h, r.end_h, rc);
        }
        s_svc_idx++;
    }
    finish_chr_discovery(conn_handle);
}

static int on_all_svc_disc(uint16_t conn_handle, const struct ble_gatt_error *error,
                           const struct ble_gatt_svc *svc, void *arg)
{
    (void)arg;
    if (error->status == 0 && svc) {
        char ustr[BLE_UUID_STR_LEN];
        ble_uuid_to_str(&svc->uuid.u, ustr);
        ESP_LOGI(TAG, "SVC uuid=%s [0x%04X..0x%04X]", ustr, svc->start_handle, svc->end_handle);
        if (s_svc_cnt < MAX_DISC_SVCS) {
            s_svcs[s_svc_cnt].start_h = svc->start_handle;
            s_svcs[s_svc_cnt].end_h   = svc->end_handle;
            s_svc_cnt++;
        }
    } else {
        ESP_LOGI(TAG, "Discovered %u GATT services (status=%d); scanning characteristics...",
                 (unsigned)s_svc_cnt, error->status);
        s_svc_idx = 0;
        disc_next_svc_chrs(conn_handle);
    }
    return 0;
}

static int on_mtu_exchange(uint16_t conn_handle, const struct ble_gatt_error *error,
                           uint16_t mtu, void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "MTU exchange status=%d mtu=%u -> starting service discovery",
             error ? error->status : -1, (unsigned)mtu);
    int rc = ble_gattc_disc_all_svcs(conn_handle, on_all_svc_disc, NULL);
    if (rc != 0) {
        ESP_LOGW(TAG, "ble_gattc_disc_all_svcs rc=%d", rc);
    }
    return 0;
}

/* ==================== BLE HID REMOTE (HOGP 0x1812) PIPELINE ==================== */
static void hid_subscribe_next_cccd(uint16_t conn_handle);
static void hid_read_next_ref(uint16_t conn_handle);
static void hid_disc_next_dsc(uint16_t conn_handle);

static void hid_start_ver_query(uint16_t conn_handle);

static int on_hid_ver_wr_rsp(uint16_t conn_handle, const struct ble_gatt_error *error,
                             struct ble_gatt_attr *attr, void *arg)
{
    (void)conn_handle; (void)arg;
    ESP_LOGI(TAG, "UR02 ver write rsp handle=0x%04X status=%d",
             attr ? attr->handle : 0, error ? error->status : -1);
    return 0;
}

static int on_hid_ver_cccd_wr(uint16_t conn_handle, const struct ble_gatt_error *error,
                              struct ble_gatt_attr *attr, void *arg)
{
    (void)attr; (void)arg;
    ESP_LOGI(TAG, "UR02 ver CCCD wr status=%d wr_h=0x%04X props=0x%02X",
             error ? error->status : -1, s_hid_ver_wr_h, s_hid_ver_wr_props);
    if (error && error->status == 0 && s_hid_ver_wr_h != 0) {
        uint8_t cmd[2] = { 0x0F, 0x02 };
        int rc = (s_hid_ver_wr_props & BLE_GATT_CHR_PROP_WRITE_NO_RSP)
                 ? ble_gattc_write_no_rsp_flat(conn_handle, s_hid_ver_wr_h, cmd, sizeof(cmd))
                 : ble_gattc_write_flat(conn_handle, s_hid_ver_wr_h, cmd, sizeof(cmd), on_hid_ver_wr_rsp, NULL);
        ESP_LOGI(TAG, "UR02 version query sent (0x%04X <- 0F 02) rc=%d", s_hid_ver_wr_h, rc);
    }
    return 0;
}

static int on_hid_ver_dsc_disc(uint16_t conn_handle, const struct ble_gatt_error *error,
                               uint16_t chr_val_handle, const struct ble_gatt_dsc *dsc, void *arg)
{
    (void)chr_val_handle; (void)arg;
    if (error->status == 0 && dsc) {
        if (s_hid_ver_cccd_h == 0 && ble_uuid_u16(&dsc->uuid.u) == BLE_GATT_DSC_CLT_CFG_UUID16) {
            s_hid_ver_cccd_h = dsc->handle;
        }
        return 0;
    }
    ESP_LOGI(TAG, "UR02 ver dsc done: ntf=0x%04X cccd=0x%04X wr=0x%04X",
             s_hid_ver_ntf_h, s_hid_ver_cccd_h, s_hid_ver_wr_h);
    if (s_hid_ver_cccd_h != 0) {
        uint8_t en[2] = { 0x01, 0x00 };
        ble_gattc_write_flat(conn_handle, s_hid_ver_cccd_h, en, sizeof(en), on_hid_ver_cccd_wr, NULL);
    }
    return 0;
}

static int on_hid_ver_chr_disc(uint16_t conn_handle, const struct ble_gatt_error *error,
                               const struct ble_gatt_chr *chr, void *arg)
{
    (void)arg;
    if (error->status == 0 && chr) {
        if (s_hid_ver_ntf_h != 0 && s_hid_ver_ntf_end == s_hid_ver_svc_end &&
            chr->def_handle > s_hid_ver_ntf_h) {
            s_hid_ver_ntf_end = chr->def_handle - 1;
        }
        uint16_t u16 = ble_uuid_u16(&chr->uuid.u);
        ESP_LOGI(TAG, "UR02 ver chr uuid=0x%04X def=0x%04X val=0x%04X props=0x%02X",
                 u16, chr->def_handle, chr->val_handle, chr->properties);
        if (u16 == 0x2B00) {
            s_hid_ver_ntf_h   = chr->val_handle;
            s_hid_ver_ntf_end = s_hid_ver_svc_end;
        } else if (u16 == 0x2B01) {
            s_hid_ver_wr_h     = chr->val_handle;
            s_hid_ver_wr_props = chr->properties;
        }
        return 0;
    }
    if (s_hid_ver_ntf_h != 0 && s_hid_ver_wr_h != 0 && s_hid_ver_ntf_end > s_hid_ver_ntf_h) {
        ble_gattc_disc_all_dscs(conn_handle, s_hid_ver_ntf_h, s_hid_ver_ntf_end, on_hid_ver_dsc_disc, NULL);
    }
    return 0;
}

static void hid_start_ver_query(uint16_t conn_handle)
{
    if (s_hid_fw_ver != 0) return; /* Already queried once */
    if (s_hid_ver_svc_start != 0 && s_hid_ver_svc_end > s_hid_ver_svc_start) {
        ble_gattc_disc_all_chrs(conn_handle, s_hid_ver_svc_start, s_hid_ver_svc_end,
                                on_hid_ver_chr_disc, NULL);
    }
}

static void hid_save_cache(void);
static int on_hid_fast_bat_read(uint16_t conn_handle, const struct ble_gatt_error *error,
                                struct ble_gatt_attr *attr, void *arg);

static int on_hid_bat_cccd_wr(uint16_t conn_handle, const struct ble_gatt_error *error,
                              struct ble_gatt_attr *attr, void *arg)
{
    (void)error; (void)attr; (void)arg;
    hid_save_cache();
    hid_start_ver_query(conn_handle);
    return 0;
}

static int on_hid_bat_dsc_disc(uint16_t conn_handle, const struct ble_gatt_error *error,
                               uint16_t chr_val_handle, const struct ble_gatt_dsc *dsc, void *arg)
{
    (void)chr_val_handle; (void)arg;
    if (error->status == 0 && dsc) {
        if (s_hid_bat_cccd_h == 0 && ble_uuid_u16(&dsc->uuid.u) == BLE_GATT_DSC_CLT_CFG_UUID16) {
            s_hid_bat_cccd_h = dsc->handle;
        }
        return 0;
    }
    hid_save_cache();
    if (s_hid_bat_cccd_h != 0) {
        uint8_t en[2] = { 0x01, 0x00 };
        if (ble_gattc_write_flat(conn_handle, s_hid_bat_cccd_h, en, sizeof(en), on_hid_bat_cccd_wr, NULL) != 0) {
            hid_start_ver_query(conn_handle);
        }
    } else {
        hid_start_ver_query(conn_handle);
    }
    return 0;
}

static int on_hid_bat_read(uint16_t conn_handle, const struct ble_gatt_error *error,
                           struct ble_gatt_attr *attr, void *arg)
{
    (void)arg;
    if (error->status == 0 && attr && attr->om) {
        uint8_t val = 0;
        uint16_t len = 0;
        if (ble_hs_mbuf_to_flat(attr->om, &val, 1, &len) == 0 && len == 1 && val <= 100) {
            s_hid_bat_pct = (int)val;
            g3k_state_lock();
            g3k_state_get()->bt.hid_battery = s_hid_bat_pct;
            g3k_state_unlock();
            ESP_LOGI(TAG, "HID remote battery: %d%%", s_hid_bat_pct);
        }
    }
    if (s_hid_bat_val_h != 0 && s_hid_bat_end_h > s_hid_bat_val_h) {
        if (ble_gattc_disc_all_dscs(conn_handle, s_hid_bat_val_h, s_hid_bat_end_h, on_hid_bat_dsc_disc, NULL) != 0) {
            hid_start_ver_query(conn_handle);
        }
    } else {
        hid_start_ver_query(conn_handle);
    }
    return 0;
}

static int on_hid_bat_chr_disc(uint16_t conn_handle, const struct ble_gatt_error *error,
                               const struct ble_gatt_chr *chr, void *arg)
{
    (void)arg;
    if (error->status == 0 && chr) {
        if (ble_uuid_u16(&chr->uuid.u) == 0x2A19) {
            s_hid_bat_val_h = chr->val_handle;
            s_hid_bat_end_h = s_hid_bat_svc_end;
        }
        return 0;
    }
    if (s_hid_bat_val_h != 0) {
        if (ble_gattc_read(conn_handle, s_hid_bat_val_h, on_hid_bat_read, NULL) != 0) {
            hid_start_ver_query(conn_handle);
        }
    } else {
        hid_start_ver_query(conn_handle);
    }
    return 0;
}

static void hid_finish_setup(uint16_t conn_handle)
{
    s_hid_ready = true;
    hid_save_cache();
    ESP_LOGI(TAG, "BLE HID Remote ready (%u report(s) subscribed)", (unsigned)s_hid_rep_cnt);
    if (s_hid_bat_svc_start != 0 && s_hid_bat_svc_end > s_hid_bat_svc_start) {
        if (ble_gattc_disc_all_chrs(conn_handle, s_hid_bat_svc_start, s_hid_bat_svc_end,
                                    on_hid_bat_chr_disc, NULL) != 0) {
            hid_start_ver_query(conn_handle);
        }
    } else if (s_hid_bat_val_h != 0) {
        ble_gattc_read(conn_handle, s_hid_bat_val_h, on_hid_fast_bat_read, NULL);
    } else {
        hid_start_ver_query(conn_handle);
    }
}

static int on_hid_cccd_write(uint16_t conn_handle, const struct ble_gatt_error *error,
                             struct ble_gatt_attr *attr, void *arg)
{
    size_t idx = (size_t)(uintptr_t)arg;
    ESP_LOGI(TAG, "HID CCCD[%u] handle=0x%04X (report_id=%u) status=%d",
             (unsigned)idx, attr ? attr->handle : 0,
             idx < s_hid_rep_cnt ? (unsigned)s_hid_reports[idx].report_id : 0U,
             error ? error->status : -1);
    s_hid_step_idx = idx + 1;
    hid_subscribe_next_cccd(conn_handle);
    return 0;
}

static void hid_subscribe_next_cccd(uint16_t conn_handle)
{
    while (s_hid_step_idx < s_hid_rep_cnt) {
        size_t i = s_hid_step_idx;
        hid_report_t *r = &s_hid_reports[i];
        bool is_input = (r->ref_handle == 0 || r->report_type == 1);
        if (r->cccd_handle != 0 && is_input) {
            uint8_t en[2] = { 0x01, 0x00 };
            int rc = ble_gattc_write_flat(conn_handle, r->cccd_handle, en, sizeof(en),
                                          on_hid_cccd_write, (void *)(uintptr_t)i);
            if (rc == 0) return;
            ESP_LOGW(TAG, "HID write CCCD 0x%04X rc=%d", r->cccd_handle, rc);
        }
        s_hid_step_idx++;
    }
    hid_finish_setup(conn_handle);
}

static int on_hid_ref_read(uint16_t conn_handle, const struct ble_gatt_error *error,
                           struct ble_gatt_attr *attr, void *arg)
{
    size_t idx = (size_t)(uintptr_t)arg;
    if (error->status == 0 && attr && attr->om && idx < s_hid_rep_cnt) {
        uint8_t buf[2] = {0};
        uint16_t len = 0;
        if (ble_hs_mbuf_to_flat(attr->om, buf, sizeof(buf), &len) == 0 && len == 2) {
            s_hid_reports[idx].report_id   = buf[0];
            s_hid_reports[idx].report_type = buf[1];
            ESP_LOGI(TAG, "HID Report[%u] val=0x%04X cccd=0x%04X -> id=%u type=%u",
                     (unsigned)idx, s_hid_reports[idx].val_handle, s_hid_reports[idx].cccd_handle,
                     (unsigned)buf[0], (unsigned)buf[1]);
        }
    }
    s_hid_step_idx = idx + 1;
    hid_read_next_ref(conn_handle);
    return 0;
}

static void hid_read_next_ref(uint16_t conn_handle)
{
    while (s_hid_step_idx < s_hid_rep_cnt) {
        size_t i = s_hid_step_idx;
        if (s_hid_reports[i].ref_handle != 0) {
            int rc = ble_gattc_read(conn_handle, s_hid_reports[i].ref_handle,
                                    on_hid_ref_read, (void *)(uintptr_t)i);
            if (rc == 0) return;
            ESP_LOGW(TAG, "HID read ref 0x%04X rc=%d", s_hid_reports[i].ref_handle, rc);
        }
        s_hid_step_idx++;
    }
    s_hid_step_idx = 0;
    hid_subscribe_next_cccd(conn_handle);
}

static int on_hid_dsc_disc(uint16_t conn_handle, const struct ble_gatt_error *error,
                           uint16_t chr_val_handle, const struct ble_gatt_dsc *dsc, void *arg)
{
    (void)chr_val_handle;
    size_t idx = (size_t)(uintptr_t)arg;
    if (error->status == 0 && dsc && idx < s_hid_rep_cnt) {
        uint16_t u16 = ble_uuid_u16(&dsc->uuid.u);
        if (u16 == BLE_GATT_DSC_CLT_CFG_UUID16 && s_hid_reports[idx].cccd_handle == 0) {
            s_hid_reports[idx].cccd_handle = dsc->handle;
        } else if (u16 == 0x2908 && s_hid_reports[idx].ref_handle == 0) {
            s_hid_reports[idx].ref_handle = dsc->handle;
        }
        return 0;
    }
    s_hid_step_idx = idx + 1;
    hid_disc_next_dsc(conn_handle);
    return 0;
}

static void hid_disc_next_dsc(uint16_t conn_handle)
{
    while (s_hid_step_idx < s_hid_rep_cnt) {
        size_t i = s_hid_step_idx;
        hid_report_t *r = &s_hid_reports[i];
        if (r->end_handle > r->val_handle) {
            int rc = ble_gattc_disc_all_dscs(conn_handle, r->val_handle, r->end_handle,
                                             on_hid_dsc_disc, (void *)(uintptr_t)i);
            if (rc == 0) return;
            ESP_LOGW(TAG, "HID disc_all_dscs [0x%04X..0x%04X] rc=%d", r->val_handle, r->end_handle, rc);
        }
        s_hid_step_idx++;
    }
    s_hid_step_idx = 0;
    hid_read_next_ref(conn_handle);
}

static int on_hid_chr_disc(uint16_t conn_handle, const struct ble_gatt_error *error,
                           const struct ble_gatt_chr *chr, void *arg)
{
    (void)arg;
    if (error->status == 0 && chr) {
        /* Close previous report's descriptor range at this characteristic's def_handle - 1 */
        if (s_hid_rep_cnt > 0 &&
            s_hid_reports[s_hid_rep_cnt - 1].end_handle == s_hid_svc_end &&
            chr->def_handle > s_hid_reports[s_hid_rep_cnt - 1].val_handle) {
            s_hid_reports[s_hid_rep_cnt - 1].end_handle = chr->def_handle - 1;
        }

        uint16_t u16 = ble_uuid_u16(&chr->uuid.u);
        if (u16 == 0x2A4D && (chr->properties & BLE_GATT_CHR_PROP_NOTIFY) &&
            s_hid_rep_cnt < MAX_HID_REPORTS) {
            hid_report_t *r = &s_hid_reports[s_hid_rep_cnt++];
            memset(r, 0, sizeof(*r));
            r->val_handle = chr->val_handle;
            r->end_handle = s_hid_svc_end;
            ESP_LOGI(TAG, "HID Notify Report chr val_h=0x%04X props=0x%02X",
                     chr->val_handle, chr->properties);
        }
        return 0;
    }

    ESP_LOGI(TAG, "HID service scan done: %u notify report(s)", (unsigned)s_hid_rep_cnt);
    s_hid_step_idx = 0;
    hid_disc_next_dsc(conn_handle);
    return 0;
}

static int on_hid_svc_disc(uint16_t conn_handle, const struct ble_gatt_error *error,
                           const struct ble_gatt_svc *svc, void *arg)
{
    (void)arg;
    if (error->status == 0 && svc) {
        char ustr[BLE_UUID_STR_LEN];
        ble_uuid_to_str(&svc->uuid.u, ustr);
        ESP_LOGI(TAG, "HID peer SVC %s [0x%04X..0x%04X]", ustr, svc->start_handle, svc->end_handle);
        uint16_t u16 = ble_uuid_u16(&svc->uuid.u);
        if (u16 == 0x1812) {
            s_hid_svc_start = svc->start_handle;
            s_hid_svc_end   = svc->end_handle;
        } else if (u16 == 0x180F) {
            s_hid_bat_svc_start = svc->start_handle;
            s_hid_bat_svc_end   = svc->end_handle;
        } else if (u16 == 0x1920) {
            s_hid_ver_svc_start = svc->start_handle;
            s_hid_ver_svc_end   = svc->end_handle;
        }
        return 0;
    }

    if (s_hid_svc_start != 0 && s_hid_svc_end > s_hid_svc_start) {
        int rc = ble_gattc_disc_all_chrs(conn_handle, s_hid_svc_start, s_hid_svc_end,
                                         on_hid_chr_disc, NULL);
        if (rc != 0) ESP_LOGW(TAG, "HID disc_all_chrs rc=%d", rc);
    } else {
        ESP_LOGW(TAG, "Peer does not expose HID Service (0x1812)");
    }
    return 0;
}

static void hid_save_cache(void)
{
    if (s_hid_rep_cnt == 0) return;
    bool changed = false;
    g3k_state_lock();
    g3k_sys_settings_t *ss = &g3k_state_get()->settings;
    uint8_t n = (uint8_t)(s_hid_rep_cnt < 8 ? s_hid_rep_cnt : 8);
    if (ss->remote_hid_rep_cnt != n ||
        ss->remote_hid_bat_val_h != s_hid_bat_val_h ||
        ss->remote_hid_bat_cccd_h != s_hid_bat_cccd_h) {
        changed = true;
    }
    for (uint8_t i = 0; i < n && !changed; i++) {
        if (ss->remote_hid_reps[i].val_handle  != s_hid_reports[i].val_handle ||
            ss->remote_hid_reps[i].cccd_handle != s_hid_reports[i].cccd_handle ||
            ss->remote_hid_reps[i].report_id   != s_hid_reports[i].report_id ||
            ss->remote_hid_reps[i].report_type != s_hid_reports[i].report_type) {
            changed = true;
        }
    }
    if (changed) {
        ss->remote_hid_rep_cnt    = n;
        ss->remote_hid_bat_val_h  = s_hid_bat_val_h;
        ss->remote_hid_bat_cccd_h = s_hid_bat_cccd_h;
        for (uint8_t i = 0; i < n; i++) {
            ss->remote_hid_reps[i].val_handle  = s_hid_reports[i].val_handle;
            ss->remote_hid_reps[i].cccd_handle = s_hid_reports[i].cccd_handle;
            ss->remote_hid_reps[i].report_id   = s_hid_reports[i].report_id;
            ss->remote_hid_reps[i].report_type = s_hid_reports[i].report_type;
        }
    }
    g3k_state_unlock();
    if (changed) {
        g3k_state_save_settings();
        ESP_LOGI(TAG, "Cached %u HID report handle(s) (bat=0x%04X)", (unsigned)n, s_hid_bat_val_h);
    }
}

static void hid_clear_cache(void)
{
    s_hid_used_cache = false;
    g3k_state_lock();
    g3k_sys_settings_t *ss = &g3k_state_get()->settings;
    bool had = (ss->remote_hid_rep_cnt > 0 || ss->remote_hid_bat_val_h != 0);
    ss->remote_hid_rep_cnt    = 0;
    ss->remote_hid_bat_val_h  = 0;
    ss->remote_hid_bat_cccd_h = 0;
    memset(ss->remote_hid_reps, 0, sizeof(ss->remote_hid_reps));
    g3k_state_unlock();
    if (had) g3k_state_save_settings();
}

static bool hid_try_load_cache(const uint8_t addr[6])
{
    char mac[24];
    fmt_addr(addr, mac);
    bool ok = false;

    g3k_state_lock();
    const g3k_sys_settings_t *ss = &g3k_state_get()->settings;
    if (ss->remote_ble_mac[0] && strcasecmp(ss->remote_ble_mac, mac) == 0 &&
        ss->remote_hid_rep_cnt > 0 && ss->remote_hid_rep_cnt <= MAX_HID_REPORTS) {
        s_hid_rep_cnt = ss->remote_hid_rep_cnt;
        for (size_t i = 0; i < s_hid_rep_cnt; i++) {
            memset(&s_hid_reports[i], 0, sizeof(s_hid_reports[i]));
            s_hid_reports[i].val_handle  = ss->remote_hid_reps[i].val_handle;
            s_hid_reports[i].cccd_handle = ss->remote_hid_reps[i].cccd_handle;
            s_hid_reports[i].report_id   = ss->remote_hid_reps[i].report_id;
            s_hid_reports[i].report_type = ss->remote_hid_reps[i].report_type;
        }
        s_hid_bat_val_h  = ss->remote_hid_bat_val_h;
        s_hid_bat_cccd_h = ss->remote_hid_bat_cccd_h;
        ok = true;
    }
    g3k_state_unlock();
    return ok;
}

/* Deferred post-connect housekeeping (1.5s after fast reconnect so first key has zero contention) */
static int on_hid_fast_bat_read(uint16_t conn_handle, const struct ble_gatt_error *error,
                                struct ble_gatt_attr *attr, void *arg)
{
    (void)conn_handle; (void)arg;
    if (error->status == 0 && attr && attr->om) {
        uint8_t val = 0;
        uint16_t len = 0;
        if (ble_hs_mbuf_to_flat(attr->om, &val, 1, &len) == 0 && len == 1 && val <= 100) {
            s_hid_bat_pct = (int)val;
            g3k_state_lock();
            g3k_state_get()->bt.hid_battery = s_hid_bat_pct;
            g3k_state_unlock();
            ESP_LOGI(TAG, "HID remote battery (fast): %d%%", s_hid_bat_pct);
        }
    }
    return 0;
}

static void hid_post_connect_cb(void *arg)
{
    (void)arg;
    uint16_t ch = s_hid_conn_handle;
    if (ch == BLE_HS_CONN_HANDLE_NONE || !s_hid_ready) return;

    /* If remote somehow forgot CCCDs (e.g. battery swap) and no notify arrived yet, re-confirm gently */
    if (s_hid_used_cache && !s_hid_got_notify && s_hid_rep_cnt > 0) {
        s_hid_step_idx = 0;
        hid_subscribe_next_cccd(ch);
        return;
    }

    if (s_hid_bat_val_h != 0) {
        ble_gattc_read(ch, s_hid_bat_val_h, on_hid_fast_bat_read, NULL);
    }
}

static void start_hid_gatt_discovery(uint16_t conn_handle)
{
    if (s_hid_disc_started) return;
    s_hid_disc_started  = true;
    s_hid_svc_start     = 0;
    s_hid_svc_end       = 0;
    s_hid_bat_svc_start = 0;
    s_hid_bat_svc_end   = 0;
    s_hid_bat_val_h     = 0;
    s_hid_bat_end_h     = 0;
    s_hid_bat_cccd_h    = 0;
    s_hid_ver_svc_start = 0;
    s_hid_ver_svc_end   = 0;
    s_hid_ver_ntf_h     = 0;
    s_hid_ver_ntf_end   = 0;
    s_hid_ver_cccd_h    = 0;
    s_hid_ver_wr_h      = 0;
    s_hid_fw_ver        = 0;
    s_hid_ver_raw_hex[0]= '\0';
    s_hid_rep_cnt       = 0;
    s_hid_step_idx      = 0;
    int rc = ble_gattc_disc_all_svcs(conn_handle, on_hid_svc_disc, NULL);
    if (rc != 0) {
        ESP_LOGW(TAG, "HID disc_all_svcs rc=%d", rc);
    }
}

static void persist_hid_remote(const hal_bt_device_t *dev)
{
    if (!dev) return;
    char mac[24];
    fmt_addr(dev->addr, mac);
    const char *nm = dev->name[0] ? dev->name : "UR02";
    bool changed = false;
    g3k_state_lock();
    g3k_sys_settings_t *ss = &g3k_state_get()->settings;
    if (strcasecmp(ss->remote_ble_mac, mac) != 0 ||
        ss->remote_ble_atype != dev->addr_type ||
        strcmp(ss->remote_ble_name, nm) != 0) {
        snprintf(ss->remote_ble_mac, sizeof(ss->remote_ble_mac), "%s", mac);
        ss->remote_ble_atype = dev->addr_type;
        snprintf(ss->remote_ble_name, sizeof(ss->remote_ble_name), "%.39s", nm);
        changed = true;
    }
    snprintf(g3k_state_get()->bt.hid_name, sizeof(g3k_state_get()->bt.hid_name), "%.47s", nm);
    snprintf(g3k_state_get()->bt.hid_addr, sizeof(g3k_state_get()->bt.hid_addr), "%s", mac);
    g3k_state_unlock();
    if (changed) {
        g3k_state_save_settings();
    }
}

/* ==================== GAP EVENT CALLBACK ==================== */
static int gap_event_cb(struct ble_gap_event *ev, void *arg)
{
    (void)arg;
    switch (ev->type) {
    case BLE_GAP_EVENT_DISC: {
        struct ble_hs_adv_fields fields = {0};
        ble_hs_adv_parse_fields(&fields, ev->disc.data, ev->disc.length_data);

        bool adv_has_name = (fields.name && fields.name_len > 0);
        bool adv_has_uart = false;
        bool adv_has_hid  = false;
        for (int u = 0; u < fields.num_uuids16; u++) {
            if (ble_uuid_cmp(&fields.uuids16[u].u, &s_hm10_svc_uuid.u) == 0 ||
                ble_uuid_cmp(&fields.uuids16[u].u, &s_bt580_svc_uuid.u) == 0) {
                adv_has_uart = true;
            }
            if (ble_uuid_cmp(&fields.uuids16[u].u, &s_hid_svc_uuid.u) == 0) {
                adv_has_hid = true;
            }
        }
        for (int u = 0; u < fields.num_uuids128; u++) {
            if (ble_uuid_cmp(&fields.uuids128[u].u, &s_nus_svc_uuid.u) == 0) {
                adv_has_uart = true;
            }
        }
        if (fields.appearance_is_present &&
            (fields.appearance == 0x0180 || fields.appearance == 0x03C1 || fields.appearance == 0x03C2)) {
            adv_has_hid = true;
        }

        char nm_tmp[40] = "";
        if (adv_has_name) {
            size_t n = fields.name_len < 39 ? fields.name_len : 39;
            memcpy(nm_tmp, fields.name, n);
            nm_tmp[n] = '\0';
            if (name_looks_like_hid_remote(nm_tmp)) {
                adv_has_hid = true;
            }
        }

        g3k_state_lock();
        int idx = -1;
        for (size_t i = 0; i < s_dev_count; i++) {
            if (memcmp(s_devices[i].addr, ev->disc.addr.val, 6) == 0) {
                idx = (int)i;
                break;
            }
        }
        if (idx < 0) {
            if (s_dev_count < HAL_BT_MAX_DEVICES) {
                idx = (int)s_dev_count++;
            } else if (adv_has_name || adv_has_uart || adv_has_hid) {
                int worst = -1;
                for (size_t i = 0; i < s_dev_count; i++) {
                    if (!s_devices[i].has_nus && !s_devices[i].has_hid && !s_devices[i].name[0]) {
                        if (worst < 0 || s_devices[i].rssi < s_devices[worst].rssi) {
                            worst = (int)i;
                        }
                    }
                }
                idx = worst;
            }
            if (idx >= 0) {
                memset(&s_devices[idx], 0, sizeof(s_devices[idx]));
                memcpy(s_devices[idx].addr, ev->disc.addr.val, 6);
                s_devices[idx].addr_type = ev->disc.addr.type;
            }
        }
        if (idx >= 0) {
            s_devices[idx].rssi = ev->disc.rssi;
            if (adv_has_name) {
                snprintf(s_devices[idx].name, sizeof(s_devices[idx].name), "%s", nm_tmp);
            }
            if (adv_has_uart) s_devices[idx].has_nus = true;
            if (adv_has_hid)  s_devices[idx].has_hid = true;
        }
        g3k_state_unlock();
        break;
    }

    case BLE_GAP_EVENT_DISC_COMPLETE:
        g3k_state_lock();
        g3k_state_get()->bt.scanning = false;
        g3k_state_unlock();
        signal_hid_reconnect(150);
        break;

    case BLE_GAP_EVENT_CONNECT: {
        conn_intent_t intent = s_conn_intent;
        bool was_bg = s_hid_bg_conn;
        s_conn_intent = CONN_INTENT_NONE;
        s_hid_bg_conn = false;

        if (intent == CONN_INTENT_HID) {
            s_hid_connecting = false;
            if (ev->connect.status == 0) {
                ESP_LOGI(TAG, "BLE HID Remote connected handle=%u", (unsigned)ev->connect.conn_handle);
                s_hid_conn_handle   = ev->connect.conn_handle;
                s_hid_disc_started  = false;
                s_hid_ready         = false;
                s_hid_repaired_once = false;
                s_hid_got_notify    = false;
                s_hid_bat_pct       = -1;

                /* Pre-populate cached HID handles BEFORE encryption completes so the
                 * remote's buffered first keypress notify is never dropped! */
                s_hid_used_cache = hid_try_load_cache(s_hid_cur_dev.addr);
                if (s_hid_used_cache) {
                    ESP_LOGI(TAG, "Pre-loaded %u cached HID handle(s) for instant first-key",
                             (unsigned)s_hid_rep_cnt);
                }

                persist_hid_remote(&s_hid_cur_dev);
                sync_bt_connected_state();

                /* HOGP (0x1812) requires BLE SMP encryption/bonding */
                int rc = ble_gap_security_initiate(s_hid_conn_handle);
                ESP_LOGI(TAG, "ble_gap_security_initiate(HID) -> rc=%d", rc);
                if (rc == BLE_HS_EALREADY) {
                    if (s_hid_used_cache) {
                        s_hid_disc_started = true;
                        s_hid_ready = true;
                        if (s_hid_post_tmr) {
                            esp_timer_stop(s_hid_post_tmr);
                            esp_timer_start_once(s_hid_post_tmr, 1500000ULL);
                        }
                    } else {
                        start_hid_gatt_discovery(s_hid_conn_handle);
                    }
                } else if (rc != 0) {
                    ESP_LOGW(TAG, "HID security initiate failed (rc=%d), trying discovery", rc);
                    s_hid_used_cache = false;
                    start_hid_gatt_discovery(s_hid_conn_handle);
                }
            } else {
                if (!was_bg) {
                    ESP_LOGW(TAG, "BLE HID connect failed status=%d", ev->connect.status);
                } else {
                    ESP_LOGD(TAG, "BLE HID bg reconnect status=%d", ev->connect.status);
                }
                s_hid_conn_handle = BLE_HS_CONN_HANDLE_NONE;
                sync_bt_connected_state();
                signal_hid_reconnect(600);
            }
            break;
        }

        /* Serial slot connect */
        ESP_LOGI(TAG, "BLE_GAP_EVENT_CONNECT (serial) status=%d handle=%u",
                 ev->connect.status, (unsigned)ev->connect.conn_handle);
        s_connecting = false;
        if (ev->connect.status == 0) {
            s_conn_handle     = ev->connect.conn_handle;
            s_tx_val_handle   = 0;
            s_tx_props        = 0;
            s_rx_val_handle   = 0;
            s_rx_end_handle   = 0;
            s_rx_props        = 0;
            s_rx_cccd_handle  = 0;
            s_bat_val_handle  = 0;
            s_bat_end_handle  = 0;
            s_bat_cccd_handle = 0;
            s_peer_bat_pct    = -1;
            s_fb_tx_handle    = 0;
            s_fb_rx_handle    = 0;
            s_gen_tx_handle   = 0;
            s_gen_rx_handle   = 0;
            s_disc_done       = false;
            s_active_uuid[0]  = '\0';
            s_fb_uuid[0]      = '\0';
            s_gen_uuid[0]     = '\0';
            s_svc_cnt         = 0;
            s_svc_idx         = 0;
            sync_bt_connected_state();
            int rc = ble_gattc_exchange_mtu(s_conn_handle, on_mtu_exchange, NULL);
            if (rc != 0) {
                ESP_LOGW(TAG, "ble_gattc_exchange_mtu rc=%d -> direct service discovery", rc);
                ble_gattc_disc_all_svcs(s_conn_handle, on_all_svc_disc, NULL);
            }
        } else {
            s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
            sync_bt_connected_state();
        }
        break;
    }

    case BLE_GAP_EVENT_ENC_CHANGE: {
        ESP_LOGI(TAG, "BLE_GAP_EVENT_ENC_CHANGE handle=%u status=%d",
                 (unsigned)ev->enc_change.conn_handle, ev->enc_change.status);
        if (ev->enc_change.conn_handle == s_hid_conn_handle) {
            if (ev->enc_change.status == 0) {
                if (s_hid_used_cache && s_hid_rep_cnt > 0) {
                    s_hid_disc_started = true;
                    s_hid_ready        = true;
                    ESP_LOGI(TAG, "BLE HID Remote fast-ready via cached handles (%u report(s))",
                             (unsigned)s_hid_rep_cnt);
                    if (s_hid_post_tmr) {
                        esp_timer_stop(s_hid_post_tmr);
                        esp_timer_start_once(s_hid_post_tmr, 1500000ULL);
                    }
                } else {
                    start_hid_gatt_discovery(s_hid_conn_handle);
                }
            } else if (!s_hid_repaired_once) {
                /* Stale bond (e.g. remote was reset with Back+Menu) -> delete bond & cache, retry once */
                s_hid_repaired_once = true;
                hid_clear_cache();
                struct ble_gap_conn_desc desc;
                if (ble_gap_conn_find(s_hid_conn_handle, &desc) == 0) {
                    ESP_LOGW(TAG, "HID enc failed (status=%d), deleting stale bond & retrying",
                             ev->enc_change.status);
                    ble_store_util_delete_peer(&desc.peer_id_addr);
                }
                int rc = ble_gap_security_initiate(s_hid_conn_handle);
                if (rc != 0) {
                    start_hid_gatt_discovery(s_hid_conn_handle);
                }
            } else {
                ESP_LOGW(TAG, "HID encryption failed twice (status=%d)", ev->enc_change.status);
            }
        }
        break;
    }

    case BLE_GAP_EVENT_REPEAT_PAIRING: {
        struct ble_gap_conn_desc desc;
        if (ble_gap_conn_find(ev->repeat_pairing.conn_handle, &desc) == 0) {
            ble_store_util_delete_peer(&desc.peer_id_addr);
        }
        return BLE_GAP_REPEAT_PAIRING_RETRY;
    }

    case BLE_GAP_EVENT_CONN_UPDATE_REQ:
        /* Accept UR02 PPCP (10ms interval, slave_latency=99, 4000ms supervision timeout) */
        return 0;

    case BLE_GAP_EVENT_DISCONNECT: {
        uint16_t h = ev->disconnect.conn.conn_handle;
        ESP_LOGI(TAG, "BLE_GAP_EVENT_DISCONNECT handle=%u reason=%d",
                 (unsigned)h, ev->disconnect.reason);
        if (h == s_hid_conn_handle) {
            if (s_hid_post_tmr) esp_timer_stop(s_hid_post_tmr);
            s_hid_conn_handle   = BLE_HS_CONN_HANDLE_NONE;
            s_hid_connecting    = false;
            s_hid_disc_started  = false;
            s_hid_ready         = false;
            s_hid_got_notify    = false;
            s_hid_bat_pct       = -1;
            hal_remote_on_disconnect();
            sync_bt_connected_state();
            /* Immediately re-arm continuous low-duty background connect */
            signal_hid_reconnect(150);
        } else if (h == s_conn_handle) {
            s_connecting      = false;
            s_conn_handle     = BLE_HS_CONN_HANDLE_NONE;
            s_tx_val_handle   = 0;
            s_rx_val_handle   = 0;
            s_rx_cccd_handle  = 0;
            s_bat_val_handle  = 0;
            s_bat_cccd_handle = 0;
            s_peer_bat_pct    = -1;
            s_disc_done       = false;
            s_active_uuid[0]  = '\0';
            g3k_state_lock();
            g3k_state_get()->bt.peer_name[0] = '\0';
            g3k_state_get()->bt.peer_addr[0] = '\0';
            g3k_state_unlock();
            sync_bt_connected_state();
        }
        break;
    }

    case BLE_GAP_EVENT_NOTIFY_RX: {
        uint16_t ch = ev->notify_rx.conn_handle;
        uint16_t ah = ev->notify_rx.attr_handle;
        if (!ev->notify_rx.om) break;

        if (ch == s_hid_conn_handle) {
            if (ah == s_hid_ver_ntf_h && s_hid_ver_ntf_h != 0) {
                uint8_t buf[32];
                uint16_t len = OS_MBUF_PKTLEN(ev->notify_rx.om);
                if (len > sizeof(buf)) len = sizeof(buf);
                if (ble_hs_mbuf_to_flat(ev->notify_rx.om, buf, len, &len) == 0 && len > 0) {
                    size_t pos = 0;
                    for (uint16_t i = 0; i < len && pos + 3 < sizeof(s_hid_ver_raw_hex); i++) {
                        pos += (size_t)snprintf(s_hid_ver_raw_hex + pos, sizeof(s_hid_ver_raw_hex) - pos,
                                                "%02X", buf[i]);
                    }
                    if (len >= 15 && buf[0] == 0x0F && buf[1] == 0x02) {
                        uint32_t vc = ((uint32_t)buf[11] << 24) | ((uint32_t)buf[12] << 16) |
                                      ((uint32_t)buf[13] << 8)  | (uint32_t)buf[14];
                        s_hid_fw_ver = vc;
                        ESP_LOGI(TAG, "UR02 FW versionCode=%lu (0x%08lX) raw=%s",
                                 (unsigned long)vc, (unsigned long)vc, s_hid_ver_raw_hex);
                    } else {
                        ESP_LOGI(TAG, "UR02 ver notify len=%u raw=%s", (unsigned)len, s_hid_ver_raw_hex);
                    }
                }
                break;
            }
            if (ah == s_hid_bat_val_h && s_hid_bat_val_h != 0) {
                uint8_t val = 0;
                uint16_t len = 0;
                if (ble_hs_mbuf_to_flat(ev->notify_rx.om, &val, 1, &len) == 0 && len == 1 && val <= 100) {
                    s_hid_bat_pct = (int)val;
                    g3k_state_lock();
                    g3k_state_get()->bt.hid_battery = s_hid_bat_pct;
                    g3k_state_unlock();
                }
                break;
            }
            for (size_t i = 0; i < s_hid_rep_cnt; i++) {
                if (s_hid_reports[i].val_handle == ah) {
                    s_hid_got_notify = true;
                    uint8_t buf[32];
                    uint16_t len = OS_MBUF_PKTLEN(ev->notify_rx.om);
                    if (len > sizeof(buf)) len = sizeof(buf);
                    if (ble_hs_mbuf_to_flat(ev->notify_rx.om, buf, len, &len) == 0 && len > 0) {
                        hal_remote_on_hid_report(s_hid_reports[i].report_id, buf, len);
                    }
                    break;
                }
            }
        } else if (ch == s_conn_handle) {
            if (ah == s_rx_val_handle && s_rx_cb) {
                uint8_t buf[512];
                uint16_t len = OS_MBUF_PKTLEN(ev->notify_rx.om);
                if (len > sizeof(buf)) len = sizeof(buf);
                if (ble_hs_mbuf_to_flat(ev->notify_rx.om, buf, len, &len) == 0 && len > 0) {
                    s_rx_cb(buf, len, s_rx_ctx);
                }
            } else if (ah == s_bat_val_handle && s_bat_val_handle != 0) {
                uint8_t val = 0;
                uint16_t len = 0;
                if (ble_hs_mbuf_to_flat(ev->notify_rx.om, &val, 1, &len) == 0 && len == 1 && val <= 100) {
                    s_peer_bat_pct = (int)val;
                    ESP_LOGI(TAG, "BLE peer battery notify: %d%%", s_peer_bat_pct);
                }
            }
        }
        break;
    }

    default:
        break;
    }
    return 0;
}

static esp_err_t start_disc_now(void)
{
    cancel_bg_hid_connect();
    g3k_state_lock();
    s_dev_count = 0;
    g3k_state_get()->bt.scanning = true;
    g3k_state_unlock();

    struct ble_gap_disc_params params = {
        .itvl = 0x50,
        .window = 0x30,
        .filter_duplicates = 0,
        .passive = 0,
    };
    int rc = ble_gap_disc(s_own_addr_type, 10000, &params, gap_event_cb, NULL);
    ESP_LOGI(TAG, "ble_gap_disc(addr_type=%u) -> rc=%d", s_own_addr_type, rc);
    if (rc != 0) {
        g3k_state_lock();
        g3k_state_get()->bt.scanning = false;
        g3k_state_unlock();
        return ESP_FAIL;
    }
    return ESP_OK;
}

static esp_err_t connect_dev_now(const hal_bt_device_t *dev);
static esp_err_t connect_hid_now(const hal_bt_device_t *dev, bool is_bg);

static void ble_on_sync(void)
{
    int rc = ble_hs_id_infer_auto(0, &s_own_addr_type);
    s_synced = true;
    ESP_LOGI(TAG, "NimBLE host synced (infer rc=%d, addr_type=%u)", rc, s_own_addr_type);
    if (s_has_pend_conn) {
        s_has_pend_conn = false;
        s_pending_scan  = false;
        connect_dev_now(&s_pend_dev);
    } else if (s_has_pend_hid) {
        s_has_pend_hid = false;
        s_pending_scan = false;
        connect_hid_now(&s_pend_hid_dev, false);
    } else if (s_pending_scan) {
        s_pending_scan = false;
        start_disc_now();
    } else {
        signal_hid_reconnect(100);
    }
}

static void ble_on_reset(int reason)
{
    ESP_LOGW(TAG, "NimBLE host reset (reason=%d)", reason);
    s_synced = false;
}

static void ble_host_task(void *param)
{
    (void)param;
    nimble_port_run();
    nimble_port_freertos_deinit();
}

/* Background auto-reconnect task for bonded BLE HID remote (e.g. Ugoos UR02):
 * Keeps a continuous 25%-duty (60ms/15ms) initiate active so the remote's wake
 * advertising is caught immediately without blind gaps, while preserving C6 Wi-Fi. */
static void hid_reconnect_task(void *arg)
{
    (void)arg;
    while (1) {
        if (s_reconn_sem) {
            xSemaphoreTake(s_reconn_sem, pdMS_TO_TICKS(5000));
        } else {
            vTaskDelay(pdMS_TO_TICKS(1000));
        }
        uint32_t delay = s_hid_reconn_backoff_ms;
        s_hid_reconn_backoff_ms = 150;
        if (delay > 0) vTaskDelay(pdMS_TO_TICKS(delay));

        if (!s_nimble_started || !s_synced) continue;
        if (s_hid_conn_handle != BLE_HS_CONN_HANDLE_NONE) continue;
        if (s_conn_intent != CONN_INTENT_NONE || s_hid_connecting || s_connecting) continue;

        char mac[24] = "", name[40] = "";
        uint8_t atype = 0;
        bool scanning = false;
        g3k_state_lock();
        scanning = g3k_state_get()->bt.scanning;
        snprintf(mac, sizeof(mac), "%s", g3k_state_get()->settings.remote_ble_mac);
        atype = g3k_state_get()->settings.remote_ble_atype;
        snprintf(name, sizeof(name), "%s", g3k_state_get()->settings.remote_ble_name);
        g3k_state_unlock();

        if (scanning || !mac[0]) continue;

        hal_bt_device_t dev = {0};
        if (!parse_mac_str(mac, dev.addr)) continue;
        dev.addr_type = atype;
        dev.has_hid   = true;
        snprintf(dev.name, sizeof(dev.name), "%s", name[0] ? name : "UR02");
        if (connect_hid_now(&dev, true) != ESP_OK) {
            s_hid_reconn_backoff_ms = 1000;
        }
    }
}
#endif /* CONFIG_BT_NIMBLE_ENABLED */

esp_err_t hal_bt_init(void)
{
    hal_remote_init();

    g3k_state_lock();
    char rx_u[40], tx_u[40], rem_mac[24], rem_nm[40];
    snprintf(rx_u, sizeof(rx_u), "%s", g3k_state_get()->settings.serial_ble_rx);
    snprintf(tx_u, sizeof(tx_u), "%s", g3k_state_get()->settings.serial_ble_tx);
    snprintf(rem_mac, sizeof(rem_mac), "%s", g3k_state_get()->settings.remote_ble_mac);
    snprintf(rem_nm, sizeof(rem_nm), "%s", g3k_state_get()->settings.remote_ble_name);
    g3k_state_get()->bt.hid_battery = -1;
    if (rem_mac[0]) {
        snprintf(g3k_state_get()->bt.hid_addr, sizeof(g3k_state_get()->bt.hid_addr), "%s", rem_mac);
        snprintf(g3k_state_get()->bt.hid_name, sizeof(g3k_state_get()->bt.hid_name), "%s", rem_nm[0] ? rem_nm : "UR02");
    }
    g3k_state_unlock();

    if (rx_u[0] && tx_u[0]) {
        hal_bt_serial_set_uuids(rx_u, tx_u);
    }

#if CONFIG_BT_NIMBLE_ENABLED
    if (!s_reconn_sem) {
        s_reconn_sem = xSemaphoreCreateBinary();
    }
    if (!s_hid_post_tmr) {
        const esp_timer_create_args_t targs = {
            .callback = hid_post_connect_cb,
            .name     = "g3k_hid_post",
        };
        esp_timer_create(&targs, &s_hid_post_tmr);
    }
    if (!s_reconn_task_started) {
        s_reconn_task_started = true;
        xTaskCreate(hid_reconnect_task, "g3k_bt_hid", 4096, NULL, 3, NULL);
    }
    /* Auto-enable Bluetooth on boot if a BLE HID remote (e.g. UR02) is paired */
    if (rem_mac[0]) {
        ESP_LOGI(TAG, "Paired BLE remote %s (%s) found -> enabling BT for auto-reconnect",
                 rem_nm[0] ? rem_nm : "UR02", rem_mac);
        hal_bt_set_enabled(true);
    }
#endif

    ESP_LOGI(TAG, "Bluetooth HAL initialized");
    return ESP_OK;
}

bool hal_bt_is_enabled(void)
{
#if CONFIG_BT_NIMBLE_ENABLED
    return s_nimble_started && s_synced;
#else
    return false;
#endif
}

esp_err_t hal_bt_set_enabled(bool enable)
{
#if CONFIG_BT_NIMBLE_ENABLED
    if (enable && !s_nimble_started) {
#if CONFIG_ESP_HOSTED_ENABLE_BT_NIMBLE
        esp_hosted_connect_to_slave();
        if (!s_ctrl_inited) {
            esp_err_t cerr = esp_hosted_bt_controller_init();
            ESP_LOGI(TAG, "esp_hosted_bt_controller_init -> %s", esp_err_to_name(cerr));
            if (cerr == ESP_OK || cerr == ESP_ERR_INVALID_STATE) {
                s_ctrl_inited = true;
            } else {
                return cerr;
            }
        }
        if (!s_ctrl_enabled) {
            esp_err_t eerr = esp_hosted_bt_controller_enable();
            ESP_LOGI(TAG, "esp_hosted_bt_controller_enable -> %s", esp_err_to_name(eerr));
            if (eerr == ESP_OK || eerr == ESP_ERR_INVALID_STATE) {
                s_ctrl_enabled = true;
            } else {
                return eerr;
            }
        }
#endif
        esp_err_t err = nimble_port_init();
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "nimble_port_init failed (%s)", esp_err_to_name(err));
            return err;
        }
        ble_hs_cfg.reset_cb          = ble_on_reset;
        ble_hs_cfg.sync_cb           = ble_on_sync;
        ble_hs_cfg.store_status_cb   = ble_store_util_status_rr;
        ble_hs_cfg.sm_io_cap         = BLE_SM_IO_CAP_NO_IO;
        ble_hs_cfg.sm_bonding        = 1;
        ble_hs_cfg.sm_mitm           = 0;
        ble_hs_cfg.sm_sc             = 1;
        ble_hs_cfg.sm_our_key_dist   = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
        ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
        ble_store_config_init();
        ble_svc_gap_device_name_set("Gadget3000");
        nimble_port_freertos_init(ble_host_task);
        s_nimble_started = true;
    } else if (!enable && s_nimble_started) {
        s_pending_scan = false;
        hal_bt_scan_stop();
        hal_bt_hid_disconnect();
        hal_bt_disconnect();
        nimble_port_stop();
        nimble_port_deinit();
        s_nimble_started  = false;
        s_synced          = false;
        s_conn_handle     = BLE_HS_CONN_HANDLE_NONE;
        s_hid_conn_handle = BLE_HS_CONN_HANDLE_NONE;
        s_conn_intent     = CONN_INTENT_NONE;
        s_connecting      = false;
        s_hid_connecting  = false;
        s_hid_bg_conn     = false;
#if CONFIG_ESP_HOSTED_ENABLE_BT_NIMBLE
        if (s_ctrl_enabled) {
            esp_hosted_bt_controller_disable();
            s_ctrl_enabled = false;
        }
        if (s_ctrl_inited) {
            esp_hosted_bt_controller_deinit(false);
            s_ctrl_inited = false;
        }
#endif
    }
    g3k_state_lock();
    g3k_state_get()->bt.enabled = enable && s_nimble_started;
    if (!enable) {
        g3k_state_get()->bt.scanning      = false;
        g3k_state_get()->bt.connected     = false;
        g3k_state_get()->bt.hid_connected = false;
        g3k_state_get()->bt.hid_battery   = -1;
    }
    g3k_state_unlock();
    return ESP_OK;
#else
    (void)enable;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

esp_err_t hal_bt_scan_start(void)
{
#if CONFIG_BT_NIMBLE_ENABLED
    if (!s_nimble_started) return ESP_ERR_INVALID_STATE;
    if (!s_synced) {
        s_pending_scan = true;
        g3k_state_lock();
        g3k_state_get()->bt.scanning = true;
        g3k_state_unlock();
        ESP_LOGI(TAG, "BLE scan queued until NimBLE sync completes");
        return ESP_OK;
    }
    return start_disc_now();
#else
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

void hal_bt_scan_stop(void)
{
#if CONFIG_BT_NIMBLE_ENABLED
    s_pending_scan = false;
    if (s_nimble_started) {
        ble_gap_disc_cancel();
    }
    g3k_state_lock();
    g3k_state_get()->bt.scanning = false;
    g3k_state_unlock();
    signal_hid_reconnect(150);
#endif
}

static int cmp_bt_dev(const void *a, const void *b)
{
    const hal_bt_device_t *da = (const hal_bt_device_t *)a;
    const hal_bt_device_t *db = (const hal_bt_device_t *)b;
    int ta = (da->has_hid || da->has_nus) ? 2 : (da->name[0] ? 1 : 0);
    int tb = (db->has_hid || db->has_nus) ? 2 : (db->name[0] ? 1 : 0);
    if (tb != ta) return tb - ta;
    if (db->rssi != da->rssi) return (int)db->rssi - (int)da->rssi;
    return strcmp(da->name, db->name);
}

size_t hal_bt_get_devices(hal_bt_device_t *out, size_t max_count)
{
    g3k_state_lock();
    size_t n = s_dev_count < max_count ? s_dev_count : max_count;
    if (out && n > 0) memcpy(out, s_devices, n * sizeof(hal_bt_device_t));
    g3k_state_unlock();
    if (out && n > 1) qsort(out, n, sizeof(hal_bt_device_t), cmp_bt_dev);
    return n;
}

#if CONFIG_BT_NIMBLE_ENABLED
static esp_err_t connect_dev_now(const hal_bt_device_t *dev)
{
    if (!dev || !s_nimble_started || !s_synced) return ESP_ERR_INVALID_STATE;
    ble_gap_disc_cancel();
    cancel_bg_hid_connect();
    if (s_conn_handle != BLE_HS_CONN_HANDLE_NONE) {
        ble_gap_terminate(s_conn_handle, BLE_ERR_REM_USER_CONN_TERM);
    }

    ble_addr_t peer = { .type = dev->addr_type };
    memcpy(peer.val, dev->addr, 6);

    g3k_state_lock();
    snprintf(g3k_state_get()->bt.peer_name, sizeof(g3k_state_get()->bt.peer_name),
             "%s", dev->name[0] ? dev->name : "BLE Device");
    fmt_addr(dev->addr, g3k_state_get()->bt.peer_addr);
    g3k_state_unlock();

    s_conn_intent = CONN_INTENT_SERIAL;
    s_connecting  = true;
    int rc = ble_gap_connect(s_own_addr_type, &peer, 8000, NULL, gap_event_cb, NULL);
    ESP_LOGI(TAG, "ble_gap_connect(serial own=%u peer_type=%u) -> rc=%d",
             s_own_addr_type, peer.type, rc);
    if (rc != 0) {
        s_connecting  = false;
        s_conn_intent = CONN_INTENT_NONE;
        return ESP_FAIL;
    }
    return ESP_OK;
}

static esp_err_t connect_hid_now(const hal_bt_device_t *dev, bool is_bg)
{
    if (!dev || !s_nimble_started || !s_synced) return ESP_ERR_INVALID_STATE;
    if (!is_bg) {
        ble_gap_disc_cancel();
        cancel_bg_hid_connect();
        if (s_hid_conn_handle != BLE_HS_CONN_HANDLE_NONE) {
            ble_gap_terminate(s_hid_conn_handle, BLE_ERR_REM_USER_CONN_TERM);
        }
    }
    if (s_conn_intent != CONN_INTENT_NONE) return ESP_ERR_INVALID_STATE;

    ble_addr_t peer = { .type = dev->addr_type };
    memcpy(peer.val, dev->addr, 6);

    s_hid_cur_dev    = *dev;
    s_conn_intent    = CONN_INTENT_HID;
    s_hid_connecting = true;
    s_hid_bg_conn    = is_bg;

    int32_t dur_ms = is_bg ? BLE_HS_FOREVER : 10000;
    const struct ble_gap_conn_params *cparams = is_bg ? &k_hid_bg_conn_params : &k_hid_fg_conn_params;
    int rc = ble_gap_connect(s_own_addr_type, &peer, dur_ms, cparams, gap_event_cb, NULL);
    if (!is_bg) {
        ESP_LOGI(TAG, "ble_gap_connect(HID own=%u peer_type=%u name='%s') -> rc=%d",
                 s_own_addr_type, peer.type, dev->name, rc);
    } else if (rc == 0) {
        ESP_LOGI(TAG, "BLE HID bg reconnect armed (60ms/15ms 25%% duty, fast 7.5ms init)");
    }
    if (rc != 0) {
        s_hid_connecting = false;
        s_hid_bg_conn    = false;
        s_conn_intent    = CONN_INTENT_NONE;
        return ESP_FAIL;
    }
    return ESP_OK;
}
#endif

esp_err_t hal_bt_hid_connect(const hal_bt_device_t *dev)
{
#if CONFIG_BT_NIMBLE_ENABLED
    if (!dev) return ESP_ERR_INVALID_ARG;
    if (!s_nimble_started) {
        esp_err_t err = hal_bt_set_enabled(true);
        if (err != ESP_OK) return err;
    }
    if (!s_synced) {
        s_pend_hid_dev   = *dev;
        s_has_pend_hid   = true;
        s_hid_connecting = true;
        ESP_LOGI(TAG, "BLE HID connect queued until NimBLE sync completes");
        return ESP_OK;
    }
    return connect_hid_now(dev, false);
#else
    (void)dev;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

esp_err_t hal_bt_hid_connect_addr(const char *mac_str, uint8_t addr_type, const char *name)
{
#if CONFIG_BT_NIMBLE_ENABLED
    hal_bt_device_t dev = {0};
    if (!parse_mac_str(mac_str, dev.addr)) return ESP_ERR_INVALID_ARG;
    dev.addr_type = addr_type;
    dev.has_hid   = true;
    if (name && name[0]) {
        snprintf(dev.name, sizeof(dev.name), "%.*s", (int)sizeof(dev.name) - 1, name);
    }
    return hal_bt_hid_connect(&dev);
#else
    (void)mac_str; (void)addr_type; (void)name;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

esp_err_t hal_bt_hid_disconnect(void)
{
#if CONFIG_BT_NIMBLE_ENABLED
    s_has_pend_hid   = false;
    s_hid_connecting = false;
    s_hid_bg_conn    = false;
    if (s_conn_intent == CONN_INTENT_HID) {
        ble_gap_conn_cancel();
        s_conn_intent = CONN_INTENT_NONE;
    }
    if (s_hid_conn_handle != BLE_HS_CONN_HANDLE_NONE) {
        ble_gap_terminate(s_hid_conn_handle, BLE_ERR_REM_USER_CONN_TERM);
    }
#endif
    return ESP_OK;
}

esp_err_t hal_bt_hid_unpair(void)
{
#if CONFIG_BT_NIMBLE_ENABLED
    char mac[24] = "";
    uint8_t atype = 0;
    g3k_state_lock();
    snprintf(mac, sizeof(mac), "%s", g3k_state_get()->settings.remote_ble_mac);
    atype = g3k_state_get()->settings.remote_ble_atype;
    g3k_state_get()->settings.remote_ble_mac[0]  = '\0';
    g3k_state_get()->settings.remote_ble_name[0] = '\0';
    g3k_state_get()->settings.remote_ble_atype   = 0;
    g3k_state_get()->settings.remote_hid_rep_cnt = 0;
    g3k_state_get()->settings.remote_hid_bat_val_h = 0;
    g3k_state_get()->settings.remote_hid_bat_cccd_h = 0;
    memset(g3k_state_get()->settings.remote_hid_reps, 0, sizeof(g3k_state_get()->settings.remote_hid_reps));
    s_hid_used_cache = false;
    s_hid_rep_cnt    = 0;
    g3k_state_get()->bt.hid_name[0]              = '\0';
    g3k_state_get()->bt.hid_addr[0]              = '\0';
    g3k_state_get()->bt.hid_battery              = -1;
    g3k_state_unlock();
    g3k_state_save_settings();

    hal_bt_hid_disconnect();

    if (s_nimble_started && mac[0]) {
        ble_addr_t peer = { .type = atype };
        if (parse_mac_str(mac, peer.val)) {
            ble_store_util_delete_peer(&peer);
        }
    }
#endif
    return ESP_OK;
}

bool hal_bt_hid_is_connected(void)
{
#if CONFIG_BT_NIMBLE_ENABLED
    return s_hid_conn_handle != BLE_HS_CONN_HANDLE_NONE;
#else
    return false;
#endif
}

int hal_bt_hid_battery(void)
{
#if CONFIG_BT_NIMBLE_ENABLED
    return (s_hid_conn_handle != BLE_HS_CONN_HANDLE_NONE) ? s_hid_bat_pct : -1;
#else
    return -1;
#endif
}

uint32_t hal_bt_hid_fw_version(void)
{
#if CONFIG_BT_NIMBLE_ENABLED
    return s_hid_fw_ver;
#else
    return 0;
#endif
}

const char *hal_bt_hid_ver_raw(void)
{
#if CONFIG_BT_NIMBLE_ENABLED
    return s_hid_ver_raw_hex;
#else
    return "";
#endif
}

void hal_bt_hid_requery_ver(void)
{
#if CONFIG_BT_NIMBLE_ENABLED
    if (s_hid_conn_handle == BLE_HS_CONN_HANDLE_NONE) return;
    if (s_hid_ver_wr_h != 0 && s_hid_ver_cccd_h != 0) {
        uint8_t cmd[2] = { 0x0F, 0x02 };
        int rc = ble_gattc_write_no_rsp_flat(s_hid_conn_handle, s_hid_ver_wr_h, cmd, sizeof(cmd));
        ESP_LOGI(TAG, "UR02 requery (no_rsp 0x%04X <- 0F 02) rc=%d", s_hid_ver_wr_h, rc);
    } else if (s_hid_ver_svc_start != 0) {
        hid_start_ver_query(s_hid_conn_handle);
    }
#endif
}

esp_err_t hal_bt_connect(const hal_bt_device_t *dev)
{
#if CONFIG_BT_NIMBLE_ENABLED
    if (!dev) return ESP_ERR_INVALID_ARG;
    if (dev->has_hid || name_looks_like_hid_remote(dev->name)) {
        return hal_bt_hid_connect(dev);
    }
    if (!s_nimble_started) {
        esp_err_t err = hal_bt_set_enabled(true);
        if (err != ESP_OK) return err;
    }
    if (!s_synced) {
        s_pend_dev      = *dev;
        s_has_pend_conn = true;
        s_connecting    = true;
        ESP_LOGI(TAG, "BLE connect queued until NimBLE sync completes");
        return ESP_OK;
    }
    return connect_dev_now(dev);
#else
    (void)dev;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

esp_err_t hal_bt_connect_addr(const char *mac_str, uint8_t addr_type, const char *name)
{
#if CONFIG_BT_NIMBLE_ENABLED
    hal_bt_device_t dev = {0};
    if (!parse_mac_str(mac_str, dev.addr)) return ESP_ERR_INVALID_ARG;
    dev.addr_type = addr_type;
    if (name && name[0]) {
        snprintf(dev.name, sizeof(dev.name), "%.*s", (int)sizeof(dev.name) - 1, name);
    }
    return hal_bt_connect(&dev);
#else
    (void)mac_str; (void)addr_type; (void)name;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

esp_err_t hal_bt_disconnect(void)
{
#if CONFIG_BT_NIMBLE_ENABLED
    s_has_pend_conn = false;
    s_connecting    = false;
    if (s_conn_intent == CONN_INTENT_SERIAL) {
        ble_gap_conn_cancel();
        s_conn_intent = CONN_INTENT_NONE;
    }
    if (s_conn_handle != BLE_HS_CONN_HANDLE_NONE) {
        ble_gap_terminate(s_conn_handle, BLE_ERR_REM_USER_CONN_TERM);
    }
#endif
    return ESP_OK;
}

esp_err_t hal_bt_serial_set_uuids(const char *rx_uuid, const char *tx_uuid)
{
#if CONFIG_BT_NIMBLE_ENABLED
    ble_uuid_any_t rx_u, tx_u;
    if (!parse_ble_uuid(rx_uuid, &rx_u) || !parse_ble_uuid(tx_uuid, &tx_u)) {
        ESP_LOGW(TAG, "Invalid BLE serial UUID(s): rx='%s' tx='%s'",
                 rx_uuid ? rx_uuid : "", tx_uuid ? tx_uuid : "");
        return ESP_ERR_INVALID_ARG;
    }
    s_cfg_rx_uuid = rx_u;
    s_cfg_tx_uuid = tx_u;
    ESP_LOGI(TAG, "BLE serial UUIDs set: RX='%s' TX='%s'", rx_uuid, tx_uuid);
    return ESP_OK;
#else
    (void)rx_uuid; (void)tx_uuid;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

esp_err_t hal_bt_serial_send(const uint8_t *data, size_t len)
{
#if CONFIG_BT_NIMBLE_ENABLED
    if (!data || len == 0) return ESP_ERR_INVALID_ARG;
    if (s_conn_handle == BLE_HS_CONN_HANDLE_NONE || s_tx_val_handle == 0) {
        return ESP_ERR_INVALID_STATE;
    }
    uint16_t mtu = ble_att_mtu(s_conn_handle);
    size_t max_chunk = (mtu > 23) ? (size_t)(mtu - 3) : 20;
    if (max_chunk > 244) max_chunk = 244;

    bool use_no_rsp = (s_tx_props & BLE_GATT_CHR_PROP_WRITE_NO_RSP) != 0;
    size_t off = 0;
    while (off < len) {
        size_t chunk = len - off;
        if (chunk > max_chunk) chunk = max_chunk;
        int rc = use_no_rsp
                 ? ble_gattc_write_no_rsp_flat(s_conn_handle, s_tx_val_handle, data + off, (uint16_t)chunk)
                 : ble_gattc_write_flat(s_conn_handle, s_tx_val_handle, data + off, (uint16_t)chunk, NULL, NULL);
        if (rc != 0) return ESP_FAIL;
        off += chunk;
    }
    return ESP_OK;
#else
    (void)data; (void)len;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

void hal_bt_serial_set_rx_cb(hal_bt_rx_cb_t cb, void *ctx)
{
    s_rx_cb = cb;
    s_rx_ctx = ctx;
}

bool hal_bt_serial_is_ready(void)
{
#if CONFIG_BT_NIMBLE_ENABLED
    return s_conn_handle != BLE_HS_CONN_HANDLE_NONE && s_disc_done && s_tx_val_handle != 0;
#else
    return false;
#endif
}

bool hal_bt_is_connecting(void)
{
#if CONFIG_BT_NIMBLE_ENABLED
    if (s_connecting || s_has_pend_conn) return true;
    return s_conn_handle != BLE_HS_CONN_HANDLE_NONE && !s_disc_done;
#else
    return false;
#endif
}

const char *hal_bt_serial_active_uuid(void)
{
#if CONFIG_BT_NIMBLE_ENABLED
    return s_active_uuid;
#else
    return "";
#endif
}

int hal_bt_peer_battery(void)
{
#if CONFIG_BT_NIMBLE_ENABLED
    return (s_conn_handle != BLE_HS_CONN_HANDLE_NONE) ? s_peer_bat_pct : -1;
#else
    return -1;
#endif
}
