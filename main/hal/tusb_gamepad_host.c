/*
 * TinyUSB Host Game Controller Driver & HID Gamepad Report Descriptor Parser
 *
 * Adapted from rGnng/tab5tris (usb_gamepad.cpp, gamepad_protocol.cpp, keyboard_hid.cpp)
 * for Gadget3000's TinyUSB OTG_HS host stack:
 *   1. XInput controllers & 2.4G receivers (USB class 0xFF / subclass 0x5D / proto 0x01)
 *      - Xbox 360 wired, 8BitDo Ultimate / Pro 2 / Pro 3 receivers (0x2DC8:0x310B), etc.
 *   2. Nintendo Switch Pro Controller & 8BitDo Switch-mode receivers (0x057E:0x2009)
 *      - Full USB handshake (0x80 0x02/0x03/0x02/0x04) + 0x30 full-report & HD rumble init
 *   3. Generic USB HID Gamepads (full HID Report Descriptor bitfield parser)
 *      - DualShock 4, DualSense, 8BitDo DirectInput/Mac/Android, arcade sticks, retro USB pads
 */
#include "hal/tusb_gamepad_host.h"
#include "hal/hal_power.h"
#include "core/g3k_elf_sdk.h"

#include <string.h>
#include "freertos/FreeRTOS.h"
#include "esp_log.h"
#include "esp_timer.h"

static const char *TAG = "tusb_gamepad";

#define GP_PKT_SIZE            64
#define XINPUT_CLASS           0xFF
#define XINPUT_SUBCLASS        0x5D
#define XINPUT_PROTOCOL        0x01

#define VID_NINTENDO           0x057E
#define PID_SWITCH_PRO         0x2009
#define VID_8BITDO             0x2DC8
#define PID_8BITDO_XINPUT_RX   0x310B

typedef enum {
    GP_PROTO_NONE = 0,
    GP_PROTO_XINPUT,
    GP_PROTO_SWITCH,
} gp_proto_t;

/* Switch Pro USB init sequence (keeps receiver in USB mode, selects 0x30 full reports, enables HD rumble) */
static const uint8_t s_switch_cmds[] = { 0x02, 0x03, 0x02, 0x04 };
#define SWITCH_SETUP_STEPS  (sizeof(s_switch_cmds) + 2)

/* 64-byte cache-line aligned internal SRAM buffers for DWC2 Buffer DMA */
typedef struct {
    TUH_EPBUF_DEF(in,  GP_PKT_SIZE);
    TUH_EPBUF_DEF(out, GP_PKT_SIZE);
} gp_epbuf_t;

CFG_TUH_MEM_SECTION static gp_epbuf_t s_gp_buf;

typedef struct {
    bool                 active;
    bool                 in_open;
    bool                 out_open;
    bool                 out_busy;
    uint8_t              daddr;
    uint8_t              itf_num;
    uint8_t              ep_in;
    uint8_t              ep_out;
    uint16_t             ep_in_mps;
    uint16_t             ep_out_mps;
    tusb_desc_endpoint_t ep_in_desc;
    tusb_desc_endpoint_t ep_out_desc;
    gp_proto_t           proto;
    uint16_t             vid;
    uint16_t             pid;
    uint32_t             gen;
    uint8_t              sw_step;
    uint8_t              sw_expect_ack;
    uint8_t              out_seq;
    bool                 rumble_failed;
    uint8_t              pending_rumble;
    bool                 rumble_dirty;
} gp_conn_t;

static gp_conn_t s_gp;

static portMUX_TYPE      s_gp_mux = portMUX_INITIALIZER_UNLOCKED;
static hal_usb_gamepad_t s_gp_state;
static uint32_t          s_gp_pressed_latch = 0;
static int64_t           s_gp_rate_win_us   = 0;
static uint32_t          s_gp_rate_cnt      = 0;

/* ==================== HELPERS ==================== */
bool tusb_gamepad_is_protocol_device(uint16_t vid, uint16_t pid)
{
    if (vid == VID_NINTENDO && pid == PID_SWITCH_PRO) return true;
    if (vid == VID_8BITDO && pid == PID_8BITDO_XINPUT_RX) return true;
    return false;
}

