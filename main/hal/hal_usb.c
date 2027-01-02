#include "hal/hal_usb.h"
#include "hal/tusb_uvc_host.h"
#include "hal/tusb_gamepad_host.h"
#include "hal/tusb_usbnet_host.h"
#include "hal/hal_input.h"
#include "hal/hal_power.h"
#include "core/g3k_elf_sdk.h"
#include "core/sys_state.h"
#include "app_config.h"

#include <string.h>
#include <strings.h>
#include <ctype.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "bsp/esp-bsp.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_private/usb_phy.h"
#include "tusb.h"
#include "host/usbh_pvt.h"
#include "host/hcd.h"

static const char *TAG = "hal_usb";

/* ESP32-P4 Tab5 USB-A High-Speed OTG = TinyUSB Port 1 (UTMI PHY) */
#define G3K_TUH_RHPORT  1

static usb_phy_handle_t s_phy_hdl = NULL;

/* ---------- Register Custom TinyUSB Host Class Drivers (UVC + Gamepad + USBNet) ---------- */
static usbh_class_driver_t s_app_drivers[3];

const usbh_class_driver_t *usbh_app_driver_get_cb(uint8_t *driver_count)
{
    memcpy(&s_app_drivers[0], tusb_uvc_host_get_driver(), sizeof(usbh_class_driver_t));
    memcpy(&s_app_drivers[1], tusb_gamepad_host_get_driver(), sizeof(usbh_class_driver_t));
    memcpy(&s_app_drivers[2], tusb_usbnet_host_get_driver(), sizeof(usbh_class_driver_t));
    *driver_count = 3;
    return s_app_drivers;
}

/* ---------- HID Tracking (Keyboard, Scanner, Mouse, Gamepad) ---------- */
typedef enum {
    HID_KIND_NONE = 0,
    HID_KIND_KEYBOARD,
    HID_KIND_SCANNER,
    HID_KIND_MOUSE,
    HID_KIND_GAMEPAD,
} hid_kind_t;

#define MAX_HID_SLOTS        8
#define MAX_KBD_KEYS         16
#define MAX_KBD_REPORTS      4
#define HID_REPEAT_DELAY_US  380000LL
#define HID_REPEAT_PERIOD_US  65000LL

typedef struct {
    uint8_t  report_id;      /* 0 = no report ID byte; 1..255 = report[0] must match */
    bool     has_mod;
    uint16_t mod_bit_off;    /* Bit offset in payload (after report_id if any) */
    uint8_t  mod_bit_cnt;    /* Usually 8 (usages 0xE0..0xE7) */
    bool     has_array;      /* 6KRO / NKRO keycode array */
    uint16_t arr_bit_off;
    uint8_t  arr_count;
    bool     has_bitmap;     /* NKRO 1-bit-per-key bitmap */
    uint16_t bmp_bit_off;
    uint16_t bmp_bit_cnt;
    uint16_t bmp_usage_min;
    uint16_t total_bytes;    /* Payload size in bytes (excluding report_id) */
} g3k_hid_kbd_layout_t;

typedef struct {
    bool     valid;
    uint8_t  report_id;      /* 0 = no report ID byte; 1..255 = report[0] must match */
    uint16_t btn_bit_off;
    uint8_t  btn_bit_cnt;
    bool     has_xy;
    uint16_t x_bit_off;
    uint8_t  x_bit_size;
    uint16_t y_bit_off;
    uint8_t  y_bit_size;
    bool     has_wheel;
    uint16_t wheel_bit_off;
    uint8_t  wheel_bit_size;
    uint16_t total_bytes;    /* Payload size in bytes (excluding report_id) */
} g3k_hid_mouse_layout_t;

typedef struct {
    bool                   in_use;
    uint8_t                daddr;
    uint8_t                idx;
    hid_kind_t             kind;
    uint8_t                itf_protocol;  /* HID_ITF_PROTOCOL_NONE / KEYBOARD / MOUSE */
    uint8_t                protocol_mode; /* HID_PROTOCOL_BOOT (0) or HID_PROTOCOL_REPORT (1) */
    bool                   seen_boot_kbd; /* Device sends 8-byte Boot reports even if SET_PROTOCOL stalled */
    uint8_t                kbd_report_cnt;
    g3k_hid_kbd_layout_t   kbd_reports[MAX_KBD_REPORTS];
    g3k_hid_mouse_layout_t mouse_report;
    uint8_t            prev_mod;
    uint8_t            prev_keys[MAX_KBD_KEYS];
    uint8_t            rep_mod;
    uint8_t            rep_code;
    int64_t            rep_next_us;
    uint32_t           rx_cnt;
    uint32_t           fail_cnt;
    uint8_t            last_fail;
    uint16_t           last_len;
    uint8_t            last_raw[12];
} hid_slot_t;

static hid_slot_t s_hid_slots[MAX_HID_SLOTS];

/* Live USB HID gamepad snapshot + descriptor layout */
static portMUX_TYPE         s_pad_mux = portMUX_INITIALIZER_UNLOCKED;
static hal_usb_gamepad_t    s_pad_state;
static uint32_t             s_pad_pressed_latch = 0;
static tusb_hid_gp_layout_t s_hid_gp_layout;
static bool                 s_hid_gp_has_layout = false;
static int64_t              s_pad_rate_win_us   = 0;
static uint32_t             s_pad_rate_cnt      = 0;

void hal_usb_get_gamepad(hal_usb_gamepad_t *out)
{
    if (!out) return;
    if (tusb_gamepad_get_state(out)) {
        return;
    }
    portENTER_CRITICAL(&s_pad_mux);
    *out = s_pad_state;
    out->buttons |= s_pad_pressed_latch;
    s_pad_pressed_latch = 0;
    portEXIT_CRITICAL(&s_pad_mux);
}

uint32_t hal_usb_peek_gamepad_buttons(void)
{
    uint32_t b = tusb_gamepad_peek_buttons();
    if (b != 0 || tusb_gamepad_is_connected()) return b;
    portENTER_CRITICAL(&s_pad_mux);
    b = s_pad_state.connected ? (s_pad_state.buttons | s_pad_pressed_latch) : 0;
    portEXIT_CRITICAL(&s_pad_mux);
    return b;
}

void hal_usb_gamepad_set_rumble(uint8_t strength_0_to_8)
{
    tusb_gamepad_set_rumble(strength_0_to_8);
}

