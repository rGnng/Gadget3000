#include "hal/tusb_usbnet_host.h"
#include "hal/hal_wifi.h"
#include "core/iphone_usbmux.h"
#include "core/sys_state.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/queue.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "tusb.h"

static const char *TAG = "tusb_usbnet";

/* USB Class/Vendor Constants */
#define USB_VID_APPLE             0x05AC

/* Apple Mobile Device (usbmux) & Ethernet (ipheth) */
#define IPH_MUX_CLASS             0xFF
#define IPH_MUX_SUBCLASS          0xFE
#define IPH_MUX_PROTO             0x02

#define IPH_ETH_CLASS             0xFF
#define IPH_ETH_SUBCLASS          0xFD
#define IPH_ETH_PROTO             0x01
#define IPH_ETH_ALT_ACTIVE        1
#define IPH_ETH_IP_ALIGN          2
#define IPH_ETH_CMD_GET_MACADDR   0x00
#define IPH_ETH_CMD_CARRIER_CHECK 0x45
#define IPH_ETH_CARRIER_ON        0x04

/* USB CDC-ECM */
#define CDC_CLASS_COMM            0x02
#define CDC_SUBCLASS_ECM          0x06
#define CDC_CLASS_DATA            0x0A
#define CDC_DESC_CS_INTERFACE     0x24
#define CDC_CS_SUBTYPE_ETHERNET   0x0F
#define CDC_REQ_SET_ETH_PKT_FILT  0x43
#define CDC_NOTIF_NETWORK_CONN    0x00

/* Buffer & Queue Sizes */
#define USBNET_ETH_MAX_FRAME      1518
#define USBNET_ETH_RX_BUF_SZ      2048
#define USBNET_ETH_TX_BUF_SZ      2048
#define USBNET_MUX_XFER_SZ        4096
#define USBNET_CTRL_BUF_SZ        256
#define USBNET_MUX_RX_QUEUE_LEN   16
#define USBNET_TX_QUEUE_LEN       16

typedef struct {
    uint8_t *data;
    uint16_t len;
} usbnet_pkt_t;

typedef struct {
    esp_netif_driver_base_t base;
} usbnet_netif_driver_t;

typedef struct {
    /* Device attachment & identity */
    bool     present;
    uint32_t generation;
    uint8_t  daddr;
    uint16_t vid;
    uint16_t pid;
    g3k_usb_net_kind_t kind;

    /* Apple usbmux interface */
    bool                 has_mux;
    uint8_t              mux_itf;
    tusb_desc_endpoint_t mux_ep_in;
    tusb_desc_endpoint_t mux_ep_out;
    bool                 mux_eps_open;

    /* Ethernet interface (ipheth OR CDC-ECM) */
    bool                 has_eth;
    uint8_t              eth_ctrl_itf;
    uint8_t              eth_data_itf;
    uint8_t              eth_data_alt;
    uint8_t              ecm_mac_str_idx;
    bool                 has_int_in;
    tusb_desc_endpoint_t int_ep_in;
    tusb_desc_endpoint_t eth_ep_in;
    tusb_desc_endpoint_t eth_ep_out;
    bool                 eth_eps_open;

    /* Runtime state */
    bool     configured;
    bool     carrier_up;
    bool     eth_rx_armed;
    bool     mux_rx_armed;
    bool     eth_tx_busy;
    bool     mux_tx_busy;
    bool     paired;
    bool     usbmux_ready;
    bool     reconn_req;
    uint8_t  mac[6];
    char     udid[48];
    uint32_t rx_pkts;
    uint32_t tx_pkts;
    uint32_t rx_errs;
    uint32_t tx_errs;
} usbnet_state_t;

static usbnet_state_t s_un;

/* 64-byte cache-line aligned internal SRAM buffers for ESP32-P4 DWC2 DMA */
typedef struct {
    TUH_EPBUF_DEF(eth_rx, USBNET_ETH_RX_BUF_SZ);
    TUH_EPBUF_DEF(eth_tx, USBNET_ETH_TX_BUF_SZ);
    TUH_EPBUF_DEF(mux_rx, USBNET_MUX_XFER_SZ);
    TUH_EPBUF_DEF(mux_tx, USBNET_MUX_XFER_SZ);
    TUH_EPBUF_DEF(ctrl,   USBNET_CTRL_BUF_SZ);
    TUH_EPBUF_DEF(int_in, 64);
} usbnet_epbuf_t;

CFG_TUH_MEM_SECTION static usbnet_epbuf_t s_epbuf;

/* FreeRTOS sync primitives */
static TaskHandle_t      s_worker_task = NULL;
static SemaphoreHandle_t s_ctrl_mtx    = NULL;
static SemaphoreHandle_t s_ctrl_sem    = NULL;
static volatile bool     s_ctrl_ok     = false;
static volatile uint32_t s_ctrl_len    = 0;

static SemaphoreHandle_t s_eth_tx_sem  = NULL;
static SemaphoreHandle_t s_eth_tx_mtx  = NULL;
static volatile bool     s_eth_tx_ok   = false;
static volatile uint16_t s_eth_tx_len  = 0;

static SemaphoreHandle_t s_mux_tx_sem  = NULL;
static SemaphoreHandle_t s_mux_tx_mtx  = NULL;
static volatile bool     s_mux_tx_ok   = false;
static volatile uint16_t s_mux_tx_len  = 0;

static QueueHandle_t     s_mux_rx_q    = NULL;

/* esp_netif state */
static esp_netif_t          *s_netif       = NULL;
static usbnet_netif_driver_t s_netif_drv   = {0};
static bool                  s_netif_up    = false;
static bool                  s_events_reg  = false;

