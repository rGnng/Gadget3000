#include "hal/hal_bt.h"
#include "core/sys_state.h"

#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include <stdio.h>
#include <ctype.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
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
#endif

static const char *TAG = "hal_bt";

static hal_bt_device_t s_devices[HAL_BT_MAX_DEVICES];
static size_t s_dev_count = 0;
static hal_bt_rx_cb_t s_rx_cb = NULL;
static void *s_rx_ctx = NULL;

#if CONFIG_BT_NIMBLE_ENABLED
#define MAX_DISC_SVCS 20

typedef struct {
    uint16_t start_h;
    uint16_t end_h;
} disc_svc_range_t;

static bool     s_nimble_started = false;
static bool     s_synced         = false;
static bool     s_pending_scan   = false;
static bool     s_has_pend_conn  = false;
static hal_bt_device_t s_pend_dev;
static bool     s_connecting     = false;
static bool     s_ctrl_inited    = false;
static bool     s_ctrl_enabled   = false;
static uint8_t  s_own_addr_type  = BLE_OWN_ADDR_PUBLIC;
static uint16_t s_conn_handle    = BLE_HS_CONN_HANDLE_NONE;

/* Discovered handles for active BLE serial link */
static uint16_t s_tx_val_handle  = 0; /* Write to peripheral (-w) */
static uint8_t  s_tx_props       = 0;
static uint16_t s_rx_val_handle  = 0; /* Notify from peripheral (-r) */
static uint16_t s_rx_end_handle  = 0;
static uint8_t  s_rx_props       = 0;
static uint16_t s_rx_cccd_handle = 0;

/* Standard BLE Battery Service (0x180F -> 0x2A19) */
static uint16_t s_bat_val_handle  = 0;
static uint16_t s_bat_end_handle  = 0;
static uint16_t s_bat_cccd_handle = 0;
static volatile int s_peer_bat_pct = -1;

/* Fallback handles (if configured UUID isn't present on peer) */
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

/* Sequential GATT discovery queue (never overlap NimBLE GATTC procedures) */
static disc_svc_range_t s_svcs[MAX_DISC_SVCS];
static size_t s_svc_cnt = 0;
static size_t s_svc_idx = 0;

/* Configured target UUIDs (default: HM-10 / transparent BLE UART 0xFFE1) */
static ble_uuid_any_t s_cfg_rx_uuid = { .u16 = BLE_UUID16_INIT(0xFFE1) };
static ble_uuid_any_t s_cfg_tx_uuid = { .u16 = BLE_UUID16_INIT(0xFFE1) };