static void parse_hid_gamepad_report(uint16_t vid, uint16_t pid, const uint8_t *r, uint16_t len)
{
    if (!r || len == 0) return;
    uint32_t btns = 0;
    int8_t lx = 0, ly = 0;
    int bat = -1;

    if (s_hid_gp_has_layout) {
        if (!tusb_gamepad_hid_decode(&s_hid_gp_layout, r, len, &btns, &lx, &ly, &bat)) {
            return;
        }
    } else if (len >= 8) {
        lx = (int8_t)((int)r[0] - 128);
        ly = (int8_t)((int)r[1] - 128);
        uint8_t hat = r[5] & 0x0F;
        if (hat <= 7) {
            if (hat == 0 || hat == 1 || hat == 7) btns |= G3K_PAD_UP;
            if (hat == 1 || hat == 2 || hat == 3) btns |= G3K_PAD_RIGHT;
            if (hat == 3 || hat == 4 || hat == 5) btns |= G3K_PAD_DOWN;
            if (hat == 5 || hat == 6 || hat == 7) btns |= G3K_PAD_LEFT;
        }
        if (r[5] & 0x10) btns |= G3K_PAD_Y;
        if (r[5] & 0x20) btns |= G3K_PAD_B;
        if (r[5] & 0x40) btns |= G3K_PAD_A;
        if (r[5] & 0x80) btns |= G3K_PAD_X;
        if (r[6] & 0x01) btns |= G3K_PAD_L;
        if (r[6] & 0x02) btns |= G3K_PAD_R;
        if (r[6] & 0x04) btns |= G3K_PAD_L2;
        if (r[6] & 0x08) btns |= G3K_PAD_R2;
        if (r[6] & 0x10) btns |= G3K_PAD_SELECT;
        if (r[6] & 0x20) btns |= G3K_PAD_START;
        if (lx < -64) btns |= G3K_PAD_LEFT;
        if (lx >  64) btns |= G3K_PAD_RIGHT;
        if (ly < -64) btns |= G3K_PAD_UP;
        if (ly >  64) btns |= G3K_PAD_DOWN;
    } else {
        return;
    }

    int64_t now = esp_timer_get_time();
    bool changed = false;
    portENTER_CRITICAL(&s_pad_mux);
    changed = (btns != s_pad_state.buttons);
    s_pad_pressed_latch  |= btns & ~s_pad_state.buttons;
    s_pad_state.connected = true;
    s_pad_state.vid       = vid;
    s_pad_state.pid       = pid;
    s_pad_state.buttons   = btns;
    s_pad_state.lx        = lx;
    s_pad_state.ly        = ly;
    if (bat >= 0) s_pad_state.battery_pct = bat;
    s_pad_rate_cnt++;
    if (s_pad_rate_win_us == 0) {
        s_pad_rate_win_us = now;
    } else if (now - s_pad_rate_win_us >= 1000000LL) {
        s_pad_state.report_rate_hz = (int)((s_pad_rate_cnt * 1000000LL) / (now - s_pad_rate_win_us));
        s_pad_rate_cnt    = 0;
        s_pad_rate_win_us = now;
    }
    portEXIT_CRITICAL(&s_pad_mux);
    if (changed && btns != 0) {
        hal_power_note_activity();
    }
}

static const char *speed_str(tusb_speed_t sp)
{
    switch (sp) {
    case TUSB_SPEED_LOW:  return "LS";
    case TUSB_SPEED_FULL: return "FS";
    case TUSB_SPEED_HIGH: return "HS";
    default:              return "??";
    }
}

static bool report_desc_is_gamepad(const uint8_t *desc, size_t len)
{
    if (!desc || len < 4) return false;
    for (size_t i = 0; i + 3 < len; i++) {
        if (desc[i] == 0x05 && desc[i + 1] == 0x01 &&
            desc[i + 2] == 0x09 && (desc[i + 3] == 0x04 || desc[i + 3] == 0x05)) {
            return true;
        }
    }
    return false;
}

static bool report_desc_has_mouse(const uint8_t *desc, size_t len)
{
    if (!desc || len < 4) return false;
    for (size_t i = 0; i + 3 < len; i++) {
        if (desc[i] == 0x05 && desc[i + 1] == 0x01 &&
            desc[i + 2] == 0x09 && desc[i + 3] == 0x02) {
            return true;
        }
    }
    return false;
}

static bool report_desc_has_keyboard(const uint8_t *desc, size_t len)
{
    if (!desc || len < 4) return false;
    for (size_t i = 0; i + 3 < len; i++) {
        if (desc[i] == 0x05 && desc[i + 1] == 0x01 &&
            desc[i + 2] == 0x09 && desc[i + 3] == 0x06) {
            return true;
        }
    }
    return false;
}

static uint32_t hid_get_bits_u(const uint8_t *buf, uint16_t buf_len, uint16_t bit_off, uint8_t bit_size)
{
    if (!buf || bit_size == 0 || bit_size > 32) return 0;
    uint32_t val = 0;
    for (uint8_t i = 0; i < bit_size; i++) {
        uint16_t b = (uint16_t)(bit_off + i);
        uint16_t byte_i = (uint16_t)(b >> 3);
        if (byte_i >= buf_len) break;
        if ((buf[byte_i] >> (b & 7)) & 1u) {
            val |= (1u << i);
        }
    }
    return val;
}

static int32_t hid_get_bits_s(const uint8_t *buf, uint16_t buf_len, uint16_t bit_off, uint8_t bit_size)
{
    uint32_t u = hid_get_bits_u(buf, buf_len, bit_off, bit_size);
    if (bit_size > 0 && bit_size < 32 && (u & (1u << (bit_size - 1)))) {
        u |= (~0u << bit_size);
    }
    return (int32_t)u;
}

static int8_t clamp_i8(int32_t v)
{
    if (v > 127)  return 127;
    if (v < -128) return -128;
    return (int8_t)v;
}

/* Parse HID Report Descriptor to extract Report-protocol keyboard (6KRO array +
 * NKRO bitmap, arbitrary Report IDs, optional reserved byte) and mouse layouts. */