static inline uint16_t rd_le16(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline uint32_t rd_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int hex_val(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool parse_mac_hex12(const char *s, uint8_t mac[6])
{
    if (!s || strlen(s) < 12) return false;
    for (int i = 0; i < 6; i++) {
        int hi = hex_val((unsigned char)s[i * 2]);
        int lo = hex_val((unsigned char)s[i * 2 + 1]);
        if (hi < 0 || lo < 0) return false;
        mac[i] = (uint8_t)((hi << 4) | lo);
    }
    return true;
}

static void state_update_phase(g3k_usb_net_phase_t phase, bool paired, const char *msg)
{
    g3k_state_lock();
    g3k_usb_net_state_t *u = &g3k_state_get()->usb_net;
    u->attached = s_un.present;
    u->kind     = s_un.present ? s_un.kind : G3K_USB_NET_NONE;
    u->phase    = phase;
    u->paired   = paired;
    if (msg) snprintf(u->status_msg, sizeof(u->status_msg), "%s", msg);
    if (s_un.udid[0]) snprintf(u->udid, sizeof(u->udid), "%s", s_un.udid);
    if (s_un.mac[0] || s_un.mac[1] || s_un.mac[2] || s_un.mac[3] || s_un.mac[4] || s_un.mac[5]) {
        snprintf(u->mac_str, sizeof(u->mac_str), "%02X:%02X:%02X:%02X:%02X:%02X",
                 s_un.mac[0], s_un.mac[1], s_un.mac[2], s_un.mac[3], s_un.mac[4], s_un.mac[5]);
    }
    g3k_state_unlock();
}

static void state_clear_all(void)
{
    g3k_state_lock();
    memset(&g3k_state_get()->usb_net, 0, sizeof(g3k_usb_net_state_t));
    g3k_state_unlock();
}

/* ==================== Multi-Configuration Selector Callback ==================== */
/* Overrides TinyUSB weak callback to select iPhone's (usbmux + ipheth) config or
 * prefer CDC-ECM over RNDIS on multi-config USB Ethernet dongles. */
bool tuh_enum_descriptor_configuration_cb(uint8_t daddr, uint8_t cfg_index,
                                          const tusb_desc_configuration_t *desc_cfg)
{
    tusb_desc_device_t dd = {0};
    if (!tuh_descriptor_get_device_local(daddr, &dd)) {
        return true;
    }

    uint16_t vid = tu_le16toh(dd.idVendor);
    uint8_t  num_cfgs = dd.bNumConfigurations ? dd.bNumConfigurations : 1;
    bool     is_last  = ((uint8_t)(cfg_index + 1) >= num_cfgs);

    if (num_cfgs <= 1) return true;

    const uint8_t *p = tu_desc_next(desc_cfg);
    const uint8_t *end = ((const uint8_t *)desc_cfg) + tu_le16toh(desc_cfg->wTotalLength);

    bool has_mux   = false;
    bool has_iph   = false;
    bool has_ecm   = false;
    bool has_rndis = false;

    while (p < end && tu_desc_len(p) >= 2) {
        if (tu_desc_type(p) == TUSB_DESC_INTERFACE && tu_desc_len(p) >= sizeof(tusb_desc_interface_t)) {
            const tusb_desc_interface_t *itf = (const tusb_desc_interface_t *)p;
            if (itf->bInterfaceClass == IPH_MUX_CLASS &&
                itf->bInterfaceSubClass == IPH_MUX_SUBCLASS &&
                itf->bInterfaceProtocol == IPH_MUX_PROTO) {
                has_mux = true;
            } else if (itf->bInterfaceClass == IPH_ETH_CLASS &&
                       itf->bInterfaceSubClass == IPH_ETH_SUBCLASS &&
                       itf->bInterfaceProtocol == IPH_ETH_PROTO) {
                has_iph = true;
            } else if (itf->bInterfaceClass == CDC_CLASS_COMM &&
                       itf->bInterfaceSubClass == CDC_SUBCLASS_ECM) {
                has_ecm = true;
            } else if ((itf->bInterfaceClass == 0xE0 && itf->bInterfaceSubClass == 0x01 && itf->bInterfaceProtocol == 0x03) ||
                       (itf->bInterfaceClass == 0x02 && itf->bInterfaceSubClass == 0x02 && itf->bInterfaceProtocol == 0xFF)) {
                has_rndis = true;
            }
        }
        p = tu_desc_next(p);
    }

    if (vid == USB_VID_APPLE) {
        ESP_LOGI(TAG, "Apple VID=0x%04X PID=0x%04X cfg[%u/%u] val=%u: mux=%d ipheth=%d ecm=%d",
                 (unsigned)vid, (unsigned)tu_le16toh(dd.idProduct),
                 (unsigned)cfg_index, (unsigned)num_cfgs,
                 (unsigned)desc_cfg->bConfigurationValue,
                 (int)has_mux, (int)has_iph, (int)has_ecm);
        if (has_mux && has_iph) return true;
        if (is_last) return true;
        return false;
    }

    /* Non-Apple multi-config device: prefer CDC-ECM over RNDIS */
    if (has_ecm) {
        ESP_LOGI(TAG, "Selecting CDC-ECM cfg[%u] val=%u for VID=0x%04X PID=0x%04X",
                 (unsigned)cfg_index, (unsigned)desc_cfg->bConfigurationValue,
                 (unsigned)vid, (unsigned)tu_le16toh(dd.idProduct));
        return true;
    }
    if (has_rndis && !is_last) {
        ESP_LOGI(TAG, "Skipping RNDIS cfg[%u] for VID=0x%04X PID=0x%04X to probe CDC-ECM",
                 (unsigned)cfg_index, (unsigned)vid, (unsigned)tu_le16toh(dd.idProduct));
        return false;
    }
    return true;
}

/* ==================== Synchronous Control Transfer Helper (Runs on tuh_task) ==================== */
typedef struct {
    uint8_t daddr;
    tusb_control_request_t req;
    bool    has_data;
} ctrl_defer_req_t;

static ctrl_defer_req_t s_ctrl_req;

static void ctrl_xfer_cb(tuh_xfer_t *xfer)
{
    s_ctrl_ok  = (xfer->result == XFER_RESULT_SUCCESS);
    s_ctrl_len = xfer->actual_len;
    if (s_ctrl_sem) xSemaphoreGive(s_ctrl_sem);
}

static void ctrl_xfer_defer(void *arg)
{
    (void)arg;
    if (!s_un.present || s_un.daddr != s_ctrl_req.daddr) {
        s_ctrl_ok = false;
        s_ctrl_len = 0;
        if (s_ctrl_sem) xSemaphoreGive(s_ctrl_sem);
        return;
    }
    tuh_xfer_t xfer = {
        .daddr       = s_ctrl_req.daddr,
        .ep_addr     = 0,
        .setup       = &s_ctrl_req.req,
        .buffer      = s_ctrl_req.has_data ? s_epbuf.ctrl : NULL,
        .complete_cb = ctrl_xfer_cb,
        .user_data   = 0,
    };
    if (!tuh_control_xfer(&xfer)) {
        s_ctrl_ok = false;
        s_ctrl_len = 0;
        if (s_ctrl_sem) xSemaphoreGive(s_ctrl_sem);
    }
}

static int usbnet_ctrl_sync(uint8_t daddr, uint8_t bmReqType, uint8_t bReq,
                            uint16_t wVal, uint16_t wIdx,
                            uint8_t *buf, uint16_t len, uint32_t timeout_ms)
{
    if (!s_ctrl_mtx || !s_ctrl_sem) return -1;
    if (len > USBNET_CTRL_BUF_SZ) len = USBNET_CTRL_BUF_SZ;

    xSemaphoreTake(s_ctrl_mtx, portMAX_DELAY);
    while (xSemaphoreTake(s_ctrl_sem, 0) == pdTRUE) {}

    s_ctrl_req.daddr = daddr;
    s_ctrl_req.req.bmRequestType = bmReqType;
    s_ctrl_req.req.bRequest      = bReq;
    s_ctrl_req.req.wValue        = tu_htole16(wVal);
    s_ctrl_req.req.wIndex        = tu_htole16(wIdx);
    s_ctrl_req.req.wLength       = tu_htole16(len);
    s_ctrl_req.has_data          = (len > 0);

    bool is_out = ((bmReqType & 0x80u) == 0);
    if (len > 0 && is_out && buf) {
        memcpy(s_epbuf.ctrl, buf, len);
    }
    s_ctrl_ok  = false;
    s_ctrl_len = 0;

    usbh_defer_func(ctrl_xfer_defer, NULL, false);

    int ret = -1;
    if (xSemaphoreTake(s_ctrl_sem, pdMS_TO_TICKS(timeout_ms)) == pdTRUE && s_ctrl_ok) {
        uint32_t got = s_ctrl_len;
        if (!is_out && buf && got > 0) {
            if (got > len) got = len;
            memcpy(buf, s_epbuf.ctrl, got);
        }
        ret = (int)got;
    }
    xSemaphoreGive(s_ctrl_mtx);
    return ret;
}

static bool usbnet_get_string_ascii(uint8_t daddr, uint8_t str_idx, char *out, size_t out_sz)
{
    if (!out || out_sz < 2 || str_idx == 0) return false;
    out[0] = '\0';
    uint8_t raw[128] = {0};
    int r = usbnet_ctrl_sync(daddr, 0x80, TUSB_REQ_GET_DESCRIPTOR,
                             (uint16_t)((TUSB_DESC_STRING << 8) | str_idx), 0x0409,
                             raw, sizeof(raw), 1500);
    if (r < 4 || raw[1] != TUSB_DESC_STRING) return false;
    uint8_t blen = raw[0];
    if ((int)blen > r) blen = (uint8_t)r;
    size_t pos = 0;
    for (size_t i = 2; i + 1 < blen && pos + 1 < out_sz; i += 2) {
        uint16_t ch = (uint16_t)raw[i] | ((uint16_t)raw[i + 1] << 8);
        if (ch == 0) break;
        out[pos++] = (ch >= 0x20 && ch < 0x7F) ? (char)ch : '?';
    }
    out[pos] = '\0';
    return pos > 0;
}

/* ==================== Ethernet RX / TX & esp_netif Glue ==================== */
static void eth_arm_rx_defer(void *arg)
{
    (void)arg;
    if (!s_un.present || !s_un.has_eth || !s_un.eth_eps_open || s_un.eth_rx_armed) return;
    /* Always submit a multiple of HS Bulk MPS (512B); short packet ends frame immediately */
    if (usbh_edpt_xfer(s_un.daddr, s_un.eth_ep_in.bEndpointAddress, s_epbuf.eth_rx, USBNET_ETH_RX_BUF_SZ)) {
        s_un.eth_rx_armed = true;
    }
}

static void mux_arm_rx_defer(void *arg)
{
    (void)arg;
    if (!s_un.present || !s_un.has_mux || !s_un.mux_eps_open || s_un.mux_rx_armed) return;
    if (usbh_edpt_xfer(s_un.daddr, s_un.mux_ep_in.bEndpointAddress, s_epbuf.mux_rx, USBNET_MUX_XFER_SZ)) {
        s_un.mux_rx_armed = true;
    }
}

static void eth_deliver_frame(const uint8_t *frame, size_t len)
{
    if (!s_netif || !s_netif_up || !frame || len < 14 || len > USBNET_ETH_MAX_FRAME) return;
    uint8_t *copy = malloc(len);
    if (!copy) {
        s_un.rx_errs++;
        return;
    }
    memcpy(copy, frame, len);
    if (esp_netif_receive(s_netif, copy, len, NULL) == ESP_OK) {
        s_un.rx_pkts++;
    } else {
        free(copy);
        s_un.rx_errs++;
    }
}

static void eth_handle_ipheth_rx(const uint8_t *buf, uint32_t len)
{
    if (len == 0) return;
    /* Drop iOS 4-byte control frames starting with 0x00 0x01 */
    if (len == 4 && buf[0] == 0x00 && buf[1] == 0x01) return;

    /* Check if device unexpectedly sent NCMH/NCM0 encapsulation */
    if (len >= 24 && rd_le32(buf) == 0x484D434Eu) { /* "NCMH" */
        uint16_t ndp_off = rd_le16(buf + 10);
        if (ndp_off + 12 <= len && rd_le32(buf + ndp_off) == 0x304D434Eu) { /* "NCM0" */
            uint16_t ndp_len = rd_le16(buf + ndp_off + 4);
            size_t pos = (size_t)ndp_off + 8;
            size_t lim = (size_t)ndp_off + ndp_len;
            if (lim > len) lim = len;
            while (pos + 4 <= lim) {
                uint16_t dg_idx = rd_le16(buf + pos);
                uint16_t dg_len = rd_le16(buf + pos + 2);
                pos += 4;
                if (dg_idx == 0 && dg_len == 0) break;
                if (dg_idx < len && dg_len >= 14 && (uint32_t)dg_idx + dg_len <= len) {
                    eth_deliver_frame(buf + dg_idx, dg_len);
                }
            }
            return;
        }
    }

    /* Legacy ipheth framing: 2-byte IPHETH_IP_ALIGN prefix followed by raw Ethernet II frame */
    if (len <= IPH_ETH_IP_ALIGN + 14) return;
    eth_deliver_frame(buf + IPH_ETH_IP_ALIGN, len - IPH_ETH_IP_ALIGN);
}

static void eth_tx_defer(void *arg)
{
    (void)arg;
    if (!s_un.present || !s_un.has_eth || !s_un.eth_eps_open || !s_un.carrier_up) {
        s_eth_tx_ok = false;
        if (s_eth_tx_sem) xSemaphoreGive(s_eth_tx_sem);
        return;
    }
    s_un.eth_tx_busy = true;
    if (!usbh_edpt_xfer(s_un.daddr, s_un.eth_ep_out.bEndpointAddress, s_epbuf.eth_tx, s_eth_tx_len)) {
        s_un.eth_tx_busy = false;
        s_eth_tx_ok = false;
        if (s_eth_tx_sem) xSemaphoreGive(s_eth_tx_sem);
    }
}

static esp_err_t usbnet_netif_transmit(void *h, void *buffer, size_t len)
{
    (void)h;
    if (!s_un.present || !s_un.has_eth || !s_un.carrier_up || !buffer || len == 0 || len > USBNET_ETH_TX_BUF_SZ) {
        return ESP_FAIL;
    }
    if (xSemaphoreTake(s_eth_tx_mtx, pdMS_TO_TICKS(200)) != pdTRUE) {
        s_un.tx_errs++;
        return ESP_ERR_TIMEOUT;
    }
    while (xSemaphoreTake(s_eth_tx_sem, 0) == pdTRUE) {}

    memcpy(s_epbuf.eth_tx, buffer, len);
    s_eth_tx_len = (uint16_t)len;
    s_eth_tx_ok  = false;
    usbh_defer_func(eth_tx_defer, NULL, false);

    bool ok = (xSemaphoreTake(s_eth_tx_sem, pdMS_TO_TICKS(500)) == pdTRUE) && s_eth_tx_ok;

    /* For CDC-ECM, send ZLP when frame length is an exact multiple of Bulk OUT wMaxPacketSize */
    uint16_t mps = tu_edpt_packet_size(&s_un.eth_ep_out);
    if (ok && mps > 0 && (len % mps) == 0) {
        s_eth_tx_len = 0;
        s_eth_tx_ok  = false;
        usbh_defer_func(eth_tx_defer, NULL, false);
        ok = (xSemaphoreTake(s_eth_tx_sem, pdMS_TO_TICKS(200)) == pdTRUE) && s_eth_tx_ok;
    }

    xSemaphoreGive(s_eth_tx_mtx);

    if (ok) {
        s_un.tx_pkts++;
        return ESP_OK;
    }
    s_un.tx_errs++;
    return ESP_FAIL;
}

static void usbnet_netif_free_rx(void *h, void *buffer)
{
    (void)h;
    free(buffer);
}

static esp_err_t usbnet_netif_post_attach(esp_netif_t *esp_netif, void *args)
{
    usbnet_netif_driver_t *drv = (usbnet_netif_driver_t *)args;
    drv->base.netif = esp_netif;
    const esp_netif_driver_ifconfig_t cfg = {
        .handle                 = drv,
        .transmit               = usbnet_netif_transmit,
        .driver_free_rx_buffer  = usbnet_netif_free_rx,
    };
    return esp_netif_set_driver_config(esp_netif, &cfg);
}

static void usbnet_ip_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base != IP_EVENT) return;

    if (id == IP_EVENT_ETH_GOT_IP) {
        ip_event_got_ip_t *ev = (ip_event_got_ip_t *)data;
        if (!ev || ev->esp_netif != s_netif) return;

        esp_netif_dns_info_t d1 = {0};
        esp_netif_get_dns_info(s_netif, ESP_NETIF_DNS_MAIN, &d1);

        g3k_state_lock();
        g3k_usb_net_state_t *u = &g3k_state_get()->usb_net;
        u->attached  = true;
        u->carrier   = true;
        u->connected = true;
        u->phase     = G3K_USB_NET_ST_CONNECTED;
        snprintf(u->status_msg, sizeof(u->status_msg), "%s",
                 s_un.kind == G3K_USB_NET_IPHONE ? "Connected (iPhone)" : "Connected (ECM)");
        snprintf(u->ip_str, sizeof(u->ip_str), IPSTR, IP2STR(&ev->ip_info.ip));
        snprintf(u->gw_str, sizeof(u->gw_str), IPSTR, IP2STR(&ev->ip_info.gw));
        snprintf(u->mask_str, sizeof(u->mask_str), IPSTR, IP2STR(&ev->ip_info.netmask));
        if (d1.ip.u_addr.ip4.addr != 0) {
            snprintf(u->dns_str, sizeof(u->dns_str), IPSTR, IP2STR(&d1.ip.u_addr.ip4));
        } else {
            snprintf(u->dns_str, sizeof(u->dns_str), "%s", u->gw_str);
        }
        g3k_state_unlock();

        /* Highest route priority + disconnect Wi-Fi to save power */
        esp_netif_set_default_netif(s_netif);
        hal_wifi_set_usb_override(true);
        hal_wifi_sync_ntp();

        ESP_LOGI(TAG, "USB Network GOT IP: %s gw=%s (Wi-Fi paused for power saving)",
                 g3k_state_get()->usb_net.ip_str, g3k_state_get()->usb_net.gw_str);
    } else if (id == IP_EVENT_ETH_LOST_IP) {
        g3k_state_lock();
        g3k_usb_net_state_t *u = &g3k_state_get()->usb_net;
        u->connected   = false;
        u->ip_str[0]   = '\0';
        u->gw_str[0]   = '\0';
        u->mask_str[0] = '\0';
        u->dns_str[0]  = '\0';
        if (s_un.present) {
            u->phase = s_un.carrier_up ? G3K_USB_NET_ST_DHCP : G3K_USB_NET_ST_WAIT_HOTSPOT;
            snprintf(u->status_msg, sizeof(u->status_msg), "%s",
                     s_un.carrier_up ? "Obtaining IP..." : "No Carrier");
        }
        g3k_state_unlock();

        /* Restore Wi-Fi when USB IP is lost */
        hal_wifi_set_usb_override(false);
        ESP_LOGI(TAG, "USB Network LOST IP (Wi-Fi restored)");
    }
}