static inline int16_t rd_i16_le(const uint8_t *p)
{
    return (int16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline int8_t clamp_i8(int v)
{
    if (v < -128) return -128;
    if (v >  127) return  127;
    return (int8_t)v;
}

static void gp_update_snapshot(uint32_t buttons, int8_t lx, int8_t ly, int battery)
{
    int64_t now = esp_timer_get_time();
    bool changed = false;
    bool first = false;

    portENTER_CRITICAL(&s_gp_mux);
    first = !s_gp_state.connected;
    changed = (buttons != s_gp_state.buttons);
    s_gp_pressed_latch  |= buttons & ~s_gp_state.buttons;
    s_gp_state.connected = true;
    s_gp_state.vid       = s_gp.vid;
    s_gp_state.pid       = s_gp.pid;
    s_gp_state.buttons   = buttons;
    s_gp_state.lx        = lx;
    s_gp_state.ly        = ly;
    if (battery >= 0) {
        s_gp_state.battery_pct = battery;
    }
    s_gp_rate_cnt++;
    if (s_gp_rate_win_us == 0) {
        s_gp_rate_win_us = now;
    } else if (now - s_gp_rate_win_us >= 1000000LL) {
        s_gp_state.report_rate_hz = (int)((s_gp_rate_cnt * 1000000LL) / (now - s_gp_rate_win_us));
        s_gp_rate_cnt    = 0;
        s_gp_rate_win_us = now;
    }
    portEXIT_CRITICAL(&s_gp_mux);

    if (first) {
        ESP_LOGI(TAG, "Protocol gamepad %04X:%04X (%s) sending input",
                 (unsigned)s_gp.vid, (unsigned)s_gp.pid,
                 s_gp.proto == GP_PROTO_XINPUT ? "XInput" : "Switch Pro");
    }
    if (changed && buttons != 0) {
        hal_power_note_activity();
    }
}

/* ==================== PACKET DECODERS (XINPUT & SWITCH PRO) ==================== */
static bool decode_xinput_packet(const uint8_t *p, uint32_t len,
                                 uint32_t *out_btns, int8_t *out_lx, int8_t *out_ly)
{
    if (len < 20 || p[0] != 0x00 || p[1] != 0x14) return false;

    uint32_t b = 0;
    uint8_t d0 = p[2];
    uint8_t d1 = p[3];

    if (d0 & 0x01) b |= G3K_PAD_UP;
    if (d0 & 0x02) b |= G3K_PAD_DOWN;
    if (d0 & 0x04) b |= G3K_PAD_LEFT;
    if (d0 & 0x08) b |= G3K_PAD_RIGHT;
    if (d0 & 0x10) b |= G3K_PAD_START;
    if (d0 & 0x20) b |= G3K_PAD_SELECT;

    if (d1 & 0x01) b |= G3K_PAD_L;
    if (d1 & 0x02) b |= G3K_PAD_R;
    /* Bit 2 (0x04) is Xbox Guide (8BitDo right Heart button);
     * Bit 3 (0x08) is Share when exposed over XInput. */
    if (d1 & (0x04 | 0x08)) b |= G3K_PAD_MENU;
    /* Nintendo-style physical ABXY mapping (matching 8BitDo Pro/SN30/Ultimate):
     * East (bit 5) = A, South (bit 4) = B, North (bit 7) = X, West (bit 6) = Y */
    if (d1 & 0x20) b |= G3K_PAD_A;
    if (d1 & 0x10) b |= G3K_PAD_B;
    if (d1 & 0x80) b |= G3K_PAD_X;
    if (d1 & 0x40) b |= G3K_PAD_Y;

    if (p[4] > 64) b |= G3K_PAD_L2;
    if (p[5] > 64) b |= G3K_PAD_R2;

    int x = rd_i16_le(p + 6);
    int y = rd_i16_le(p + 8);
    if (x < -16384) b |= G3K_PAD_LEFT;
    if (x >  16384) b |= G3K_PAD_RIGHT;
    if (y < -16384) b |= G3K_PAD_DOWN;
    if (y >  16384) b |= G3K_PAD_UP;

    *out_btns = b;
    *out_lx   = clamp_i8(x >> 8);
    *out_ly   = clamp_i8(-(y >> 8)); /* Standardize: negative = up, positive = down */
    return true;
}

static bool decode_switch_packet(const uint8_t *p, uint32_t len,
                                 uint32_t *out_btns, int8_t *out_lx, int8_t *out_ly, int *out_bat)
{
    *out_bat = -1;
    if (len >= 12 && p[0] == 0x30) {
        uint32_t b = 0;
        uint8_t right  = p[3];
        uint8_t center = p[4];
        uint8_t left   = p[5];

        if (right & 0x01) b |= G3K_PAD_Y;
        if (right & 0x02) b |= G3K_PAD_X;
        if (right & 0x04) b |= G3K_PAD_B;
        if (right & 0x08) b |= G3K_PAD_A;
        if (right & 0x40) b |= G3K_PAD_R;
        if (right & 0x80) b |= G3K_PAD_R2;

        if (center & 0x01) b |= G3K_PAD_SELECT;
        if (center & 0x02) b |= G3K_PAD_START;
        if (center & (0x10 | 0x20)) b |= G3K_PAD_MENU; /* Home (right Heart) & Capture */

        if (left & 0x01) b |= G3K_PAD_DOWN;
        if (left & 0x02) b |= G3K_PAD_UP;
        if (left & 0x04) b |= G3K_PAD_RIGHT;
        if (left & 0x08) b |= G3K_PAD_LEFT;
        if (left & 0x40) b |= G3K_PAD_L;
        if (left & 0x80) b |= G3K_PAD_L2;

        int x = p[6] | ((p[7] & 0x0F) << 8);
        int y = (p[7] >> 4) | (p[8] << 4);
        if (x < 1024) b |= G3K_PAD_LEFT;
        if (x > 3072) b |= G3K_PAD_RIGHT;
        if (y < 1024) b |= G3K_PAD_DOWN;
        if (y > 3072) b |= G3K_PAD_UP;

        int lvl = (p[2] >> 5) & 0x07;
        if (lvl <= 4) *out_bat = lvl * 25;

        *out_btns = b;
        *out_lx   = clamp_i8((x - 2048) >> 4);
        *out_ly   = clamp_i8(-((y - 2048) >> 4));
        return true;
    }

    if (len >= 12 && p[0] == 0x3F) {
        uint32_t b = 0;
        uint8_t f0 = p[1];
        uint8_t f1 = p[2];
        if (f0 & 0x01) b |= G3K_PAD_B;
        if (f0 & 0x02) b |= G3K_PAD_A;
        if (f0 & 0x04) b |= G3K_PAD_Y;
        if (f0 & 0x08) b |= G3K_PAD_X;
        if (f0 & 0x10) b |= G3K_PAD_L;
        if (f0 & 0x20) b |= G3K_PAD_R;
        if (f0 & 0x40) b |= G3K_PAD_L2;
        if (f0 & 0x80) b |= G3K_PAD_R2;
        if (f1 & 0x01) b |= G3K_PAD_SELECT;
        if (f1 & 0x02) b |= G3K_PAD_START;
        if (f1 & (0x10 | 0x20)) b |= G3K_PAD_MENU; /* Home (right Heart) & Capture */

        static const uint32_t hat_map[8] = {
            G3K_PAD_UP,
            G3K_PAD_UP | G3K_PAD_RIGHT,
            G3K_PAD_RIGHT,
            G3K_PAD_DOWN | G3K_PAD_RIGHT,
            G3K_PAD_DOWN,
            G3K_PAD_DOWN | G3K_PAD_LEFT,
            G3K_PAD_LEFT,
            G3K_PAD_UP | G3K_PAD_LEFT,
        };
        if (p[3] < 8) b |= hat_map[p[3]];

        *out_btns = b;
        *out_lx   = 0;
        *out_ly   = 0;
        return true;
    }
    return false;
}

/* ==================== INTERRUPT OUT (SWITCH HANDSHAKE / XINPUT LED / RUMBLE) ==================== */
static void gp_arm_in(void)
{
    if (!s_gp.active || !s_gp.in_open) return;
    uint16_t sz = s_gp.ep_in_mps;
    if (sz == 0 || sz > GP_PKT_SIZE) sz = GP_PKT_SIZE;
    if (usbh_edpt_claim(s_gp.daddr, s_gp.ep_in)) {
        if (!usbh_edpt_xfer(s_gp.daddr, s_gp.ep_in, s_gp_buf.in, sz)) {
            usbh_edpt_release(s_gp.daddr, s_gp.ep_in);
        }
    }
}

static bool gp_send_out(const uint8_t *pkt, uint16_t len)
{
    if (!s_gp.active || !s_gp.out_open || s_gp.out_busy || len == 0 || len > GP_PKT_SIZE) {
        return false;
    }
    if (!usbh_edpt_claim(s_gp.daddr, s_gp.ep_out)) return false;
    memcpy(s_gp_buf.out, pkt, len);
    s_gp.out_busy = true;
    if (!usbh_edpt_xfer(s_gp.daddr, s_gp.ep_out, s_gp_buf.out, len)) {
        s_gp.out_busy = false;
        usbh_edpt_release(s_gp.daddr, s_gp.ep_out);
        return false;
    }
    return true;
}

static void gp_switch_timer_cb(uintptr_t param);

static void gp_send_switch_step(void)
{
    if (!s_gp.active || s_gp.proto != GP_PROTO_SWITCH || !s_gp.out_open) return;
    if (s_gp.sw_step >= SWITCH_SETUP_STEPS || s_gp.out_busy) return;

    uint8_t pkt[GP_PKT_SIZE];
    memset(pkt, 0, sizeof(pkt));
    s_gp.sw_expect_ack = 0;

    if (s_gp.sw_step < sizeof(s_switch_cmds)) {
        pkt[0] = 0x80;
        pkt[1] = s_switch_cmds[s_gp.sw_step];
        if (pkt[1] != 0x04) s_gp.sw_expect_ack = pkt[1];
    } else {
        static const uint8_t neutral[8] = { 0x00, 0x01, 0x40, 0x40, 0x00, 0x01, 0x40, 0x40 };
        bool rumble_en = (s_gp.sw_step == SWITCH_SETUP_STEPS - 1);
        pkt[0] = 0x01;
        pkt[1] = s_gp.out_seq++ & 0x0F;
        memcpy(pkt + 2, neutral, sizeof(neutral));
        pkt[10] = rumble_en ? 0x48 : 0x03;
        pkt[11] = rumble_en ? 0x01 : 0x30;
    }

    if (gp_send_out(pkt, GP_PKT_SIZE)) {
        s_gp.sw_step++;
        if (s_gp.sw_step < SWITCH_SETUP_STEPS) {
            uint32_t delay_ms = s_gp.sw_expect_ack ? 75 : 15;
            usbh_defer_func_ms_async(delay_ms, gp_switch_timer_cb, (uintptr_t)s_gp.gen);
        }
    }
}

static void gp_switch_timer_cb(uintptr_t param)
{
    if (!s_gp.active || (uint32_t)param != s_gp.gen) return;
    if (s_gp.proto == GP_PROTO_SWITCH && s_gp.sw_step < SWITCH_SETUP_STEPS) {
        gp_send_switch_step();
    }
}

static void gp_flush_rumble(void)
{
    if (!s_gp.active || !s_gp.out_open || s_gp.out_busy || s_gp.rumble_failed || !s_gp.rumble_dirty) {
        return;
    }
    if (s_gp.proto == GP_PROTO_SWITCH && s_gp.sw_step < SWITCH_SETUP_STEPS) return;

    uint8_t strength = s_gp.pending_rumble;
    if (strength > 8) strength = 8;
    s_gp.rumble_dirty = false;

    uint8_t pkt[GP_PKT_SIZE];
    uint16_t len = 0;
    if (s_gp.proto == GP_PROTO_XINPUT) {
        uint8_t mag = (uint8_t)((strength * 255u) / 8u);
        uint8_t cmd[8] = { 0x00, 0x08, 0x00, mag, mag, 0x00, 0x00, 0x00 };
        memcpy(pkt, cmd, sizeof(cmd));
        len = sizeof(cmd);
    } else if (s_gp.proto == GP_PROTO_SWITCH) {
        static const uint8_t amps[9] = { 0, 0x22, 0x48, 0x6E, 0x88, 0x9C, 0xAE, 0xBC, 0xC8 };
        uint8_t amp = amps[strength];
        uint8_t motor[4] = {
            0x00,
            (uint8_t)(amp | 1u),
            (uint8_t)(0x40u | ((amp & 2u) << 6)),
            (uint8_t)(0x40u + amp / 4u),
        };
        memset(pkt, 0, sizeof(pkt));
        pkt[0] = 0x10;
        pkt[1] = s_gp.out_seq++ & 0x0F;
        memcpy(pkt + 2, motor, sizeof(motor));
        memcpy(pkt + 6, motor, sizeof(motor));
        len = GP_PKT_SIZE;
    }
    if (len > 0) {
        gp_send_out(pkt, len);
    }
}

static void gp_defer_rumble(void *param)
{
    (void)param;
    gp_flush_rumble();
}

/* ==================== TINYUSB HOST CLASS DRIVER CALLBACKS ==================== */
static bool gph_init(void)
{
    memset(&s_gp, 0, sizeof(s_gp));
    portENTER_CRITICAL(&s_gp_mux);
    memset(&s_gp_state, 0, sizeof(s_gp_state));
    s_gp_state.report_rate_hz = -1;
    s_gp_state.battery_pct    = -1;
    portEXIT_CRITICAL(&s_gp_mux);
    return true;
}

static bool gph_deinit(void)
{
    return true;
}

static uint16_t gph_open(uint8_t rhport, uint8_t dev_addr,
                         const tusb_desc_interface_t *itf_desc, uint16_t max_len)
{
    (void)rhport;
    if (!itf_desc || s_gp.active) return 0;

    uint16_t vid = 0, pid = 0;
    tuh_vid_pid_get(dev_addr, &vid, &pid);

    gp_proto_t proto = GP_PROTO_NONE;
    if (itf_desc->bInterfaceClass == XINPUT_CLASS &&
        itf_desc->bInterfaceSubClass == XINPUT_SUBCLASS &&
        itf_desc->bInterfaceProtocol == XINPUT_PROTOCOL) {
        proto = GP_PROTO_XINPUT;
    } else if (itf_desc->bInterfaceClass == TUSB_CLASS_HID &&
               vid == VID_NINTENDO && pid == PID_SWITCH_PRO) {
        proto = GP_PROTO_SWITCH;
    } else {
        return 0;
    }

    const uint8_t *p_desc = (const uint8_t *)itf_desc;
    const uint8_t *p_end  = p_desc + max_len;
    p_desc = tu_desc_next(p_desc);

    tusb_desc_endpoint_t ep_in = {0}, ep_out = {0};
    bool has_in = false, has_out = false;

    while (p_desc < p_end) {
        uint8_t dlen  = tu_desc_len(p_desc);
        uint8_t dtype = tu_desc_type(p_desc);
        if (dlen == 0 || p_desc + dlen > p_end) break;
        if (dtype == TUSB_DESC_INTERFACE) break;
        if (dtype == TUSB_DESC_ENDPOINT && dlen >= sizeof(tusb_desc_endpoint_t)) {
            const tusb_desc_endpoint_t *ep = (const tusb_desc_endpoint_t *)p_desc;
            if (ep->bmAttributes.xfer == TUSB_XFER_INTERRUPT) {
                if (tu_edpt_dir(ep->bEndpointAddress) == TUSB_DIR_IN && !has_in) {
                    ep_in  = *ep;
                    has_in = true;
                } else if (tu_edpt_dir(ep->bEndpointAddress) == TUSB_DIR_OUT && !has_out) {
                    ep_out  = *ep;
                    has_out = true;
                }
            }
        }
        p_desc += dlen;
    }

    if (!has_in || (proto == GP_PROTO_SWITCH && !has_out)) {
        return 0;
    }

    uint32_t next_gen = s_gp.gen + 1;
    memset(&s_gp, 0, sizeof(s_gp));
    s_gp.active     = true;
    s_gp.gen        = next_gen;
    s_gp.daddr      = dev_addr;
    s_gp.itf_num    = itf_desc->bInterfaceNumber;
    s_gp.proto      = proto;
    s_gp.vid        = vid;
    s_gp.pid        = pid;
    s_gp.ep_in_desc = ep_in;
    s_gp.ep_in      = ep_in.bEndpointAddress;
    s_gp.ep_in_mps  = tu_edpt_packet_size(&ep_in);
    if (has_out) {
        s_gp.ep_out_desc = ep_out;
        s_gp.ep_out      = ep_out.bEndpointAddress;
        s_gp.ep_out_mps  = tu_edpt_packet_size(&ep_out);
    }

    ESP_LOGI(TAG, "Opened %s gamepad: daddr=%u itf=%u %04X:%04X in=0x%02X(%u) out=0x%02X(%u)",
             proto == GP_PROTO_XINPUT ? "XInput" : "Switch Pro",
             (unsigned)dev_addr, (unsigned)s_gp.itf_num,
             (unsigned)vid, (unsigned)pid,
             (unsigned)s_gp.ep_in, (unsigned)s_gp.ep_in_mps,
             (unsigned)s_gp.ep_out, (unsigned)s_gp.ep_out_mps);

    return (uint16_t)(p_desc - (const uint8_t *)itf_desc);
}

static bool gph_set_config(uint8_t dev_addr, uint8_t itf_num)
{
    if (s_gp.active && s_gp.daddr == dev_addr && s_gp.itf_num == itf_num) {
        s_gp.in_open = tuh_edpt_open(dev_addr, &s_gp.ep_in_desc);
        if (s_gp.ep_out != 0) {
            s_gp.out_open = tuh_edpt_open(dev_addr, &s_gp.ep_out_desc);
        }

        portENTER_CRITICAL(&s_gp_mux);
        memset(&s_gp_state, 0, sizeof(s_gp_state));
        s_gp_state.connected      = true;
        s_gp_state.vid            = s_gp.vid;
        s_gp_state.pid            = s_gp.pid;
        s_gp_state.report_rate_hz = -1;
        s_gp_state.battery_pct    = -1;
        s_gp_pressed_latch        = 0;
        s_gp_rate_cnt             = 0;
        s_gp_rate_win_us          = 0;
        portEXIT_CRITICAL(&s_gp_mux);

        hal_usb_on_gamepad_state_changed();

        if (s_gp.in_open) {
            gp_arm_in();
        } else {
            ESP_LOGW(TAG, "Failed to open gamepad IN endpoint 0x%02X", (unsigned)s_gp.ep_in);
        }

        if (s_gp.proto == GP_PROTO_SWITCH && s_gp.out_open) {
            s_gp.sw_step = 0;
            gp_send_switch_step();
        } else if (s_gp.proto == GP_PROTO_XINPUT && s_gp.out_open) {
            /* Set Xbox 360 / XInput Player 1 solid LED */
            const uint8_t led1[3] = { 0x01, 0x03, 0x06 };
            gp_send_out(led1, sizeof(led1));
        }
    }

    usbh_driver_set_config_complete(dev_addr, itf_num);
    return true;
}

static bool gph_xfer_cb(uint8_t dev_addr, uint8_t ep_addr, xfer_result_t result, uint32_t xferred_bytes)
{
    if (!s_gp.active || s_gp.daddr != dev_addr) return true;

    if (ep_addr == s_gp.ep_in) {
        if (result == XFER_RESULT_SUCCESS && xferred_bytes > 0) {
            const uint8_t *pkt = s_gp_buf.in;
            if (s_gp.proto == GP_PROTO_SWITCH &&
                s_gp.sw_expect_ack && xferred_bytes >= 2 &&
                pkt[0] == 0x81 && pkt[1] == s_gp.sw_expect_ack) {
                s_gp.sw_expect_ack = 0;
                gp_send_switch_step();
            }

            uint32_t btns = 0;
            int8_t lx = 0, ly = 0;
            int bat = -1;
            bool ok = false;
            if (s_gp.proto == GP_PROTO_XINPUT) {
                ok = decode_xinput_packet(pkt, xferred_bytes, &btns, &lx, &ly);
            } else if (s_gp.proto == GP_PROTO_SWITCH) {
                ok = decode_switch_packet(pkt, xferred_bytes, &btns, &lx, &ly, &bat);
            }
            if (ok) {
                gp_update_snapshot(btns, lx, ly, bat);
            }
        } else if (result == XFER_RESULT_ABORTED || result == XFER_RESULT_STALLED) {
            return true;
        }
        gp_arm_in();
        return true;
    }

    if (ep_addr == s_gp.ep_out) {
        s_gp.out_busy = false;
        if (result != XFER_RESULT_SUCCESS && s_gp.sw_step >= SWITCH_SETUP_STEPS) {
            s_gp.rumble_failed = true;
        }
        if (s_gp.proto == GP_PROTO_SWITCH && s_gp.sw_step < SWITCH_SETUP_STEPS && s_gp.sw_expect_ack == 0) {
            /* Next Switch step that didn't wait for an ACK */
            usbh_defer_func_ms_async(10, gp_switch_timer_cb, (uintptr_t)s_gp.gen);
        } else if (s_gp.rumble_dirty) {
            gp_flush_rumble();
        }
        return true;
    }
    return true;
}

static void gph_close(uint8_t dev_addr)
{
    if (!s_gp.active || s_gp.daddr != dev_addr) return;
    ESP_LOGI(TAG, "Protocol gamepad disconnected (daddr=%u %04X:%04X)",
             (unsigned)dev_addr, (unsigned)s_gp.vid, (unsigned)s_gp.pid);
    uint32_t next_gen = s_gp.gen + 1;
    memset(&s_gp, 0, sizeof(s_gp));
    s_gp.gen = next_gen;

    portENTER_CRITICAL(&s_gp_mux);
    memset(&s_gp_state, 0, sizeof(s_gp_state));
    s_gp_state.report_rate_hz = -1;
    s_gp_state.battery_pct    = -1;
    s_gp_pressed_latch        = 0;
    s_gp_rate_cnt             = 0;
    s_gp_rate_win_us          = 0;
    portEXIT_CRITICAL(&s_gp_mux);

    hal_usb_on_gamepad_state_changed();
}

static const usbh_class_driver_t s_gamepad_driver = {
    .name       = "GAMEPAD",
    .init       = gph_init,
    .deinit     = gph_deinit,
    .open       = gph_open,
    .set_config = gph_set_config,
    .xfer_cb    = gph_xfer_cb,
    .close      = gph_close,
};

const usbh_class_driver_t *tusb_gamepad_host_get_driver(void)
{
    return &s_gamepad_driver;
}

bool tusb_gamepad_is_connected(void)
{
    portENTER_CRITICAL(&s_gp_mux);
    bool c = s_gp_state.connected;
    portEXIT_CRITICAL(&s_gp_mux);
    return c;
}

bool tusb_gamepad_get_state(hal_usb_gamepad_t *out)
{
    if (!out) return false;
    portENTER_CRITICAL(&s_gp_mux);
    *out = s_gp_state;
    out->buttons |= s_gp_pressed_latch;
    s_gp_pressed_latch = 0;
    portEXIT_CRITICAL(&s_gp_mux);
    return out->connected;
}

uint32_t tusb_gamepad_peek_buttons(void)
{
    portENTER_CRITICAL(&s_gp_mux);
    uint32_t b = s_gp_state.connected ? (s_gp_state.buttons | s_gp_pressed_latch) : 0;
    portEXIT_CRITICAL(&s_gp_mux);
    return b;
}

void tusb_gamepad_set_rumble(uint8_t strength_0_to_8)
{
    if (!s_gp.active || !s_gp.out_open) return;
    if (strength_0_to_8 > 8) strength_0_to_8 = 8;
    s_gp.pending_rumble = strength_0_to_8;
    s_gp.rumble_dirty   = true;
    usbh_defer_func(gp_defer_rumble, NULL, false);
}

/* ==================== GENERIC HID GAMEPAD REPORT DESCRIPTOR PARSER ==================== */
/* Ported from rGnng/tab5tris (main/keyboard_hid.cpp) so any USB HID gamepad works. */

typedef struct {
    uint32_t page;
    uint32_t width;
    uint32_t count;
    uint8_t  report_id;
    int32_t  minimum;
    int32_t  maximum;
} hid_global_t;

typedef struct {
    uint32_t usages[16];
    size_t   count;
    uint32_t first;
    uint32_t last;
    bool     range;
} hid_local_t;

static uint32_t rd_bits_le(const uint8_t *data, uint32_t bit_off, unsigned width)
{
    uint32_t val = 0;
    for (unsigned i = 0; i < width; i++) {
        uint32_t bit = bit_off + i;
        val |= (uint32_t)((data[bit >> 3] >> (bit & 7u)) & 1u) << i;
    }
    return val;
}

static int32_t sign_ext(uint32_t val, unsigned width)
{
    if (width == 0 || width >= 32) return (int32_t)val;
    uint32_t sign = 1u << (width - 1);
    return (int32_t)((val ^ sign) - sign);
}

static uint32_t hid_button_to_pad(unsigned usage, bool extended)
{
    static const uint32_t map[8] = {
        G3K_PAD_A,      /* Button 1 */
        G3K_PAD_B,      /* Button 2 */
        G3K_PAD_X,      /* Button 3 */
        G3K_PAD_Y,      /* Button 4 */
        G3K_PAD_L,      /* Button 5 */
        G3K_PAD_R,      /* Button 6 */
        G3K_PAD_SELECT, /* Button 7 */
        G3K_PAD_START,  /* Button 8 */
    };
    if (extended) {
        if (usage == 7)  return G3K_PAD_L2;
        if (usage == 8)  return G3K_PAD_R2;
        if (usage == 9)  return G3K_PAD_SELECT;
        if (usage == 10) return G3K_PAD_START;
        if (usage >= 13 && usage <= 16) return G3K_PAD_MENU;
    }
    if (usage >= 1 && usage <= 8) return map[usage - 1];
    if (usage == 14 || usage == 15 || usage == 16) return G3K_PAD_MENU;
    return 0;
}

bool tusb_gamepad_hid_parse(const uint8_t *desc, size_t len, tusb_hid_gp_layout_t *out)
{
    if (!desc || len == 0 || !out) return false;
    memset(out, 0, sizeof(*out));

    hid_global_t global;
    memset(&global, 0, sizeof(global));
    hid_global_t stack[4];
    size_t stack_depth = 0;
    hid_local_t local;
    memset(&local, 0, sizeof(local));

    uint16_t offsets[256];
    memset(offsets, 0, sizeof(offsets));
    unsigned depth = 0;
    unsigned pad_depth = 0;
    const uint32_t max_report_bits = 1024;

    for (size_t pos = 0; pos < len;) {
        uint8_t item = desc[pos++];
        if (item == 0xFE) {
            if (len - pos < 2 || desc[pos] > len - pos - 2) return false;
            pos += 2 + desc[pos];
            continue;
        }
        unsigned code = item & 3u;
        size_t bytes = (code == 3u) ? 4u : code;
        if (bytes > len - pos) return false;

        uint32_t val = 0;
        for (size_t i = 0; i < bytes; i++) {
            val |= (uint32_t)desc[pos++] << (8u * i);
        }

        switch (item & 0xFCu) {
        case 0x04: global.page = val; break;
        case 0x14: global.minimum = sign_ext(val, (unsigned)(bytes * 8)); break;
        case 0x24:
            global.maximum = (global.minimum < 0)
                ? sign_ext(val, (unsigned)(bytes * 8))
                : (int32_t)val;
            break;
        case 0x74: global.width = val; break;
        case 0x94: global.count = val; break;
        case 0x84:
            if (val == 0 || val > 255) return false;
            global.report_id = (uint8_t)val;
            out->report_ids  = true;
            break;
        case 0xA4:
            if (stack_depth == 4) return false;
            stack[stack_depth++] = global;
            break;
        case 0xB4:
            if (stack_depth == 0) return false;
            global = stack[--stack_depth];
            break;
        case 0x08:
            if (local.count < 16) local.usages[local.count++] = val;
            break;
        case 0x18:
            local.first = val;
            local.range = true;
            break;
        case 0x28:
            local.last = val;
            break;
        case 0xA0:
            depth++;
            if (val == 1 && global.page == 1 && local.count > 0 &&
                (local.usages[0] == 4 || local.usages[0] == 5)) {
                pad_depth = depth;
            }
            break;
        case 0xC0:
            if (depth == 0) return false;
            if (depth == pad_depth) pad_depth = 0;
            depth--;
            break;
        case 0x80: {
            uint16_t start = offsets[global.report_id];
            if (global.width > max_report_bits || global.count > max_report_bits ||
                start + global.width * global.count > max_report_bits) {
                return false;
            }
            if (pad_depth && (val & 3u) == 2u && global.width > 0 && global.width <= 16) {
                for (unsigned i = 0; i < global.count; i++) {
                    uint32_t usage = (i < local.count) ? local.usages[i] :
                        ((local.range && local.first <= local.last && i <= local.last - local.first)
                            ? (local.first + i) : 0);
                    if (usage <= 0xFFFFu) usage |= (global.page << 16);
                    bool supported =
                        (usage >= 0x90001u && usage <= 0x90018u) ||
                        usage == 0x10030u || usage == 0x10031u || usage == 0x10039u ||
                        (usage >= 0x10090u && usage <= 0x10093u) || usage == 0x60020u;
                    if (usage == 0x9000Au) out->extended_buttons = true;
                    if (!supported || out->size >= TUSB_HID_GP_MAX_FIELDS) continue;
                    tusb_hid_gp_field_t *f = &out->fields[out->size++];
                    f->offset    = (uint16_t)(start + i * global.width);
                    f->width     = (uint8_t)global.width;
                    f->report_id = global.report_id;
                    f->usage     = usage;
                    f->minimum   = global.minimum;
                    f->maximum   = global.maximum;
                }
            }
            offsets[global.report_id] = (uint16_t)(start + global.width * global.count);
            break;
        }
        default:
            break;
        }

        if ((item & 0x0Cu) == 0) {
            memset(&local, 0, sizeof(local));
        }
    }

    return (depth == 0 && stack_depth == 0 && out->size > 0);
}

bool tusb_gamepad_hid_decode(tusb_hid_gp_layout_t *layout, const uint8_t *data, size_t len,
                             uint32_t *out_buttons, int8_t *out_lx, int8_t *out_ly, int *out_battery)
{
    if (!layout || !data || len == 0 || layout->size == 0) return false;

    uint8_t id = 0;
    if (layout->report_ids) {
        id = *data++;
        len--;
    }

    uint32_t btns = 0;
    int8_t lx = 0, ly = 0;
    int bat = -1;
    bool matched = false;

    static const uint32_t hat_dir[8] = {
        G3K_PAD_UP,
        G3K_PAD_UP | G3K_PAD_RIGHT,
        G3K_PAD_RIGHT,
        G3K_PAD_DOWN | G3K_PAD_RIGHT,
        G3K_PAD_DOWN,
        G3K_PAD_DOWN | G3K_PAD_LEFT,
        G3K_PAD_LEFT,
        G3K_PAD_UP | G3K_PAD_LEFT,
    };

    for (size_t i = 0; i < layout->size; i++) {
        const tusb_hid_gp_field_t *f = &layout->fields[i];
        if (f->report_id != id) continue;
        if ((size_t)(f->offset + f->width) > len * 8u) return false;
        matched = true;

        uint32_t raw = rd_bits_le(data, f->offset, f->width);
        int32_t val  = (f->minimum < 0) ? sign_ext(raw, f->width) : (int32_t)raw;
        int64_t span = (int64_t)f->maximum - (int64_t)f->minimum;

        if ((f->usage >> 16) == 9u && val) {
            btns |= hid_button_to_pad(f->usage & 0xFFFFu, layout->extended_buttons);
        }
        switch (f->usage) {
        case 0x10039u: { /* Hat switch */
            int64_t hat = (int64_t)val - (int64_t)f->minimum;
            if (hat >= 0 && hat < 8 && val <= f->maximum) {
                btns |= hat_dir[hat];
            }
            break;
        }
        case 0x10030u: /* X axis */
            if (span > 0) {
                int norm = (int)((((int64_t)val - f->minimum) * 255) / span) - 128;
                lx = clamp_i8(norm);
                if (val < f->minimum + span / 4) btns |= G3K_PAD_LEFT;
                if (val > f->maximum - span / 4) btns |= G3K_PAD_RIGHT;
            }
            break;
        case 0x10031u: /* Y axis */
            if (span > 0) {
                int norm = (int)((((int64_t)val - f->minimum) * 255) / span) - 128;
                ly = clamp_i8(norm);
                if (val < f->minimum + span / 4) btns |= G3K_PAD_UP;
                if (val > f->maximum - span / 4) btns |= G3K_PAD_DOWN;
            }
            break;
        case 0x10090u: if (val) btns |= G3K_PAD_UP;    break;
        case 0x10091u: if (val) btns |= G3K_PAD_DOWN;  break;
        case 0x10092u: if (val) btns |= G3K_PAD_RIGHT; break;
        case 0x10093u: if (val) btns |= G3K_PAD_LEFT;  break;
        case 0x60020u: /* Battery strength */
            if (span > 0 && val >= f->minimum && val <= f->maximum) {
                bat = (int)(((int64_t)val - f->minimum) * 100 / span);
            }
            break;
        default:
            break;
        }
    }

    if (!matched) return false;
    layout->report_states[id] = btns;

    uint32_t combined = 0;
    for (size_t i = 0; i < layout->size; i++) {
        combined |= layout->report_states[layout->fields[i].report_id];
    }
    if (out_buttons) *out_buttons = combined;
    if (out_lx)      *out_lx      = lx;
    if (out_ly)      *out_ly      = ly;
    if (out_battery) *out_battery = bat;
    return true;
}