static void parse_hid_kbd_mouse_desc(const uint8_t *desc, uint16_t len, hid_slot_t *slot)
{
    if (!desc || len == 0 || !slot) return;

    typedef struct {
        uint16_t usage_page;
        uint16_t report_size;
        uint16_t report_count;
        uint8_t  report_id;
    } hid_global_t;

    hid_global_t g = {0};
    hid_global_t gstack[4];
    int gsp = 0;

    uint32_t local_usages[16];
    uint8_t  local_usage_cnt = 0;
    uint32_t usage_min = 0, usage_max = 0;
    bool     has_umin = false, has_umax = false;

    uint16_t coll_depth     = 0;
    uint16_t app_usage_page = 0;
    uint16_t app_usage      = 0;

    /* Per-Report-ID running Input bit offset (Output/Feature do not advance Input offset) */
    struct { uint8_t id; bool used; uint16_t bits; } in_off[16];
    memset(in_off, 0, sizeof(in_off));

    uint16_t pos = 0;
    while (pos < len) {
        uint8_t hdr = desc[pos++];
        if (hdr == 0xFE) {
            if (pos >= len) break;
            uint16_t skip = (uint16_t)(2u + desc[pos]);
            if (skip > (uint16_t)(len - pos)) break;
            pos = (uint16_t)(pos + skip);
            continue;
        }
        uint8_t sz = hdr & 0x03;
        if (sz == 3) sz = 4;
        uint8_t type = (hdr >> 2) & 0x03;
        uint8_t tag  = (hdr >> 4) & 0x0F;
        if (sz > (uint16_t)(len - pos)) break;

        uint32_t uval = 0;
        for (uint8_t i = 0; i < sz; i++) {
            uval |= ((uint32_t)desc[pos + i]) << (8u * i);
        }
        pos = (uint16_t)(pos + sz);

        if (type == 1) { /* Global */
            switch (tag) {
            case 0x0: g.usage_page   = (uint16_t)uval; break;
            case 0x7: g.report_size  = (uint16_t)uval; break;
            case 0x8: g.report_id    = (uint8_t)uval;  break;
            case 0x9: g.report_count = (uint16_t)uval; break;
            case 0xA: if (gsp < 4) gstack[gsp++] = g;  break;
            case 0xB: if (gsp > 0) g = gstack[--gsp];  break;
            default: break;
            }
        } else if (type == 2) { /* Local */
            switch (tag) {
            case 0x0:
                if (local_usage_cnt < 16) local_usages[local_usage_cnt++] = uval;
                break;
            case 0x1: usage_min = uval; has_umin = true; break;
            case 0x2: usage_max = uval; has_umax = true; break;
            default: break;
            }
        } else if (type == 0) { /* Main */
            if (tag == 0xA) { /* Collection */
                if (coll_depth == 0) {
                    uint32_t u0 = (local_usage_cnt > 0) ? local_usages[0] : (has_umin ? usage_min : 0);
                    app_usage_page = (u0 > 0xFFFFu) ? (uint16_t)(u0 >> 16) : g.usage_page;
                    app_usage      = (uint16_t)(u0 & 0xFFFFu);
                }
                coll_depth++;
            } else if (tag == 0xC) { /* End Collection */
                if (coll_depth > 0) coll_depth--;
            } else if (tag == 0x8) { /* Input */
                /* Find/create per-Report-ID Input bit offset */
                int oi = -1;
                for (int i = 0; i < 16; i++) {
                    if (in_off[i].used && in_off[i].id == g.report_id) { oi = i; break; }
                }
                if (oi < 0) {
                    for (int i = 0; i < 16; i++) {
                        if (!in_off[i].used) {
                            in_off[i].used = true;
                            in_off[i].id   = g.report_id;
                            in_off[i].bits = 0;
                            oi = i;
                            break;
                        }
                    }
                }
                uint16_t bit_off    = (oi >= 0) ? in_off[oi].bits : 0;
                uint32_t field_bits = (uint32_t)g.report_size * (uint32_t)g.report_count;
                bool     is_const   = (uval & 0x01u) != 0;
                bool     is_var     = (uval & 0x02u) != 0;

                if (!is_const && field_bits > 0) {
                    uint16_t eff_page = g.usage_page;
                    uint16_t umin16   = (uint16_t)(usage_min & 0xFFFFu);
                    if (has_umin && usage_min > 0xFFFFu) eff_page = (uint16_t)(usage_min >> 16);
                    else if (local_usage_cnt > 0 && local_usages[0] > 0xFFFFu) eff_page = (uint16_t)(local_usages[0] >> 16);

                    /* Keyboard input items (Usage Page 0x07) */
                    if (eff_page == 0x07) {
                        g3k_hid_kbd_layout_t *kr = NULL;
                        for (uint8_t i = 0; i < slot->kbd_report_cnt; i++) {
                            if (slot->kbd_reports[i].report_id == g.report_id) {
                                kr = &slot->kbd_reports[i];
                                break;
                            }
                        }
                        if (!kr && slot->kbd_report_cnt < MAX_KBD_REPORTS) {
                            kr = &slot->kbd_reports[slot->kbd_report_cnt++];
                            memset(kr, 0, sizeof(*kr));
                            kr->report_id = g.report_id;
                        }
                        if (kr) {
                            uint16_t first_u = has_umin ? umin16
                                               : (local_usage_cnt > 0 ? (uint16_t)(local_usages[0] & 0xFFFFu) : 0);
                            if (is_var && g.report_size == 1 && first_u == 0xE0 && g.report_count <= 8) {
                                kr->has_mod     = true;
                                kr->mod_bit_off = bit_off;
                                kr->mod_bit_cnt = (uint8_t)g.report_count;
                            } else if (is_var && g.report_size == 1 && g.report_count >= 16) {
                                if (!kr->has_bitmap) {
                                    kr->has_bitmap    = true;
                                    kr->bmp_bit_off   = bit_off;
                                    kr->bmp_bit_cnt   = g.report_count;
                                    kr->bmp_usage_min = first_u;
                                }
                            } else if (!is_var && g.report_size == 8 && g.report_count >= 1) {
                                kr->has_array   = true;
                                kr->arr_bit_off = bit_off;
                                kr->arr_count   = (g.report_count > MAX_KBD_KEYS) ? MAX_KBD_KEYS : (uint8_t)g.report_count;
                            }
                        }
                    }

                    /* Mouse input items (inside Generic Desktop Mouse collection) */
                    if (app_usage_page == 0x01 && app_usage == 0x02) {
                        g3k_hid_mouse_layout_t *mr = &slot->mouse_report;
                        if (!mr->valid || mr->report_id == g.report_id) {
                            if (!mr->valid) {
                                memset(mr, 0, sizeof(*mr));
                                mr->valid     = true;
                                mr->report_id = g.report_id;
                            }
                            if (eff_page == 0x09 && is_var && g.report_size == 1 && mr->btn_bit_cnt == 0) {
                                mr->btn_bit_off = bit_off;
                                mr->btn_bit_cnt = (g.report_count > 8) ? 8 : (uint8_t)g.report_count;
                            } else if (eff_page == 0x01 && is_var && g.report_size > 0 && g.report_size <= 32) {
                                for (uint16_t k = 0; k < g.report_count; k++) {
                                    uint16_t u = 0;
                                    if (k < local_usage_cnt) {
                                        u = (uint16_t)(local_usages[k] & 0xFFFFu);
                                    } else if (has_umin && has_umax) {
                                        u = (uint16_t)(umin16 + k);
                                    } else if (local_usage_cnt > 0) {
                                        u = (uint16_t)(local_usages[local_usage_cnt - 1] & 0xFFFFu);
                                    }
                                    uint16_t foff = (uint16_t)(bit_off + k * g.report_size);
                                    if (u == 0x30) {
                                        mr->has_xy     = true;
                                        mr->x_bit_off  = foff;
                                        mr->x_bit_size = (uint8_t)g.report_size;
                                    } else if (u == 0x31) {
                                        mr->has_xy     = true;
                                        mr->y_bit_off  = foff;
                                        mr->y_bit_size = (uint8_t)g.report_size;
                                    } else if (u == 0x38) {
                                        mr->has_wheel      = true;
                                        mr->wheel_bit_off  = foff;
                                        mr->wheel_bit_size = (uint8_t)g.report_size;
                                    }
                                }
                            }
                        }
                    }
                }

                if (oi >= 0) {
                    uint32_t nb = (uint32_t)in_off[oi].bits + field_bits;
                    in_off[oi].bits = (nb > 0xFFFFu) ? 0xFFFFu : (uint16_t)nb;
                }
            }

            /* Main items clear Local state (HID 1.11 6.2.2.8) */
            local_usage_cnt = 0;
            usage_min = usage_max = 0;
            has_umin = has_umax = false;
        }
    }

    /* Finalize total_bytes for parsed keyboard & mouse reports */
    for (uint8_t i = 0; i < slot->kbd_report_cnt; i++) {
        for (int j = 0; j < 16; j++) {
            if (in_off[j].used && in_off[j].id == slot->kbd_reports[i].report_id) {
                slot->kbd_reports[i].total_bytes = (uint16_t)((in_off[j].bits + 7u) / 8u);
                break;
            }
        }
    }
    if (slot->mouse_report.valid) {
        for (int j = 0; j < 16; j++) {
            if (in_off[j].used && in_off[j].id == slot->mouse_report.report_id) {
                slot->mouse_report.total_bytes = (uint16_t)((in_off[j].bits + 7u) / 8u);
                break;
            }
        }
        if (!slot->mouse_report.has_xy && slot->mouse_report.btn_bit_cnt == 0) {
            slot->mouse_report.valid = false;
        }
    }
}

static void update_hid_counts(void)
{
    uint8_t kbd = 0, scn = 0, mse = 0, pad = 0;
    for (int i = 0; i < MAX_HID_SLOTS; i++) {
        if (!s_hid_slots[i].in_use) continue;
        switch (s_hid_slots[i].kind) {
        case HID_KIND_KEYBOARD: kbd++; break;
        case HID_KIND_SCANNER:  scn++; break;
        case HID_KIND_MOUSE:    mse++; break;
        case HID_KIND_GAMEPAD:  pad++; break;
        default: break;
        }
    }
    if (tusb_gamepad_is_connected()) pad++;
    g3k_state_lock();
    g3k_peripherals_t *p = &g3k_state_get()->periph;
    p->keyboard_count = kbd;
    p->scanner_count  = scn;
    p->mouse_count    = mse;
    p->gamepad_count  = pad;
    g3k_state_update_periph_mask(p);
    g3k_state_unlock();
}

void hal_usb_on_gamepad_state_changed(void)
{
    update_hid_counts();
}

static hid_slot_t *find_hid_slot(uint8_t daddr, uint8_t idx)
{
    for (int i = 0; i < MAX_HID_SLOTS; i++) {
        if (s_hid_slots[i].in_use &&
            s_hid_slots[i].daddr == daddr &&
            s_hid_slots[i].idx == idx) {
            return &s_hid_slots[i];
        }
    }
    return NULL;
}

typedef struct {
    uint32_t pad_mask;
    uint32_t lv_key;
    uint8_t  mod;
    uint8_t  hid;
    bool     repeatable;
} pad_ui_map_t;