static esp_err_t usbnet_ensure_netif(void)
{
    if (s_netif) return ESP_OK;

    esp_err_t err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) return err;
    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) return err;

    if (!s_events_reg) {
        ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_GOT_IP, &usbnet_ip_event_handler, NULL));
        ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_LOST_IP, &usbnet_ip_event_handler, NULL));
        s_events_reg = true;
    }

    esp_netif_inherent_config_t base_cfg = ESP_NETIF_INHERENT_DEFAULT_ETH();
    base_cfg.if_key     = "USB_NET";
    base_cfg.if_desc    = "usb";
    base_cfg.route_prio = 200; /* Higher than Wi-Fi STA (100) */

    esp_netif_config_t cfg = {
        .base   = &base_cfg,
        .driver = NULL,
        .stack  = ESP_NETIF_NETSTACK_DEFAULT_ETH,
    };

    s_netif = esp_netif_new(&cfg);
    if (!s_netif) return ESP_ERR_NO_MEM;

    s_netif_drv.base.post_attach = usbnet_netif_post_attach;
    err = esp_netif_attach(s_netif, &s_netif_drv);
    if (err != ESP_OK) {
        esp_netif_destroy(s_netif);
        s_netif = NULL;
        return err;
    }

    char host[32];
    g3k_state_lock();
    snprintf(host, sizeof(host), "%s",
             g3k_state_get()->settings.hostname[0] ? g3k_state_get()->settings.hostname : "GADGET3000");
    g3k_state_unlock();
    esp_netif_set_hostname(s_netif, host);
    return ESP_OK;
}