/* Standard BLE UART UUIDs */
static const ble_uuid16_t  s_hm10_svc_uuid  = BLE_UUID16_INIT(0xFFE0);
static const ble_uuid16_t  s_hm10_chr_uuid  = BLE_UUID16_INIT(0xFFE1);
static const ble_uuid16_t  s_bt580_svc_uuid = BLE_UUID16_INIT(0xFFF0);
static const ble_uuid16_t  s_bt580_chr_uuid = BLE_UUID16_INIT(0xFFF6);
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

    /* Extract raw hex digits (ignoring dashes) */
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
        /* Normalize Bluetooth SIG Base UUID 0000XXXX-0000-1000-8000-00805f9b34fb -> 16-bit */
        static const uint8_t k_bt_base[12] = {
            0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0x80, 0x5f, 0x9b, 0x34, 0xfb
        };
        if (bytes[0] == 0x00 && bytes[1] == 0x00 && memcmp(bytes + 4, k_bt_base, 12) == 0) {
            out->u16.u.type = BLE_UUID_TYPE_16;
            out->u16.value  = (uint16_t)((bytes[2] << 8) | bytes[3]);
            return true;
        }
        /* Full custom 128-bit UUID: NimBLE stores bytes in little-endian order */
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
        ESP_LOGI(TAG, "Subscribed to BLE battery notifications (CCCD=0x%04X)", s_bat_cccd_handle);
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

    /* Descriptor discovery complete (EDONE or ATT error) -> now safe to write CCCD sequentially */
    if (s_rx_cccd_handle != 0) {
        uint8_t sub_val[2] = { 0x01, 0x00 }; /* Notify */
        if (!(s_rx_props & BLE_GATT_CHR_PROP_NOTIFY) &&
            (s_rx_props & BLE_GATT_CHR_PROP_INDICATE)) {
            sub_val[0] = 0x02; /* Indicate */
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
    /* Fallback 1: auto-detected FFE1 / FFF6 / Nordic NUS */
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
    /* Fallback 2: first non-SIG custom writable/notifiable characteristic */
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

        /* Exact match against configured TX/RX UUIDs (note: FFE1/FFF6 matches BOTH!) */
        if (ble_uuid_cmp(&chr->uuid.u, &s_cfg_tx_uuid.u) == 0) {
            s_tx_val_handle = chr->val_handle;
            s_tx_props      = chr->properties;
            fmt_short_ble_uuid(&chr->uuid.u, s_active_uuid);
            ESP_LOGI(TAG, "  -> Matched configured BLE TX handle=0x%04X (%s)", s_tx_val_handle, s_active_uuid);
        }
        if (ble_uuid_cmp(&chr->uuid.u, &s_cfg_rx_uuid.u) == 0) {
            s_rx_val_handle = chr->val_handle;
            s_rx_end_handle = end_h;
            s_rx_props      = chr->properties;
            if (!s_active_uuid[0]) fmt_short_ble_uuid(&chr->uuid.u, s_active_uuid);
            ESP_LOGI(TAG, "  -> Matched configured BLE RX handle=0x%04X", s_rx_val_handle);
        }

        /* Fallback 1: HM-10 (0xFFE1), IRXON BT580 (0xFFF6) & Nordic NUS */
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

        /* Standard Battery Level characteristic (0x2A19) */
        uint16_t u16 = ble_uuid_u16(&chr->uuid.u);
        if (u16 == 0x2A19) {
            s_bat_val_handle = chr->val_handle;
            s_bat_end_handle = end_h;
            ESP_LOGI(TAG, "  -> Found Battery Level handle=0x%04X", s_bat_val_handle);
        }

        /* Fallback 2: generic vendor characteristic (exclude standard 0x2A00..0x2AFF SIG chars) */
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
        /* Advance on EDONE or any ATT error so discovery never stalls on an empty service */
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

static int gap_event_cb(struct ble_gap_event *ev, void *arg)
{
    (void)arg;
    switch (ev->type) {
    case BLE_GAP_EVENT_DISC: {
        struct ble_hs_adv_fields fields = {0};
        ble_hs_adv_parse_fields(&fields, ev->disc.data, ev->disc.length_data);

        bool adv_has_name = (fields.name && fields.name_len > 0);
        bool adv_has_uart = false;
        for (int u = 0; u < fields.num_uuids16; u++) {
            if (ble_uuid_cmp(&fields.uuids16[u].u, &s_hm10_svc_uuid.u) == 0 ||
                ble_uuid_cmp(&fields.uuids16[u].u, &s_bt580_svc_uuid.u) == 0) {
                adv_has_uart = true;
            }
        }
        for (int u = 0; u < fields.num_uuids128; u++) {
            if (ble_uuid_cmp(&fields.uuids128[u].u, &s_nus_svc_uuid.u) == 0) {
                adv_has_uart = true;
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
            } else if (adv_has_name || adv_has_uart) {
                /* Evict weakest unnamed non-UART device so named/UART devices like BT580 are never dropped */
                int worst = -1;
                for (size_t i = 0; i < s_dev_count; i++) {
                    if (!s_devices[i].has_nus && !s_devices[i].name[0]) {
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
                size_t n = fields.name_len < 39 ? fields.name_len : 39;
                memcpy(s_devices[idx].name, fields.name, n);
                s_devices[idx].name[n] = '\0';
            }
            if (adv_has_uart) {
                s_devices[idx].has_nus = true;
            }
        }
        g3k_state_unlock();
        break;
    }
    case BLE_GAP_EVENT_DISC_COMPLETE:
        g3k_state_lock();
        g3k_state_get()->bt.scanning = false;
        g3k_state_unlock();
        break;

    case BLE_GAP_EVENT_CONNECT:
        ESP_LOGI(TAG, "BLE_GAP_EVENT_CONNECT status=%d handle=%u",
                 ev->connect.status, (unsigned)ev->connect.conn_handle);
        s_connecting = false;
        if (ev->connect.status == 0) {
            s_conn_handle    = ev->connect.conn_handle;
            s_tx_val_handle  = 0;
            s_tx_props       = 0;
            s_rx_val_handle  = 0;
            s_rx_end_handle  = 0;
            s_rx_props       = 0;
            s_rx_cccd_handle = 0;
            s_bat_val_handle  = 0;
            s_bat_end_handle  = 0;
            s_bat_cccd_handle = 0;
            s_peer_bat_pct    = -1;
            s_fb_tx_handle   = 0;
            s_fb_rx_handle   = 0;
            s_gen_tx_handle  = 0;
            s_gen_rx_handle  = 0;
            s_disc_done      = false;
            s_active_uuid[0] = '\0';
            s_fb_uuid[0]     = '\0';
            s_gen_uuid[0]    = '\0';
            s_svc_cnt        = 0;
            s_svc_idx        = 0;
            g3k_state_lock();
            g3k_state_get()->bt.connected = true;
            g3k_state_unlock();
            /* Strictly sequential ATT pipeline: MTU exchange -> Service Discovery -> Chrs -> CCCD */
            int rc = ble_gattc_exchange_mtu(s_conn_handle, on_mtu_exchange, NULL);
            if (rc != 0) {
                ESP_LOGW(TAG, "ble_gattc_exchange_mtu rc=%d -> falling back to direct service discovery", rc);
                ble_gattc_disc_all_svcs(s_conn_handle, on_all_svc_disc, NULL);
            }
        } else {
            s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
            g3k_state_lock();
            g3k_state_get()->bt.connected = false;
            g3k_state_unlock();
        }
        break;

    case BLE_GAP_EVENT_DISCONNECT:
        ESP_LOGI(TAG, "BLE_GAP_EVENT_DISCONNECT reason=%d", ev->disconnect.reason);
        s_connecting     = false;
        s_conn_handle    = BLE_HS_CONN_HANDLE_NONE;
        s_tx_val_handle  = 0;
        s_rx_val_handle  = 0;
        s_rx_cccd_handle = 0;
        s_bat_val_handle  = 0;
        s_bat_cccd_handle = 0;
        s_peer_bat_pct    = -1;
        s_disc_done      = false;
        s_active_uuid[0] = '\0';
        g3k_state_lock();
        g3k_state_get()->bt.connected = false;
        g3k_state_get()->bt.peer_name[0] = '\0';
        g3k_state_get()->bt.peer_addr[0] = '\0';
        g3k_state_unlock();
        break;

    case BLE_GAP_EVENT_NOTIFY_RX:
        if (ev->notify_rx.attr_handle == s_rx_val_handle && s_rx_cb && ev->notify_rx.om) {
            uint8_t buf[512];
            uint16_t len = OS_MBUF_PKTLEN(ev->notify_rx.om);
            if (len > sizeof(buf)) len = sizeof(buf);
            if (ble_hs_mbuf_to_flat(ev->notify_rx.om, buf, len, &len) == 0 && len > 0) {
                s_rx_cb(buf, len, s_rx_ctx);
            }
        } else if (ev->notify_rx.attr_handle == s_bat_val_handle && s_bat_val_handle != 0 && ev->notify_rx.om) {
            uint8_t val = 0;
            uint16_t len = 0;
            if (ble_hs_mbuf_to_flat(ev->notify_rx.om, &val, 1, &len) == 0 && len == 1 && val <= 100) {
                s_peer_bat_pct = (int)val;
                ESP_LOGI(TAG, "BLE peer battery notify: %d%%", s_peer_bat_pct);
            }
        }
        break;

    default:
        break;
    }
    return 0;
}

static esp_err_t start_disc_now(void)
{
    g3k_state_lock();
    s_dev_count = 0;
    g3k_state_get()->bt.scanning = true;
    g3k_state_unlock();

    struct ble_gap_disc_params params = {
        .itvl = 0x50,
        .window = 0x30,
        .filter_duplicates = 0, /* Keep both ADV_IND (UUIDs) and SCAN_RSP (device name e.g. BT580) */
        .passive = 0,           /* Active scan to request SCAN_RSP */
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

static void ble_on_sync(void)
{
    int rc = ble_hs_id_infer_auto(0, &s_own_addr_type);
    s_synced = true;
    ESP_LOGI(TAG, "NimBLE host synced (infer rc=%d, addr_type=%u)", rc, s_own_addr_type);
    if (s_has_pend_conn) {
        s_has_pend_conn = false;
        s_pending_scan  = false;
        connect_dev_now(&s_pend_dev);
    } else if (s_pending_scan) {
        s_pending_scan = false;
        start_disc_now();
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
#endif /* CONFIG_BT_NIMBLE_ENABLED */

esp_err_t hal_bt_init(void)
{
    g3k_state_lock();
    char rx_u[40], tx_u[40];
    snprintf(rx_u, sizeof(rx_u), "%s", g3k_state_get()->settings.serial_ble_rx);
    snprintf(tx_u, sizeof(tx_u), "%s", g3k_state_get()->settings.serial_ble_tx);
    g3k_state_unlock();
    if (rx_u[0] && tx_u[0]) {
        hal_bt_serial_set_uuids(rx_u, tx_u);
    }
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
        ble_hs_cfg.reset_cb = ble_on_reset;
        ble_hs_cfg.sync_cb  = ble_on_sync;
        ble_svc_gap_device_name_set("Gadget3000");
        nimble_port_freertos_init(ble_host_task);
        s_nimble_started = true;
    } else if (!enable && s_nimble_started) {
        s_pending_scan = false;
        hal_bt_scan_stop();
        hal_bt_disconnect();
        nimble_port_stop();
        nimble_port_deinit();
        s_nimble_started = false;
        s_synced = false;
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
        g3k_state_get()->bt.scanning = false;
        g3k_state_get()->bt.connected = false;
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
#endif
}

static int cmp_bt_dev(const void *a, const void *b)
{
    const hal_bt_device_t *da = (const hal_bt_device_t *)a;
    const hal_bt_device_t *db = (const hal_bt_device_t *)b;
    int ta = da->has_nus ? 2 : (da->name[0] ? 1 : 0);
    int tb = db->has_nus ? 2 : (db->name[0] ? 1 : 0);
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

static esp_err_t connect_dev_now(const hal_bt_device_t *dev)
{
    if (!dev || !s_nimble_started || !s_synced) return ESP_ERR_INVALID_STATE;
    ble_gap_disc_cancel();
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

    s_connecting = true;
    int rc = ble_gap_connect(s_own_addr_type, &peer, 8000, NULL, gap_event_cb, NULL);
    ESP_LOGI(TAG, "ble_gap_connect(own=%u peer_type=%u) -> rc=%d",
             s_own_addr_type, peer.type, rc);
    if (rc != 0) {
        s_connecting = false;
        return ESP_FAIL;
    }
    return ESP_OK;
}

esp_err_t hal_bt_connect(const hal_bt_device_t *dev)
{
#if CONFIG_BT_NIMBLE_ENABLED
    if (!dev) return ESP_ERR_INVALID_ARG;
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
    if (s_conn_handle != BLE_HS_CONN_HANDLE_NONE) {
        ble_gap_terminate(s_conn_handle, BLE_ERR_REM_USER_CONN_TERM);
    } else {
        ble_gap_conn_cancel();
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
    /* Also true while connected at GAP level and GATT discovery is still running */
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