static const pad_ui_map_t s_pad_ui_map[] = {
    { G3K_PAD_UP,     LV_KEY_UP,    0,             0x52, true  },
    { G3K_PAD_DOWN,   LV_KEY_DOWN,  0,             0x51, true  },
    { G3K_PAD_LEFT,   LV_KEY_LEFT,  0,             0x50, true  },
    { G3K_PAD_RIGHT,  LV_KEY_RIGHT, 0,             0x4F, true  },
    { G3K_PAD_A,      LV_KEY_ENTER, 0,             0x28, false },
    { G3K_PAD_B,      LV_KEY_ESC,   0,             0x29, false },
    { G3K_PAD_X,      ' ',          0,             0x2C, false },
    { G3K_PAD_Y,      LV_KEY_NEXT,  0,             0x2B, false },
    { G3K_PAD_L,      '[',          0,             0x2F, true  },
    { G3K_PAD_R,      ']',          0,             0x30, true  },
    { G3K_PAD_L2,     '[',          HAL_MOD_LCTRL, 0x2F, false },
    { G3K_PAD_R2,     ']',          HAL_MOD_LCTRL, 0x30, false },
    { G3K_PAD_MENU,   'z',          HAL_MOD_LALT,  0x1D, false },
    { G3K_PAD_START,  'z',          HAL_MOD_LALT,  0x1D, false },
    { G3K_PAD_SELECT, 'q',          HAL_MOD_LALT,  0x14, false },
};

#define PAD_REPEAT_DELAY_US   360000LL
#define PAD_REPEAT_PERIOD_US   70000LL
#define PAD_POST_RAW_GUARD_US 300000LL

static void hid_repeat_task(void *arg)
{
    (void)arg;
    uint32_t pad_prev        = 0;
    int      pad_rep_idx     = -1;
    int64_t  pad_rep_next    = 0;
    bool     was_raw_hid     = false;
    bool     raw_star_prev   = false;
    int64_t  pad_guard_until = 0;

    while (1) {
        vTaskDelay(pdMS_TO_TICKS(15));
        int64_t now = esp_timer_get_time();

        /* 1. Keyboard auto-repeat */
        for (int i = 0; i < MAX_HID_SLOTS; i++) {
            hid_slot_t *slot = &s_hid_slots[i];
            if (!slot->in_use || slot->kind != HID_KIND_KEYBOARD) continue;
            uint8_t code = slot->rep_code;
            uint8_t mod  = slot->rep_mod;
            int64_t next = slot->rep_next_us;
            if (code != 0 && next > 0 && now >= next) {
                bool still_held = false;
                for (int k = 0; k < MAX_KBD_KEYS; k++) {
                    if (slot->prev_keys[k] == code) { still_held = true; break; }
                }
                if (still_held) {
                    slot->rep_next_us = now + HID_REPEAT_PERIOD_US;
                    hal_input_push_hid_repeat(mod, code);
                } else {
                    slot->rep_code    = 0;
                    slot->rep_next_us = 0;
                }
            }
        }

        /* 2. Gamepad UI navigation (disabled while ELF apps / KVM own raw HID/gamepad,
         *    except non-destructive Circle-Star menu trigger so user can open System Menu) */
        if (hal_input_is_raw_kbd_active()) {
            uint32_t peek = hal_usb_peek_gamepad_buttons();
            bool star_down = (peek & G3K_PAD_MENU) != 0;
            if (star_down && !raw_star_prev) {
                hal_input_push_gamepad_key('z', HAL_MOD_LALT, 0x1D);
            }
            raw_star_prev = star_down;
            was_raw_hid   = true;
            pad_prev      = 0;
            pad_rep_idx   = -1;
            pad_rep_next  = 0;
            continue;
        }
        raw_star_prev = false;

        hal_usb_gamepad_t gp;
        hal_usb_get_gamepad(&gp);
        if (!gp.connected) {
            was_raw_hid  = false;
            pad_prev     = 0;
            pad_rep_idx  = -1;
            pad_rep_next = 0;
            continue;
        }

        /* After exiting an ELF app, latch any still-held buttons (e.g. A held when clicking
         * Quit) and suppress new presses for 300ms so Launcher never re-launches the app. */
        if (was_raw_hid) {
            was_raw_hid     = false;
            pad_prev        = gp.buttons;
            pad_rep_idx     = -1;
            pad_rep_next    = 0;
            pad_guard_until = now + PAD_POST_RAW_GUARD_US;
            continue;
        }
        if (now < pad_guard_until) {
            pad_prev = gp.buttons;
            continue;
        }

        uint32_t btns  = gp.buttons;
        uint32_t newly = btns & ~pad_prev;
        pad_prev = btns;

        if (newly != 0) {
            for (size_t i = 0; i < sizeof(s_pad_ui_map) / sizeof(s_pad_ui_map[0]); i++) {
                if (newly & s_pad_ui_map[i].pad_mask) {
                    hal_input_push_gamepad_key(s_pad_ui_map[i].lv_key,
                                               s_pad_ui_map[i].mod,
                                               s_pad_ui_map[i].hid);
                    if (s_pad_ui_map[i].repeatable) {
                        pad_rep_idx  = (int)i;
                        pad_rep_next = now + PAD_REPEAT_DELAY_US;
                    }
                }
            }
        } else if (pad_rep_idx >= 0) {
            const pad_ui_map_t *rm = &s_pad_ui_map[pad_rep_idx];
            if ((btns & rm->pad_mask) == 0) {
                pad_rep_idx  = -1;
                pad_rep_next = 0;
            } else if (pad_rep_next > 0 && now >= pad_rep_next) {
                pad_rep_next = now + PAD_REPEAT_PERIOD_US;
                hal_input_push_gamepad_repeat(rm->lv_key, rm->mod, rm->hid);
            }
        }
    }
}

/* ==================== TinyUSB Generic Mount Callbacks ==================== */
void tuh_mount_cb(uint8_t daddr)
{
    uint16_t vid = 0, pid = 0;
    tuh_vid_pid_get(daddr, &vid, &pid);
    tuh_bus_info_t bi = {0};
    tuh_bus_info_get(daddr, &bi);
    ESP_LOGI(TAG, "USB mounted: daddr=%u VID=0x%04X PID=0x%04X speed=%s hub=%u:%u",
             (unsigned)daddr, (unsigned)vid, (unsigned)pid,
             speed_str((tusb_speed_t)bi.speed), (unsigned)bi.hub_addr, (unsigned)bi.hub_port);
}

void tuh_umount_cb(uint8_t daddr)
{
    ESP_LOGI(TAG, "USB unmounted: daddr=%u", (unsigned)daddr);
}