static void usbnet_netif_link_up(void)
{
    if (usbnet_ensure_netif() != ESP_OK) return;

    /* Ensure non-zero locally administered MAC if device didn't provide one */
    if ((s_un.mac[0] | s_un.mac[1] | s_un.mac[2] | s_un.mac[3] | s_un.mac[4] | s_un.mac[5]) == 0) {
        s_un.mac[0] = 0x02; s_un.mac[1] = 0x30; s_un.mac[2] = 0x00;
        s_un.mac[3] = 0x10; s_un.mac[4] = 0x20; s_un.mac[5] = 0x30;
    }
    esp_netif_set_mac(s_netif, s_un.mac);

    if (!s_netif_up) {
        esp_netif_action_start(s_netif, NULL, 0, NULL);
        s_netif_up = true;
    }
    s_un.carrier_up = true;

    g3k_state_lock();
    g3k_usb_net_state_t *u = &g3k_state_get()->usb_net;
    u->carrier = true;
    if (!u->connected) {
        u->phase = G3K_USB_NET_ST_DHCP;
        snprintf(u->status_msg, sizeof(u->status_msg), "Obtaining IP...");
    }
    snprintf(u->mac_str, sizeof(u->mac_str), "%02X:%02X:%02X:%02X:%02X:%02X",
             s_un.mac[0], s_un.mac[1], s_un.mac[2], s_un.mac[3], s_un.mac[4], s_un.mac[5]);
    g3k_state_unlock();

    esp_netif_action_connected(s_netif, NULL, 0, NULL);
    usbh_defer_func(eth_arm_rx_defer, NULL, false);
}

static void usbnet_netif_link_down(bool full_stop)
{
    s_un.carrier_up = false;
    if (s_netif && s_netif_up) {
        esp_netif_action_disconnected(s_netif, NULL, 0, NULL);
        if (full_stop) {
            esp_netif_action_stop(s_netif, NULL, 0, NULL);
            s_netif_up = false;
        }
    }
    hal_wifi_set_usb_override(false);
}

/* ==================== usbmux I/O Bridge for iphone_usbmux.c ==================== */
static void mux_flush_rx_queue(void)
{
    if (!s_mux_rx_q) return;
    usbnet_pkt_t pkt;
    while (xQueueReceive(s_mux_rx_q, &pkt, 0) == pdTRUE) {
        free(pkt.data);
    }
}

static void mux_tx_defer(void *arg)
{
    (void)arg;
    if (!s_un.present || !s_un.has_mux || !s_un.mux_eps_open) {
        s_mux_tx_ok = false;
        if (s_mux_tx_sem) xSemaphoreGive(s_mux_tx_sem);
        return;
    }
    s_un.mux_tx_busy = true;
    if (!usbh_edpt_xfer(s_un.daddr, s_un.mux_ep_out.bEndpointAddress, s_epbuf.mux_tx, s_mux_tx_len)) {
        s_un.mux_tx_busy = false;
        s_mux_tx_ok = false;
        if (s_mux_tx_sem) xSemaphoreGive(s_mux_tx_sem);
    }
}

static bool mux_io_is_alive(uint32_t gen)
{
    return s_un.present && s_un.generation == gen && s_un.has_mux && s_un.mux_eps_open;
}

static int mux_io_send(uint32_t gen, const uint8_t *data, size_t len, uint32_t timeout_ms)
{
    if (!mux_io_is_alive(gen) || !data || len == 0 || len > USBNET_MUX_XFER_SZ) return -1;
    if (xSemaphoreTake(s_mux_tx_mtx, pdMS_TO_TICKS(timeout_ms)) != pdTRUE) return -1;
    while (xSemaphoreTake(s_mux_tx_sem, 0) == pdTRUE) {}

    memcpy(s_epbuf.mux_tx, data, len);
    s_mux_tx_len = (uint16_t)len;
    s_mux_tx_ok  = false;
    usbh_defer_func(mux_tx_defer, NULL, false);

    bool ok = (xSemaphoreTake(s_mux_tx_sem, pdMS_TO_TICKS(timeout_ms)) == pdTRUE) && s_mux_tx_ok;
    uint16_t mps = tu_edpt_packet_size(&s_un.mux_ep_out);
    if (ok && mps > 0 && (len % mps) == 0) {
        s_mux_tx_len = 0;
        s_mux_tx_ok  = false;
        usbh_defer_func(mux_tx_defer, NULL, false);
        ok = (xSemaphoreTake(s_mux_tx_sem, pdMS_TO_TICKS(200)) == pdTRUE) && s_mux_tx_ok;
    }
    xSemaphoreGive(s_mux_tx_mtx);
    return ok ? (int)len : -1;
}

static int mux_io_recv(uint32_t gen, uint8_t *out, size_t max_len, uint32_t timeout_ms)
{
    if (!mux_io_is_alive(gen) || !out || max_len == 0) return -1;
    usbh_defer_func(mux_arm_rx_defer, NULL, false);

    int64_t deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000LL;
    while (mux_io_is_alive(gen)) {
        int64_t rem_us = deadline - esp_timer_get_time();
        if (rem_us <= 0) return 0; /* timeout */
        uint32_t wait_ms = (uint32_t)(rem_us / 1000LL);
        if (wait_ms > 200) wait_ms = 200;
        if (wait_ms == 0) wait_ms = 1;

        usbnet_pkt_t pkt = {0};
        if (xQueueReceive(s_mux_rx_q, &pkt, pdMS_TO_TICKS(wait_ms)) == pdTRUE) {
            size_t n = pkt.len < max_len ? pkt.len : max_len;
            if (pkt.data) {
                memcpy(out, pkt.data, n);
                free(pkt.data);
            }
            return (int)n;
        }
    }
    return -1;
}

static void mux_io_on_status(uint32_t gen, int phase, bool paired, const char *msg)
{
    if (s_un.generation != gen || !s_un.present) return;
    s_un.paired = paired;
    state_update_phase((g3k_usb_net_phase_t)phase, paired, msg);
}

/* ==================== Worker Task (iPhone usbmux + Carrier Poll / CDC-ECM) ==================== */
static void run_iphone_session(uint32_t gen)
{
    uint8_t daddr = s_un.daddr;
    tusb_desc_device_t dd = {0};
    if (tuh_descriptor_get_device_local(daddr, &dd) && dd.iSerialNumber != 0) {
        if (usbnet_get_string_ascii(daddr, dd.iSerialNumber, s_un.udid, sizeof(s_un.udid))) {
            ESP_LOGI(TAG, "iPhone UDID: %s", s_un.udid);
        }
    }
    if (!s_un.udid[0]) {
        snprintf(s_un.udid, sizeof(s_un.udid), "APPLE_%04X_%04X", (unsigned)s_un.vid, (unsigned)s_un.pid);
    }

    s_un.paired = iphone_usbmux_has_pair_record(s_un.udid);
    state_update_phase(G3K_USB_NET_ST_DETECTED, s_un.paired,
                       s_un.paired ? "Connecting iPhone..." : "Pairing iPhone...");

    /* If ipheth interface is not present in selected config, request Apple mode switch (0x52, wIndex=0x02) */
    if (!s_un.has_eth) {
        ESP_LOGW(TAG, "iPhone has no ipheth interface yet — requesting Apple USB mode switch (0x52)");
        usbnet_ctrl_sync(daddr, 0x40, 0x52, 0x00, 0x02, NULL, 0, 1000);
    }

    /* Fetch iPhone USB Ethernet MAC address */
    if (s_un.has_eth) {
        uint8_t mac_buf[64] = {0};
        int mr = usbnet_ctrl_sync(daddr, 0xC0, IPH_ETH_CMD_GET_MACADDR, 0x00, 0x02, mac_buf, sizeof(mac_buf), 2000);
        if (mr >= 6) {
            memcpy(s_un.mac, mac_buf, 6);
            ESP_LOGI(TAG, "iPhone ipheth MAC: %02X:%02X:%02X:%02X:%02X:%02X",
                     s_un.mac[0], s_un.mac[1], s_un.mac[2], s_un.mac[3], s_un.mac[4], s_un.mac[5]);
        } else {
            ESP_LOGW(TAG, "ipheth GET_MACADDR returned %d (will retry after pairing)", mr);
        }
    }

    /* Run usbmux v2 + lockdownd pairing/TLS session */
    if (s_un.has_mux && s_un.mux_eps_open) {
        mux_flush_rx_queue();
        usbh_defer_func(mux_arm_rx_defer, NULL, false);

        const iphone_usbmux_io_t io = {
            .is_alive  = mux_io_is_alive,
            .usb_send  = mux_io_send,
            .usb_recv  = mux_io_recv,
            .on_status = mux_io_on_status,
        };

        while (s_un.present && s_un.generation == gen) {
            esp_err_t perr = iphone_usbmux_run_session(gen, s_un.udid, &io);
            if (perr == ESP_OK) {
                s_un.usbmux_ready = true;
                s_un.paired = true;
                break;
            }
            if (!s_un.present || s_un.generation != gen) return;
            ESP_LOGW(TAG, "usbmux session returned %s — retrying in 2s", esp_err_to_name(perr));
            vTaskDelay(pdMS_TO_TICKS(2000));
        }
    }

    if (!s_un.present || s_un.generation != gen) return;

    if (!s_un.has_eth) {
        state_update_phase(G3K_USB_NET_ST_ERROR, s_un.paired, "No ipheth interface");
        return;
    }

    /* Re-fetch MAC if initial attempt failed before pairing */
    if ((s_un.mac[0] | s_un.mac[1] | s_un.mac[2] | s_un.mac[3] | s_un.mac[4] | s_un.mac[5]) == 0) {
        uint8_t mac_buf[64] = {0};
        int mr = usbnet_ctrl_sync(daddr, 0xC0, IPH_ETH_CMD_GET_MACADDR, 0x00, 0x02, mac_buf, sizeof(mac_buf), 2000);
        if (mr >= 6) memcpy(s_un.mac, mac_buf, 6);
    }

    /* Arm Bulk IN RX so iPhone sees host active and confirms pairing */
    usbh_defer_func(eth_arm_rx_defer, NULL, false);
    state_update_phase(G3K_USB_NET_ST_WAIT_HOTSPOT, s_un.paired, "Waiting for Hotspot...");

    /* Poll ipheth CARRIER_CHECK every 1s */
    while (s_un.present && s_un.generation == gen) {
        if (s_un.reconn_req) {
            s_un.reconn_req = false;
            usbnet_netif_link_down(false);
            return; /* worker outer loop will re-run session */
        }

        uint8_t cbuf[64] = {0};
        int cr = usbnet_ctrl_sync(daddr, 0xC0, IPH_ETH_CMD_CARRIER_CHECK, 0x00, 0x02, cbuf, sizeof(cbuf), 1500);
        bool up = (cr == 1 && cbuf[0] == IPH_ETH_CARRIER_ON) ||
                  (cr >= 2 && cbuf[1] == IPH_ETH_CARRIER_ON);

        if (up && !s_un.carrier_up) {
            ESP_LOGI(TAG, "iPhone Hotspot carrier UP");
            usbnet_netif_link_up();
        } else if (!up && s_un.carrier_up) {
            ESP_LOGW(TAG, "iPhone Hotspot carrier DOWN (cr=%d, b0=0x%02X, b1=0x%02X)",
                     cr, (unsigned)cbuf[0], (unsigned)cbuf[1]);
            usbnet_netif_link_down(false);
            state_update_phase(G3K_USB_NET_ST_WAIT_HOTSPOT, s_un.paired, "Waiting for Hotspot...");
        }

        /* Ensure RX stays armed */
        if (!s_un.eth_rx_armed) {
            usbh_defer_func(eth_arm_rx_defer, NULL, false);
        }

        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

static void run_ecm_session(uint32_t gen)
{
    uint8_t daddr = s_un.daddr;
    state_update_phase(G3K_USB_NET_ST_DETECTED, false, "Init USB ECM...");

    /* Read MAC address from CDC-ECM iMACAddress string descriptor */
    if (s_un.ecm_mac_str_idx != 0) {
        char mstr[32] = {0};
        if (usbnet_get_string_ascii(daddr, s_un.ecm_mac_str_idx, mstr, sizeof(mstr))) {
            if (parse_mac_hex12(mstr, s_un.mac)) {
                ESP_LOGI(TAG, "CDC-ECM MAC: %02X:%02X:%02X:%02X:%02X:%02X",
                         s_un.mac[0], s_un.mac[1], s_un.mac[2], s_un.mac[3], s_un.mac[4], s_un.mac[5]);
            }
        }
    }

    /* Send SET_ETHERNET_PACKET_FILTER: directed (0x04) | broadcast (0x08) | all multicast (0x02) = 0x000E */
    int r = usbnet_ctrl_sync(daddr, 0x21, CDC_REQ_SET_ETH_PKT_FILT, 0x000E, s_un.eth_ctrl_itf, NULL, 0, 1500);
    ESP_LOGI(TAG, "CDC-ECM SET_ETHERNET_PACKET_FILTER ret=%d", r);

    /* Bring up Ethernet link immediately (interrupt IN notifications can also toggle carrier) */
    usbnet_netif_link_up();

    while (s_un.present && s_un.generation == gen) {
        if (s_un.reconn_req) {
            s_un.reconn_req = false;
            usbnet_netif_link_down(false);
            vTaskDelay(pdMS_TO_TICKS(300));
            usbnet_netif_link_up();
        }
        if (!s_un.eth_rx_armed) {
            usbh_defer_func(eth_arm_rx_defer, NULL, false);
        }
        vTaskDelay(pdMS_TO_TICKS(500));
    }
}

static void usbnet_worker_task(void *arg)
{
    (void)arg;
    while (1) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(500));
        if (!s_un.present || !s_un.configured) continue;

        uint32_t gen = s_un.generation;
        if (s_un.kind == G3K_USB_NET_IPHONE) {
            run_iphone_session(gen);
        } else if (s_un.kind == G3K_USB_NET_ECM) {
            run_ecm_session(gen);
        }
    }
}