/* ==================== TinyUSB HID Callbacks ==================== */
void tuh_hid_mount_cb(uint8_t dev_addr, uint8_t idx, const uint8_t *desc_report, uint16_t desc_len)
{
    uint16_t vid = 0, pid = 0;
    tuh_vid_pid_get(dev_addr, &vid, &pid);
    uint8_t proto = tuh_hid_interface_protocol(dev_addr, idx);

    /* Leave auxiliary HID interfaces on protocol controllers (e.g. 8BitDo XInput
     * receiver) alone while tusb_gamepad_host owns the controller interface. */
    if (tusb_gamepad_is_protocol_device(vid, pid)) {
        ESP_LOGD(TAG, "Skipping aux HID on protocol gamepad %04X:%04X (idx=%u)",
                 (unsigned)vid, (unsigned)pid, (unsigned)idx);
        return;
    }

    tusb_hid_gp_layout_t parsed_gp;
    bool parsed_gp_ok = false;

    hid_kind_t kind = HID_KIND_NONE;
    if (proto == HID_ITF_PROTOCOL_KEYBOARD) {
        if (vid == 0x0C2E || vid == 0x05E0 || vid == 0x05F9) {
            kind = HID_KIND_SCANNER;
        } else {
            kind = HID_KIND_KEYBOARD;
        }
    } else if (proto == HID_ITF_PROTOCOL_MOUSE) {
        kind = HID_KIND_MOUSE;
    } else if (desc_report && desc_len > 0) {
        if (tusb_gamepad_hid_parse(desc_report, desc_len, &parsed_gp)) {
            kind         = HID_KIND_GAMEPAD;
            parsed_gp_ok = true;
        } else if (report_desc_is_gamepad(desc_report, desc_len)) {
            kind = HID_KIND_GAMEPAD;
        } else if (report_desc_has_keyboard(desc_report, desc_len)) {
            kind = HID_KIND_KEYBOARD;
        } else if (report_desc_has_mouse(desc_report, desc_len)) {
            kind = HID_KIND_MOUSE;
        }
    }

    if (kind == HID_KIND_NONE) {
        ESP_LOGD(TAG, "HID aux interface ignored: daddr=%u idx=%u proto=%u",
                 (unsigned)dev_addr, (unsigned)idx, (unsigned)proto);
        return;
    }

    hid_slot_t *slot = find_hid_slot(dev_addr, idx);
    if (!slot) {
        for (int i = 0; i < MAX_HID_SLOTS; i++) {
            if (!s_hid_slots[i].in_use) { slot = &s_hid_slots[i]; break; }
        }
    }
    if (!slot) {
        ESP_LOGW(TAG, "No free HID slot for daddr=%u idx=%u", (unsigned)dev_addr, (unsigned)idx);
        return;
    }

    memset(slot, 0, sizeof(*slot));
    slot->in_use        = true;
    slot->daddr         = dev_addr;
    slot->idx           = idx;
    slot->kind          = kind;
    slot->itf_protocol  = proto;
    slot->protocol_mode = tuh_hid_get_protocol(dev_addr, idx);

    if (desc_report && desc_len > 0 &&
        (kind == HID_KIND_KEYBOARD || kind == HID_KIND_SCANNER || kind == HID_KIND_MOUSE)) {
        parse_hid_kbd_mouse_desc(desc_report, desc_len, slot);
    }

    ESP_LOGI(TAG, "HID mounted: daddr=%u idx=%u VID=0x%04X PID=0x%04X proto=%u mode=%s kind=%d kbd_reps=%u mse_rep=%d(id=%u,sz=%u)",
             (unsigned)dev_addr, (unsigned)idx, (unsigned)vid, (unsigned)pid,
             (unsigned)proto,
             slot->protocol_mode == HID_PROTOCOL_BOOT ? "BOOT" : "REPORT",
             (int)kind, (unsigned)slot->kbd_report_cnt,
             (int)slot->mouse_report.valid,
             (unsigned)slot->mouse_report.report_id,
             (unsigned)slot->mouse_report.total_bytes);
    for (uint8_t r = 0; r < slot->kbd_report_cnt; r++) {
        const g3k_hid_kbd_layout_t *kr = &slot->kbd_reports[r];
        ESP_LOGI(TAG, "  kbd_rep[%u]: id=0x%02X mod=%d@%u arr=%d(%u@%u) bmp=%d(%u@%u umin=0x%02X) bytes=%u",
                 (unsigned)r, (unsigned)kr->report_id,
                 (int)kr->has_mod, (unsigned)kr->mod_bit_off,
                 (int)kr->has_array, (unsigned)kr->arr_count, (unsigned)kr->arr_bit_off,
                 (int)kr->has_bitmap, (unsigned)kr->bmp_bit_cnt, (unsigned)kr->bmp_bit_off,
                 (unsigned)kr->bmp_usage_min, (unsigned)kr->total_bytes);
    }
    update_hid_counts();

    if (kind == HID_KIND_GAMEPAD) {
        portENTER_CRITICAL(&s_pad_mux);
        memset(&s_pad_state, 0, sizeof(s_pad_state));
        s_pad_state.connected      = true;
        s_pad_state.vid            = vid;
        s_pad_state.pid            = pid;
        s_pad_state.report_rate_hz = -1;
        s_pad_state.battery_pct    = -1;
        s_pad_pressed_latch        = 0;
        s_pad_rate_cnt             = 0;
        s_pad_rate_win_us          = 0;
        if (parsed_gp_ok) {
            s_hid_gp_layout     = parsed_gp;
            s_hid_gp_has_layout = true;
        } else {
            s_hid_gp_has_layout = false;
        }
        portEXIT_CRITICAL(&s_pad_mux);
        ESP_LOGI(TAG, "USB HID gamepad ready: %04X:%04X (parsed_fields=%u report_ids=%d ext_btns=%d)",
                 (unsigned)vid, (unsigned)pid,
                 (unsigned)(parsed_gp_ok ? parsed_gp.size : 0),
                 (int)(parsed_gp_ok && parsed_gp.report_ids),
                 (int)(parsed_gp_ok && parsed_gp.extended_buttons));
    }

    if (!tuh_hid_receive_report(dev_addr, idx)) {
        ESP_LOGW(TAG, "tuh_hid_receive_report failed (daddr=%u idx=%u)",
                 (unsigned)dev_addr, (unsigned)idx);
    }
}

void tuh_hid_umount_cb(uint8_t dev_addr, uint8_t idx)
{
    hid_slot_t *slot = find_hid_slot(dev_addr, idx);
    if (slot) {
        ESP_LOGI(TAG, "HID unmounted: daddr=%u idx=%u kind=%d",
                 (unsigned)dev_addr, (unsigned)idx, (int)slot->kind);
        if (slot->kind == HID_KIND_GAMEPAD) {
            portENTER_CRITICAL(&s_pad_mux);
            memset(&s_pad_state, 0, sizeof(s_pad_state));
            s_pad_state.report_rate_hz = -1;
            s_pad_state.battery_pct    = -1;
            s_pad_pressed_latch        = 0;
            s_hid_gp_has_layout        = false;
            portEXIT_CRITICAL(&s_pad_mux);
        }
        memset(slot, 0, sizeof(*slot));
        update_hid_counts();
    }
}

static bool decode_kbd_report(hid_slot_t *slot, const uint8_t *report, uint16_t len,
                              uint8_t *mod_out, uint8_t keys_out[MAX_KBD_KEYS], int *key_cnt_out,
                              bool *rollover_out)
{
    uint8_t mod = 0;
    int     cnt = 0;
    bool    rollover = false;

    /* 1. Standard 8-byte Boot Protocol keyboard report (either confirmed BOOT mode,
     *    or a Boot-subclass keyboard that already sent an 8-byte Boot report despite
     *    stalling SET_PROTOCOL(BOOT), e.g. Keychron Ultra-Link 8K) */
    if (len == 8 && (slot->protocol_mode == HID_PROTOCOL_BOOT || slot->seen_boot_kbd)) {
        mod = report[0];
        bool all_ro = true;
        for (int k = 0; k < 6; k++) {
            uint8_t code = report[2 + k];
            if (code != 1) all_ro = false;
            if (code >= 4 && cnt < MAX_KBD_KEYS) keys_out[cnt++] = code;
        }
        rollover = all_ro;
        *mod_out      = mod;
        *key_cnt_out  = cnt;
        *rollover_out = rollover;
        return true;
    }

    /* 2. Parsed Report-protocol keyboard descriptor (supports arbitrary Report IDs,
     *    6KRO without reserved byte, multi-KRO arrays, and NKRO bitmaps) */
    if (slot->kbd_report_cnt > 0) {
        const g3k_hid_kbd_layout_t *kr = NULL;
        const uint8_t *payload = report;
        uint16_t       pay_len = len;

        /* First match explicit non-zero Report ID (requiring expected payload length) */
        for (uint8_t i = 0; i < slot->kbd_report_cnt; i++) {
            uint16_t min_len = (slot->kbd_reports[i].total_bytes > 0)
                               ? (uint16_t)(1u + slot->kbd_reports[i].total_bytes) : 2u;
            if (slot->kbd_reports[i].report_id != 0 &&
                slot->kbd_reports[i].report_id == report[0] && len >= min_len) {
                kr      = &slot->kbd_reports[i];
                payload = report + 1;
                pay_len = (uint16_t)(len - 1);
                break;
            }
        }
        /* Otherwise match report_id == 0 (no Report ID prefix) */
        if (!kr) {
            for (uint8_t i = 0; i < slot->kbd_report_cnt; i++) {
                if (slot->kbd_reports[i].report_id == 0) {
                    kr      = &slot->kbd_reports[i];
                    payload = report;
                    pay_len = len;
                    break;
                }
            }
        }
        /* Some Boot-subclass wireless receivers stall SET_PROTOCOL(BOOT) yet still emit
         * standard 8-byte Boot keyboard reports [mod, 0x00, k0..k5] with no Report ID. */
        if (!kr && len == 8 && slot->itf_protocol == HID_ITF_PROTOCOL_KEYBOARD) {
            slot->seen_boot_kbd = true;
            mod = report[0];
            bool all_ro = true;
            for (int k = 0; k < 6; k++) {
                uint8_t code = report[2 + k];
                if (code != 1) all_ro = false;
                if (code >= 4 && cnt < MAX_KBD_KEYS) keys_out[cnt++] = code;
            }
            *mod_out      = mod;
            *key_cnt_out  = cnt;
            *rollover_out = all_ro;
            return true;
        }
        if (!kr) {
            /* Non-keyboard report on a shared HID interface (e.g. Consumer Control ID 0x0C) */
            return false;
        }

        if (kr->has_mod) {
            mod = (uint8_t)hid_get_bits_u(payload, pay_len, kr->mod_bit_off, kr->mod_bit_cnt);
        }
        if (kr->has_array) {
            bool all_ro = (kr->arr_count > 0);
            for (uint8_t k = 0; k < kr->arr_count; k++) {
                uint8_t code = (uint8_t)hid_get_bits_u(payload, pay_len,
                                                       (uint16_t)(kr->arr_bit_off + k * 8u), 8);
                if (code != 1) all_ro = false;
                if (code >= 4 && cnt < MAX_KBD_KEYS) keys_out[cnt++] = code;
            }
            if (all_ro) rollover = true;
        }
        if (kr->has_bitmap) {
            for (uint16_t b = 0; b < kr->bmp_bit_cnt; b++) {
                uint16_t bit = (uint16_t)(kr->bmp_bit_off + b);
                uint16_t bi  = (uint16_t)(bit >> 3);
                if (bi >= pay_len) break;
                if ((payload[bi] >> (bit & 7)) & 1u) {
                    uint16_t usage = (uint16_t)(kr->bmp_usage_min + b);
                    if (!kr->has_mod && usage >= 0xE0 && usage <= 0xE7) {
                        mod |= (uint8_t)(1u << (usage - 0xE0));
                    } else if (usage >= 4 && usage <= 0xFF && cnt < MAX_KBD_KEYS) {
                        keys_out[cnt++] = (uint8_t)usage;
                    }
                }
            }
        }

        *mod_out      = mod;
        *key_cnt_out  = cnt;
        *rollover_out = rollover;
        return true;
    }

    /* 3. Legacy fallback if Report Descriptor was unavailable */
    if (len < 8) return false;
    const uint8_t *rep = (len == 9 && report[0] >= 1 && report[0] <= 4) ? (report + 1) : report;
    mod = rep[0];
    bool all_ro = true;
    for (int k = 0; k < 6; k++) {
        uint8_t code = rep[2 + k];
        if (code != 1) all_ro = false;
        if (code >= 4 && cnt < MAX_KBD_KEYS) keys_out[cnt++] = code;
    }
    *mod_out      = mod;
    *key_cnt_out  = cnt;
    *rollover_out = all_ro;
    return true;
}

void tuh_hid_report_failed_cb(uint8_t dev_addr, uint8_t idx, xfer_result_t result)
{
    hid_slot_t *slot = find_hid_slot(dev_addr, idx);
    if (slot) {
        slot->fail_cnt++;
        slot->last_fail = (uint8_t)result;
    }
    ESP_LOGW(TAG, "HID report failed: daddr=%u idx=%u res=%d",
             (unsigned)dev_addr, (unsigned)idx, (int)result);
    if (result != XFER_RESULT_STALLED && result != XFER_RESULT_ABORTED) {
        if (!tuh_hid_receive_report(dev_addr, idx)) {
            ESP_LOGW(TAG, "HID re-arm after fail failed: daddr=%u idx=%u",
                     (unsigned)dev_addr, (unsigned)idx);
        }
    }
}

void tuh_hid_report_received_cb(uint8_t dev_addr, uint8_t idx, const uint8_t *report, uint16_t len)
{
    hid_slot_t *slot = find_hid_slot(dev_addr, idx);
    if (!slot || !report || len == 0) {
        if (slot) tuh_hid_receive_report(dev_addr, idx);
        return;
    }

    slot->rx_cnt++;
    slot->last_len = len;
    uint16_t cp = (len < sizeof(slot->last_raw)) ? len : (uint16_t)sizeof(slot->last_raw);
    memcpy(slot->last_raw, report, cp);

    if (slot->kind == HID_KIND_KEYBOARD || slot->kind == HID_KIND_SCANNER) {
        uint8_t mod = 0;
        uint8_t cur_keys[MAX_KBD_KEYS];
        memset(cur_keys, 0, sizeof(cur_keys));
        int  cur_cnt  = 0;
        bool rollover = false;

        if (!decode_kbd_report(slot, report, len, &mod, cur_keys, &cur_cnt, &rollover)) {
            ESP_LOGD(TAG, "HID kbd ignored: idx=%u len=%u b0=0x%02X b1=0x%02X",
                     (unsigned)idx, (unsigned)len, (unsigned)report[0],
                     (unsigned)(len > 1 ? report[1] : 0));
            tuh_hid_receive_report(dev_addr, idx);
            return;
        }
        if (rollover) {
            tuh_hid_receive_report(dev_addr, idx);
            return;
        }

        /* Wake Tab5 if a modifier key is newly pressed while asleep */
        if ((mod & ~slot->prev_mod) != 0) {
            hal_power_wake_if_asleep();
        }
        slot->prev_mod = mod;

        /* Reserve Alt+Z (menu), Alt+Q (exit), and Alt+P / PrintScreen (screenshot) even during raw capture */
        bool has_local_chord = false;
        bool has_alt = (mod & (HAL_MOD_LALT | HAL_MOD_RALT)) != 0;
        for (int k = 0; k < cur_cnt; k++) {
            uint8_t kc = cur_keys[k];
            if (kc == 0x46 || (has_alt && (kc == 0x1D || kc == 0x14 || kc == 0x13))) {
                has_local_chord = true;
                break;
            }
        }
        uint8_t raw6[6] = {0};
        for (int k = 0; k < cur_cnt && k < 6; k++) raw6[k] = cur_keys[k];
        if (!has_local_chord && hal_input_dispatch_raw_kbd(mod, raw6, false)) {
            memcpy(slot->prev_keys, cur_keys, MAX_KBD_KEYS);
            slot->rep_code    = 0;
            slot->rep_next_us = 0;
            tuh_hid_receive_report(dev_addr, idx);
            return;
        }

        uint8_t newest_code = 0;
        bool rep_still_down = false;

        for (int k = 0; k < cur_cnt; k++) {
            uint8_t code = cur_keys[k];
            if (code == 0 || code == 1) continue;
            if (code == slot->rep_code) rep_still_down = true;
            bool was_down = false;
            for (int p = 0; p < MAX_KBD_KEYS; p++) {
                if (slot->prev_keys[p] == code) {
                    was_down = true;
                    break;
                }
            }
            if (!was_down) {
                hal_input_push_hid_key(mod, code);
                newest_code = code;
            }
        }
        memcpy(slot->prev_keys, cur_keys, MAX_KBD_KEYS);

        if (slot->kind == HID_KIND_KEYBOARD) {
            if (newest_code != 0) {
                slot->rep_mod     = mod;
                slot->rep_code    = newest_code;
                slot->rep_next_us = esp_timer_get_time() + HID_REPEAT_DELAY_US;
            } else if (!rep_still_down) {
                slot->rep_code    = 0;
                slot->rep_next_us = 0;
            } else {
                slot->rep_mod     = mod;
            }
        }
    } else if (slot->kind == HID_KIND_MOUSE && len >= 3) {
        const g3k_hid_mouse_layout_t *mr = &slot->mouse_report;
        bool use_report_desc = false;
        if (mr->valid) {
            if (slot->protocol_mode == HID_PROTOCOL_REPORT) {
                if (mr->report_id == 0 || (len >= 2 && report[0] == mr->report_id)) {
                    use_report_desc = true;
                } else {
                    /* Ignore unrelated Report IDs on a shared mouse interface */
                    tuh_hid_receive_report(dev_addr, idx);
                    return;
                }
            } else if (mr->report_id != 0 && report[0] == mr->report_id &&
                       len > 4 && len == (uint16_t)(1u + mr->total_bytes)) {
                /* Some receivers send an initial Report-protocol packet even after SET_PROTOCOL(BOOT) */
                use_report_desc = true;
            }
        }

        uint8_t btns = 0;
        int8_t  dx = 0, dy = 0, wh = 0;
        if (use_report_desc) {
            const uint8_t *pay = (mr->report_id != 0) ? (report + 1) : report;
            uint16_t       plen = (mr->report_id != 0) ? (uint16_t)(len - 1) : len;
            if (mr->btn_bit_cnt > 0) {
                btns = (uint8_t)(hid_get_bits_u(pay, plen, mr->btn_bit_off, mr->btn_bit_cnt) & 0x07u);
            }
            if (mr->has_xy) {
                dx = clamp_i8(hid_get_bits_s(pay, plen, mr->x_bit_off, mr->x_bit_size));
                dy = clamp_i8(hid_get_bits_s(pay, plen, mr->y_bit_off, mr->y_bit_size));
            }
            if (mr->has_wheel) {
                wh = clamp_i8(hid_get_bits_s(pay, plen, mr->wheel_bit_off, mr->wheel_bit_size));
            }
        } else {
            btns = report[0] & 0x07;
            dx   = (int8_t)report[1];
            dy   = (int8_t)report[2];
            wh   = (len >= 4) ? (int8_t)report[3] : 0;
        }
        if (!hal_input_dispatch_raw_mouse(btns, dx, dy, wh)) {
            hal_input_push_mouse(dx, dy, (btns & 0x01) != 0, wh);
        }
    } else if (slot->kind == HID_KIND_GAMEPAD && len > 0) {
        uint16_t vid = 0, pid = 0;
        tuh_vid_pid_get(dev_addr, &vid, &pid);
        parse_hid_gamepad_report(vid, pid, report, len);
    }

    tuh_hid_receive_report(dev_addr, idx);
}