/* ==================== TinyUSB Host Class Driver Callbacks ==================== */
static bool usbnet_init(void)
{
    memset(&s_un, 0, sizeof(s_un));
    if (!s_ctrl_mtx)   s_ctrl_mtx   = xSemaphoreCreateMutex();
    if (!s_ctrl_sem)   s_ctrl_sem   = xSemaphoreCreateBinary();
    if (!s_eth_tx_mtx) s_eth_tx_mtx = xSemaphoreCreateMutex();
    if (!s_eth_tx_sem) s_eth_tx_sem = xSemaphoreCreateBinary();
    if (!s_mux_tx_mtx) s_mux_tx_mtx = xSemaphoreCreateMutex();
    if (!s_mux_tx_sem) s_mux_tx_sem = xSemaphoreCreateBinary();
    if (!s_mux_rx_q)   s_mux_rx_q   = xQueueCreate(USBNET_MUX_RX_QUEUE_LEN, sizeof(usbnet_pkt_t));

    if (!s_worker_task) {
        if (xTaskCreatePinnedToCoreWithCaps(usbnet_worker_task, "g3k_usbnet", 16384, NULL, 5,
                                            &s_worker_task, 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdTRUE) {
            xTaskCreate(usbnet_worker_task, "g3k_usbnet", 12288, NULL, 5, &s_worker_task);
        }
    }
    return true;
}

static bool usbnet_deinit(void)
{
    return true;
}

static uint16_t usbnet_open(uint8_t rhport, uint8_t daddr,
                            tusb_desc_interface_t const *itf_desc, uint16_t max_len)
{
    (void)rhport;
    tusb_desc_device_t dd = {0};
    tuh_descriptor_get_device_local(daddr, &dd);
    uint16_t vid = tu_le16toh(dd.idVendor);
    uint16_t pid = tu_le16toh(dd.idProduct);

    bool is_apple_mux = (vid == USB_VID_APPLE &&
                         itf_desc->bInterfaceClass == IPH_MUX_CLASS &&
                         itf_desc->bInterfaceSubClass == IPH_MUX_SUBCLASS &&
                         itf_desc->bInterfaceProtocol == IPH_MUX_PROTO);
    bool is_apple_eth = (vid == USB_VID_APPLE &&
                         itf_desc->bInterfaceClass == IPH_ETH_CLASS &&
                         itf_desc->bInterfaceSubClass == IPH_ETH_SUBCLASS &&
                         itf_desc->bInterfaceProtocol == IPH_ETH_PROTO);
    bool is_cdc_ecm   = (itf_desc->bInterfaceClass == CDC_CLASS_COMM &&
                         itf_desc->bInterfaceSubClass == CDC_SUBCLASS_ECM);

    if (!is_apple_mux && !is_apple_eth && !is_cdc_ecm) {
        return 0;
    }

    /* Single active USB network device slot */
    if (s_un.present && s_un.daddr != daddr) {
        ESP_LOGW(TAG, "USB network already attached on daddr=%u; ignoring daddr=%u",
                 (unsigned)s_un.daddr, (unsigned)daddr);
        return 0;
    }

    if (!s_un.present) {
        uint32_t next_gen = s_un.generation + 1;
        memset(&s_un, 0, sizeof(s_un));
        s_un.present    = true;
        s_un.generation = next_gen;
        s_un.daddr      = daddr;
        s_un.vid        = vid;
        s_un.pid        = pid;
        s_un.kind       = is_cdc_ecm ? G3K_USB_NET_ECM : G3K_USB_NET_IPHONE;
    }

    const uint8_t *p_start = (const uint8_t *)itf_desc;
    const uint8_t *p_end   = p_start + max_len;
    const uint8_t *p       = tu_desc_next(p_start);

    if (is_apple_mux) {
        s_un.kind = G3K_USB_NET_IPHONE;
        s_un.mux_itf = itf_desc->bInterfaceNumber;
        bool got_in = false, got_out = false;
        while (p < p_end && tu_desc_len(p) >= 2) {
            uint8_t dt = tu_desc_type(p);
            if (dt == TUSB_DESC_INTERFACE || dt == TUSB_DESC_INTERFACE_ASSOCIATION) break;
            if (dt == TUSB_DESC_ENDPOINT && tu_desc_len(p) >= sizeof(tusb_desc_endpoint_t)) {
                const tusb_desc_endpoint_t *ep = (const tusb_desc_endpoint_t *)p;
                if (ep->bmAttributes.xfer == TUSB_XFER_BULK) {
                    if (tu_edpt_dir(ep->bEndpointAddress) == TUSB_DIR_IN) {
                        s_un.mux_ep_in = *ep;
                        got_in = true;
                    } else {
                        s_un.mux_ep_out = *ep;
                        got_out = true;
                    }
                }
            }
            p = tu_desc_next(p);
        }
        if (got_in && got_out) {
            s_un.has_mux = true;
            ESP_LOGI(TAG, "Opened Apple usbmux itf=%u EP_IN=0x%02X EP_OUT=0x%02X",
                     (unsigned)s_un.mux_itf,
                     (unsigned)s_un.mux_ep_in.bEndpointAddress,
                     (unsigned)s_un.mux_ep_out.bEndpointAddress);
            return (uint16_t)(p - p_start);
        }
        return 0;
    }

    if (is_apple_eth) {
        s_un.kind = G3K_USB_NET_IPHONE;
        s_un.eth_ctrl_itf = itf_desc->bInterfaceNumber;
        s_un.eth_data_itf = itf_desc->bInterfaceNumber;
        uint8_t cur_alt = itf_desc->bAlternateSetting;
        bool got_in = false, got_out = false;

        while (p < p_end && tu_desc_len(p) >= 2) {
            uint8_t dt = tu_desc_type(p);
            if (dt == TUSB_DESC_INTERFACE_ASSOCIATION) break;
            if (dt == TUSB_DESC_INTERFACE) {
                const tusb_desc_interface_t *ni = (const tusb_desc_interface_t *)p;
                if (ni->bInterfaceNumber != s_un.eth_data_itf) break;
                cur_alt = ni->bAlternateSetting;
            } else if (dt == TUSB_DESC_ENDPOINT && tu_desc_len(p) >= sizeof(tusb_desc_endpoint_t)) {
                const tusb_desc_endpoint_t *ep = (const tusb_desc_endpoint_t *)p;
                if (ep->bmAttributes.xfer == TUSB_XFER_BULK && cur_alt == IPH_ETH_ALT_ACTIVE) {
                    if (tu_edpt_dir(ep->bEndpointAddress) == TUSB_DIR_IN) {
                        s_un.eth_ep_in = *ep;
                        got_in = true;
                    } else {
                        s_un.eth_ep_out = *ep;
                        got_out = true;
                    }
                    s_un.eth_data_alt = cur_alt;
                }
            }
            p = tu_desc_next(p);
        }
        if (got_in && got_out) {
            s_un.has_eth = true;
            ESP_LOGI(TAG, "Opened Apple ipheth itf=%u alt=%u EP_IN=0x%02X EP_OUT=0x%02X",
                     (unsigned)s_un.eth_data_itf, (unsigned)s_un.eth_data_alt,
                     (unsigned)s_un.eth_ep_in.bEndpointAddress,
                     (unsigned)s_un.eth_ep_out.bEndpointAddress);
            return (uint16_t)(p - p_start);
        }
        return 0;
    }

    /* Standard USB CDC-ECM (Comm interface 02/06 + Data interface 0A with alt setting) */
    s_un.kind = G3K_USB_NET_ECM;
    s_un.eth_ctrl_itf = itf_desc->bInterfaceNumber;
    bool in_data = false;
    uint8_t data_itf = 0xFF;
    uint8_t cur_alt = 0;
    bool got_in = false, got_out = false;

    while (p < p_end && tu_desc_len(p) >= 2) {
        uint8_t dt = tu_desc_type(p);
        if (dt == TUSB_DESC_INTERFACE_ASSOCIATION) break;
        if (dt == TUSB_DESC_INTERFACE) {
            const tusb_desc_interface_t *ni = (const tusb_desc_interface_t *)p;
            if (ni->bInterfaceClass == CDC_CLASS_DATA) {
                if (!in_data) {
                    in_data  = true;
                    data_itf = ni->bInterfaceNumber;
                } else if (ni->bInterfaceNumber != data_itf) {
                    break;
                }
                cur_alt = ni->bAlternateSetting;
            } else {
                break;
            }
        } else if (!in_data && dt == CDC_DESC_CS_INTERFACE && tu_desc_len(p) >= 4) {
            if (p[2] == CDC_CS_SUBTYPE_ETHERNET) {
                s_un.ecm_mac_str_idx = p[3];
            }
        } else if (dt == TUSB_DESC_ENDPOINT && tu_desc_len(p) >= sizeof(tusb_desc_endpoint_t)) {
            const tusb_desc_endpoint_t *ep = (const tusb_desc_endpoint_t *)p;
            if (!in_data && ep->bmAttributes.xfer == TUSB_XFER_INTERRUPT &&
                tu_edpt_dir(ep->bEndpointAddress) == TUSB_DIR_IN) {
                s_un.int_ep_in = *ep;
                s_un.has_int_in = true;
            } else if (in_data && ep->bmAttributes.xfer == TUSB_XFER_BULK &&
                       (!got_in || !got_out || cur_alt != 0)) {
                if (tu_edpt_dir(ep->bEndpointAddress) == TUSB_DIR_IN) {
                    s_un.eth_ep_in = *ep;
                    got_in = true;
                } else {
                    s_un.eth_ep_out = *ep;
                    got_out = true;
                }
                s_un.eth_data_itf = data_itf;
                s_un.eth_data_alt = cur_alt;
            }
        }
        p = tu_desc_next(p);
    }

    if (got_in && got_out) {
        s_un.has_eth = true;
        ESP_LOGI(TAG, "Opened CDC-ECM ctrl_itf=%u data_itf=%u alt=%u mac_idx=%u EP_IN=0x%02X EP_OUT=0x%02X",
                 (unsigned)s_un.eth_ctrl_itf, (unsigned)s_un.eth_data_itf, (unsigned)s_un.eth_data_alt,
                 (unsigned)s_un.ecm_mac_str_idx,
                 (unsigned)s_un.eth_ep_in.bEndpointAddress,
                 (unsigned)s_un.eth_ep_out.bEndpointAddress);
        return (uint16_t)(p - p_start);
    }
    return 0;
}

static void set_alt_complete_cb(tuh_xfer_t *xfer)
{
    uint8_t daddr   = xfer->daddr;
    uint8_t itf_num = (uint8_t)xfer->user_data;

    if (xfer->result == XFER_RESULT_SUCCESS && s_un.present && s_un.daddr == daddr) {
        bool ok_in  = tuh_edpt_open(daddr, &s_un.eth_ep_in);
        bool ok_out = tuh_edpt_open(daddr, &s_un.eth_ep_out);
        s_un.eth_eps_open = ok_in && ok_out;
        if (s_un.has_int_in) {
            if (tuh_edpt_open(daddr, &s_un.int_ep_in)) {
                usbh_edpt_xfer(daddr, s_un.int_ep_in.bEndpointAddress, s_epbuf.int_in,
                               tu_min16(sizeof(s_epbuf.int_in), tu_edpt_packet_size(&s_un.int_ep_in)));
            }
        }
        ESP_LOGI(TAG, "Ethernet EPs opened (itf=%u alt=%u): in=%d out=%d",
                 (unsigned)s_un.eth_data_itf, (unsigned)s_un.eth_data_alt, (int)ok_in, (int)ok_out);
    } else {
        ESP_LOGE(TAG, "SET_INTERFACE(itf=%u alt=%u) failed res=%d",
                 (unsigned)s_un.eth_data_itf, (unsigned)s_un.eth_data_alt, (int)xfer->result);
    }

    s_un.configured = true;
    usbh_driver_set_config_complete(daddr, itf_num);
    if (s_worker_task) xTaskNotifyGive(s_worker_task);
}

static bool usbnet_set_config(uint8_t daddr, uint8_t itf_num)
{
    if (!s_un.present || s_un.daddr != daddr) {
        usbh_driver_set_config_complete(daddr, itf_num);
        return true;
    }

    if (s_un.has_mux && itf_num == s_un.mux_itf) {
        bool ok_in  = tuh_edpt_open(daddr, &s_un.mux_ep_in);
        bool ok_out = tuh_edpt_open(daddr, &s_un.mux_ep_out);
        s_un.mux_eps_open = ok_in && ok_out;
        ESP_LOGI(TAG, "usbmux EPs opened: in=%d out=%d", (int)ok_in, (int)ok_out);
        if (!s_un.has_eth) {
            s_un.configured = true;
            if (s_worker_task) xTaskNotifyGive(s_worker_task);
        }
        usbh_driver_set_config_complete(daddr, itf_num);
        return true;
    }

    if (s_un.has_eth && itf_num == s_un.eth_ctrl_itf) {
        if (s_un.eth_data_alt != 0) {
            if (!tuh_interface_set(daddr, s_un.eth_data_itf, s_un.eth_data_alt,
                                   set_alt_complete_cb, (uintptr_t)itf_num)) {
                ESP_LOGE(TAG, "tuh_interface_set failed");
                usbh_driver_set_config_complete(daddr, itf_num);
            }
            return true;
        }
        bool ok_in  = tuh_edpt_open(daddr, &s_un.eth_ep_in);
        bool ok_out = tuh_edpt_open(daddr, &s_un.eth_ep_out);
        s_un.eth_eps_open = ok_in && ok_out;
        if (s_un.has_int_in && tuh_edpt_open(daddr, &s_un.int_ep_in)) {
            usbh_edpt_xfer(daddr, s_un.int_ep_in.bEndpointAddress, s_epbuf.int_in,
                           tu_min16(sizeof(s_epbuf.int_in), tu_edpt_packet_size(&s_un.int_ep_in)));
        }
        s_un.configured = true;
        usbh_driver_set_config_complete(daddr, itf_num);
        if (s_worker_task) xTaskNotifyGive(s_worker_task);
        return true;
    }

    /* Data interface already configured by Control interface */
    usbh_driver_set_config_complete(daddr, itf_num);
    return true;
}

static bool usbnet_xfer_cb(uint8_t daddr, uint8_t ep_addr, xfer_result_t result, uint32_t xferred_bytes)
{
    if (!s_un.present || s_un.daddr != daddr) return true;

    /* 1. Ethernet Bulk IN */
    if (s_un.has_eth && ep_addr == s_un.eth_ep_in.bEndpointAddress) {
        s_un.eth_rx_armed = false;
        if (result == XFER_RESULT_SUCCESS && xferred_bytes > 0) {
            if (s_un.kind == G3K_USB_NET_IPHONE) {
                eth_handle_ipheth_rx(s_epbuf.eth_rx, xferred_bytes);
            } else {
                eth_deliver_frame(s_epbuf.eth_rx, xferred_bytes);
            }
        }
        if (s_un.present && s_un.eth_eps_open && result != XFER_RESULT_STALLED) {
            eth_arm_rx_defer(NULL);
        }
        return true;
    }

    /* 2. Ethernet Bulk OUT */
    if (s_un.has_eth && ep_addr == s_un.eth_ep_out.bEndpointAddress) {
        s_un.eth_tx_busy = false;
        s_eth_tx_ok = (result == XFER_RESULT_SUCCESS);
        if (s_eth_tx_sem) xSemaphoreGive(s_eth_tx_sem);
        return true;
    }

    /* 3. CDC-ECM Interrupt IN (NETWORK_CONNECTION notification) */
    if (s_un.has_int_in && ep_addr == s_un.int_ep_in.bEndpointAddress) {
        if (result == XFER_RESULT_SUCCESS && xferred_bytes >= 8 &&
            s_epbuf.int_in[0] == 0xA1 && s_epbuf.int_in[1] == CDC_NOTIF_NETWORK_CONN) {
            uint16_t wval = rd_le16(s_epbuf.int_in + 2);
            ESP_LOGI(TAG, "CDC-ECM NETWORK_CONNECTION=%u", (unsigned)wval);
        }
        if (s_un.present && result != XFER_RESULT_STALLED) {
            usbh_edpt_xfer(daddr, ep_addr, s_epbuf.int_in,
                           tu_min16(sizeof(s_epbuf.int_in), tu_edpt_packet_size(&s_un.int_ep_in)));
        }
        return true;
    }

    /* 4. Apple usbmux Bulk IN */
    if (s_un.has_mux && ep_addr == s_un.mux_ep_in.bEndpointAddress) {
        s_un.mux_rx_armed = false;
        if (result == XFER_RESULT_SUCCESS && xferred_bytes > 0 && s_mux_rx_q) {
            uint8_t *copy = malloc(xferred_bytes);
            if (copy) {
                memcpy(copy, s_epbuf.mux_rx, xferred_bytes);
                usbnet_pkt_t pkt = { .data = copy, .len = (uint16_t)xferred_bytes };
                if (xQueueSend(s_mux_rx_q, &pkt, 0) != pdTRUE) {
                    free(copy);
                }
            }
        }
        if (s_un.present && s_un.mux_eps_open && result != XFER_RESULT_STALLED) {
            mux_arm_rx_defer(NULL);
        }
        return true;
    }

    /* 5. Apple usbmux Bulk OUT */
    if (s_un.has_mux && ep_addr == s_un.mux_ep_out.bEndpointAddress) {
        s_un.mux_tx_busy = false;
        s_mux_tx_ok = (result == XFER_RESULT_SUCCESS);
        if (s_mux_tx_sem) xSemaphoreGive(s_mux_tx_sem);
        return true;
    }

    return true;
}

static void usbnet_close(uint8_t daddr)
{
    if (!s_un.present || s_un.daddr != daddr) return;

    ESP_LOGI(TAG, "USB Network disconnected (daddr=%u kind=%d)", (unsigned)daddr, (int)s_un.kind);
    s_un.present      = false;
    s_un.configured   = false;
    s_un.eth_eps_open = false;
    s_un.mux_eps_open = false;
    s_un.eth_rx_armed = false;
    s_un.mux_rx_armed = false;
    s_un.generation++;

    /* Unblock any pending TX/ctrl/mux waiters */
    s_ctrl_ok   = false;
    s_eth_tx_ok = false;
    s_mux_tx_ok = false;
    if (s_ctrl_sem)   xSemaphoreGive(s_ctrl_sem);
    if (s_eth_tx_sem) xSemaphoreGive(s_eth_tx_sem);
    if (s_mux_tx_sem) xSemaphoreGive(s_mux_tx_sem);
    mux_flush_rx_queue();

    usbnet_netif_link_down(true);
    state_clear_all();
}

static const usbh_class_driver_t s_usbnet_driver = {
#if CFG_TUSB_DEBUG >= 2
    .name       = "USBNET",
#endif
    .init       = usbnet_init,
    .deinit     = usbnet_deinit,
    .open       = usbnet_open,
    .set_config = usbnet_set_config,
    .xfer_cb    = usbnet_xfer_cb,
    .close      = usbnet_close,
};

const usbh_class_driver_t *tusb_usbnet_host_get_driver(void)
{
    return &s_usbnet_driver;
}

esp_netif_t *tusb_usbnet_get_netif(void)
{
    return s_netif;
}

void tusb_usbnet_reconnect(void)
{
    if (!s_un.present) return;
    s_un.reconn_req = true;
    if (s_worker_task) xTaskNotifyGive(s_worker_task);
}

esp_err_t tusb_usbnet_forget_pairing(void)
{
    if (!s_un.present || s_un.kind != G3K_USB_NET_IPHONE || !s_un.udid[0]) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t err = iphone_usbmux_forget_pair(s_un.udid);
    s_un.paired = false;
    s_un.reconn_req = true;
    if (s_worker_task) xTaskNotifyGive(s_worker_task);
    return err;
}

void tusb_usbnet_debug_dump(void)
{
    g3k_state_lock();
    g3k_usb_net_state_t u = g3k_state_get()->usb_net;
    g3k_state_unlock();
    printf("@USBNET present=%d kind=%d phase=%d paired=%d carrier=%d conn=%d udid=%s ip=%s gw=%s mac=%s rx=%lu tx=%lu errs=%lu/%lu msg=%s\n",
           (int)s_un.present, (int)u.kind, (int)u.phase, (int)u.paired,
           (int)u.carrier, (int)u.connected,
           u.udid[0] ? u.udid : "-",
           u.ip_str[0] ? u.ip_str : "-",
           u.gw_str[0] ? u.gw_str : "-",
           u.mac_str[0] ? u.mac_str : "-",
           (unsigned long)s_un.rx_pkts, (unsigned long)s_un.tx_pkts,
           (unsigned long)s_un.rx_errs, (unsigned long)s_un.tx_errs,
           u.status_msg[0] ? u.status_msg : "-");
}