/* ==================== USB-Serial (TinyUSB CDC-ACM / CH34x / CP210x / FTDI / PL2303) ==================== */
static SemaphoreHandle_t      s_ser_mtx      = NULL;
static volatile int           s_ser_idx      = -1;
static volatile bool          s_ser_open     = false;
static volatile uint32_t      s_ser_gen      = 0;
static uint16_t               s_ser_vid      = 0;
static uint16_t               s_ser_pid      = 0;
static hal_usb_serial_rx_cb_t s_ser_rx_cb    = NULL;
static void                  *s_ser_rx_ctx   = NULL;

static void update_serial_periph_count(void)
{
    uint8_t cnt = 0;
    for (uint8_t i = 0; i < CFG_TUH_CDC; i++) {
        if (tuh_cdc_mounted(i)) cnt++;
    }
    g3k_state_lock();
    g3k_state_get()->periph.serial_count = cnt;
    g3k_state_update_periph_mask(&g3k_state_get()->periph);
    g3k_state_unlock();
}

void tuh_cdc_mount_cb(uint8_t idx)
{
    tuh_itf_info_t info = {0};
    uint16_t vid = 0, pid = 0;
    if (tuh_cdc_itf_get_info(idx, &info)) {
        tuh_vid_pid_get(info.daddr, &vid, &pid);
    }

    if (s_ser_idx < 0) {
        s_ser_idx = (int)idx;
        s_ser_vid = vid;
        s_ser_pid = pid;
    }
    s_ser_gen++;
    update_serial_periph_count();

    ESP_LOGI(TAG, "USB-Serial mounted: idx=%u daddr=%u VID=0x%04X PID=0x%04X",
             (unsigned)idx, (unsigned)info.daddr, (unsigned)vid, (unsigned)pid);
}

void tuh_cdc_umount_cb(uint8_t idx)
{
    ESP_LOGI(TAG, "USB-Serial unmounted: idx=%u", (unsigned)idx);
    if (s_ser_idx == (int)idx) {
        s_ser_open = false;
        s_ser_idx  = -1;
        s_ser_vid  = 0;
        s_ser_pid  = 0;
        /* Pick another mounted CDC interface if present */
        for (uint8_t i = 0; i < CFG_TUH_CDC; i++) {
            if (i != idx && tuh_cdc_mounted(i)) {
                tuh_itf_info_t info = {0};
                s_ser_idx = (int)i;
                if (tuh_cdc_itf_get_info(i, &info)) {
                    tuh_vid_pid_get(info.daddr, &s_ser_vid, &s_ser_pid);
                }
                break;
            }
        }
    }
    s_ser_gen++;
    update_serial_periph_count();
}

void tuh_cdc_rx_cb(uint8_t idx)
{
    uint8_t buf[256];
    uint32_t avail = tuh_cdc_read_available(idx);
    while (avail > 0) {
        uint32_t got = tuh_cdc_read(idx, buf, sizeof(buf));
        if (got == 0) break;
        if (s_ser_open && (int)idx == s_ser_idx && s_ser_rx_cb) {
            s_ser_rx_cb(buf, got, s_ser_rx_ctx);
        }
        avail = tuh_cdc_read_available(idx);
    }
}

esp_err_t hal_usb_serial_open(uint32_t baudrate, uint8_t data_bits, uint8_t parity, uint8_t stop_bits)
{
    if (s_ser_mtx) xSemaphoreTake(s_ser_mtx, pdMS_TO_TICKS(500));

    int idx = s_ser_idx;
    if (idx < 0 || !tuh_cdc_mounted((uint8_t)idx)) {
        idx = -1;
        for (uint8_t i = 0; i < CFG_TUH_CDC; i++) {
            if (tuh_cdc_mounted(i)) { idx = (int)i; break; }
        }
    }
    if (idx < 0) {
        if (s_ser_mtx) xSemaphoreGive(s_ser_mtx);
        return ESP_ERR_NOT_FOUND;
    }

    s_ser_idx = idx;
    tuh_itf_info_t info = {0};
    if (tuh_cdc_itf_get_info((uint8_t)idx, &info)) {
        tuh_vid_pid_get(info.daddr, &s_ser_vid, &s_ser_pid);
    }

    cdc_line_coding_t lc = {
        .bit_rate  = baudrate,
        .stop_bits = stop_bits, /* 0=1 stop, 1=1.5, 2=2 */
        .parity    = parity,    /* 0=None, 1=Odd, 2=Even */
        .data_bits = data_bits,
    };
    xfer_result_t r1 = tuh_cdc_set_line_coding_sync((uint8_t)idx, &lc);
    xfer_result_t r2 = tuh_cdc_connect_sync((uint8_t)idx);
    tuh_cdc_read_clear((uint8_t)idx);

    s_ser_open = true;
    if (s_ser_mtx) xSemaphoreGive(s_ser_mtx);

    ESP_LOGI(TAG, "USB-Serial opened: idx=%d %04X:%04X @ %lu %uN%u (lc=%d dtr=%d)",
             idx, (unsigned)s_ser_vid, (unsigned)s_ser_pid,
             (unsigned long)baudrate, (unsigned)data_bits, (unsigned)(stop_bits ? 2 : 1),
             (int)r1, (int)r2);
    return ESP_OK;
}

void hal_usb_serial_close(void)
{
    if (s_ser_mtx) xSemaphoreTake(s_ser_mtx, pdMS_TO_TICKS(500));
    s_ser_open = false;
    if (s_ser_mtx) xSemaphoreGive(s_ser_mtx);
}

bool hal_usb_serial_is_open(void)
{
    return s_ser_open && s_ser_idx >= 0 && tuh_cdc_mounted((uint8_t)s_ser_idx);
}

bool hal_usb_serial_is_present(void)
{
    if (s_ser_idx >= 0 && tuh_cdc_mounted((uint8_t)s_ser_idx)) return true;
    for (uint8_t i = 0; i < CFG_TUH_CDC; i++) {
        if (tuh_cdc_mounted(i)) return true;
    }
    return false;
}

uint32_t hal_usb_serial_generation(void)
{
    return s_ser_gen;
}

bool hal_usb_serial_get_vid_pid(uint16_t *vid, uint16_t *pid)
{
    if (!hal_usb_serial_is_present()) return false;
    if (vid) *vid = s_ser_vid;
    if (pid) *pid = s_ser_pid;
    return true;
}

esp_err_t hal_usb_serial_write(const uint8_t *data, size_t len)
{
    if (!data || len == 0) return ESP_ERR_INVALID_ARG;
    if (!hal_usb_serial_is_open()) return ESP_ERR_INVALID_STATE;

    if (s_ser_mtx) xSemaphoreTake(s_ser_mtx, pdMS_TO_TICKS(200));
    if (!hal_usb_serial_is_open()) {
        if (s_ser_mtx) xSemaphoreGive(s_ser_mtx);
        return ESP_ERR_INVALID_STATE;
    }

    uint8_t idx = (uint8_t)s_ser_idx;
    size_t sent = 0;
    int64_t deadline = esp_timer_get_time() + 500000LL;
    while (sent < len && tuh_cdc_mounted(idx)) {
        uint32_t n = tuh_cdc_write(idx, data + sent, (uint32_t)(len - sent));
        if (n > 0) {
            sent += n;
            tuh_cdc_write_flush(idx);
        } else {
            tuh_cdc_write_flush(idx);
            if (esp_timer_get_time() >= deadline) break;
            vTaskDelay(pdMS_TO_TICKS(2));
        }
    }

    if (s_ser_mtx) xSemaphoreGive(s_ser_mtx);
    return (sent == len) ? ESP_OK : ESP_ERR_TIMEOUT;
}

void hal_usb_serial_set_rx_cb(hal_usb_serial_rx_cb_t cb, void *ctx)
{
    s_ser_rx_cb  = cb;
    s_ser_rx_ctx = ctx;
}

/* ==================== UVC Video (TinyUSB UVC Host Class Driver) ==================== */
bool     hal_usb_uvc_is_present(void)   { return tusb_uvc_is_present(); }
bool     hal_usb_uvc_is_streaming(void) { return tusb_uvc_is_streaming(); }
uint32_t hal_usb_uvc_generation(void)   { return tusb_uvc_generation(); }

size_t hal_usb_uvc_get_modes(hal_usb_uvc_mode_t *out, size_t max_count)
{
    return tusb_uvc_get_modes(out, max_count);
}

esp_err_t hal_usb_uvc_start(uint16_t width, uint16_t height, uint8_t fps, hal_usb_uvc_frame_cb_t cb, void *ctx)
{
    return tusb_uvc_start(width, height, fps, cb, ctx);
}

void hal_usb_uvc_stop(void)
{
    tusb_uvc_stop();
}

void hal_usb_debug_dump(void)
{
    bool conn = hcd_port_connect_status(G3K_TUH_RHPORT);
    tusb_speed_t sp = hcd_port_speed_get(G3K_TUH_RHPORT);
    printf("@USB rhport=%d conn=%d speed=%s\n", G3K_TUH_RHPORT, (int)conn, speed_str(sp));
    for (uint8_t d = 1; d <= CFG_TUH_DEVICE_MAX; d++) {
        if (tuh_mounted(d)) {
            uint16_t vid = 0, pid = 0;
            tuh_vid_pid_get(d, &vid, &pid);
            printf("@USB_DEV daddr=%u VID=0x%04X PID=0x%04X\n", (unsigned)d, (unsigned)vid, (unsigned)pid);
        }
    }
    for (int i = 0; i < MAX_HID_SLOTS; i++) {
        const hid_slot_t *s = &s_hid_slots[i];
        if (!s->in_use) continue;
        printf("@USB_HID slot=%d daddr=%u idx=%u kind=%d mode=%s ready=%d rx=%lu fail=%lu(%u) last_len=%u raw=%02X %02X %02X %02X %02X %02X %02X %02X\n",
               i, (unsigned)s->daddr, (unsigned)s->idx, (int)s->kind,
               s->protocol_mode == HID_PROTOCOL_BOOT ? "BOOT" : "REPORT",
               (int)tuh_hid_receive_ready(s->daddr, s->idx),
               (unsigned long)s->rx_cnt, (unsigned long)s->fail_cnt, (unsigned)s->last_fail,
               (unsigned)s->last_len,
               (unsigned)s->last_raw[0], (unsigned)s->last_raw[1],
               (unsigned)s->last_raw[2], (unsigned)s->last_raw[3],
               (unsigned)s->last_raw[4], (unsigned)s->last_raw[5],
               (unsigned)s->last_raw[6], (unsigned)s->last_raw[7]);
    }
}

/* ==================== TinyUSB Host Task & Master Init ==================== */
static void tusb_host_task(void *arg)
{
    (void)arg;
    const tusb_rhport_init_t rh_init = {
        .role  = TUSB_ROLE_HOST,
        .speed = TUSB_SPEED_HIGH,
    };
    if (!tuh_rhport_init(G3K_TUH_RHPORT, &rh_init)) {
        ESP_LOGE(TAG, "tuh_rhport_init(port %d) failed", G3K_TUH_RHPORT);
        vTaskDelete(NULL);
        return;
    }
    ESP_LOGI(TAG, "TinyUSB Host running on RHPort %d (OTG_HS + DMA + Hub TT + HID + Gamepad + Serial + UVC)",
             G3K_TUH_RHPORT);

    while (1) {
        tuh_task();
    }
}

esp_err_t hal_usb_init(void)
{
    if (!s_ser_mtx) s_ser_mtx = xSemaphoreCreateMutex();

    /* Power Tab5 USB-A High-Speed Host VBUS */
    esp_err_t err = bsp_feature_enable(BSP_FEATURE_USB, true);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "BSP_FEATURE_USB enable failed: %s", esp_err_to_name(err));
        return err;
    }
    vTaskDelay(pdMS_TO_TICKS(50));

    /* Configure ESP32-P4 UTMI High-Speed PHY for OTG_HS (TinyUSB Port 1) */
    usb_phy_config_t phy_conf = {
        .controller = USB_PHY_CTRL_OTG,
        .target     = USB_PHY_TARGET_UTMI,
        .otg_mode   = USB_OTG_MODE_HOST,
        .otg_speed  = USB_PHY_SPEED_HIGH,
    };
    err = usb_new_phy(&phy_conf, &s_phy_hdl);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "usb_new_phy(UTMI) failed: %s", esp_err_to_name(err));
        return err;
    }

    xTaskCreate(tusb_host_task, "tusb_host", 6144, NULL, 10, NULL);
    xTaskCreate(hid_repeat_task, "hid_rep", 2560, NULL, 5, NULL);

    ESP_LOGI(TAG, "TinyUSB Host initialized (USB-A HS + Hub TT + HID + Gamepad[XInput/Switch/HID] + Serial + UVC)");
    return ESP_OK;
}
