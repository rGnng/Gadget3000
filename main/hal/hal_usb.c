#include "hal/hal_usb.h"
#include "hal/hal_input.h"
#include "core/sys_state.h"
#include "app_config.h"

#include <string.h>
#include <strings.h>
#include <ctype.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "bsp/esp-bsp.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "usb/usb_host.h"
#include "usb/hid_host.h"
#include "usb/hid_usage_keyboard.h"
#include "usb/hid_usage_mouse.h"
#include "usb/cdc_acm_host.h"
#include "usb/vcp_ch34x.h"
#include "usb/vcp_cp210x.h"
#include "usb/vcp_ftdi.h"
#include "usb/uvc_host.h"
#if CONFIG_IDF_TARGET_ESP32P4
#include "hal/usb_serial_jtag_ll.h"
#include "hal/usb_wrap_ll.h"
#include "soc/usb_wrap_struct.h"
#endif

static const char *TAG = "hal_usb";

/* ---------- HID Tracking (Keyboard, Scanner, Mouse, Gamepad) ---------- */
typedef enum {
    HID_KIND_NONE = 0,
    HID_KIND_KEYBOARD,
    HID_KIND_SCANNER,
    HID_KIND_MOUSE,
    HID_KIND_GAMEPAD,
} hid_kind_t;

#define MAX_HID_SLOTS 8

typedef struct {
    bool in_use;
    hid_host_device_handle_t handle;
    hid_kind_t kind;
    uint8_t prev_keys[6];
    uint8_t rep_mod;
    uint8_t rep_code;
    int64_t rep_next_us;
} hid_slot_t;

#define HID_REPEAT_DELAY_US   380000LL
#define HID_REPEAT_PERIOD_US   65000LL

typedef enum {
    HID_EV_CONNECTED = 0,
    HID_EV_DISCONNECTED,
} hid_ev_type_t;

typedef struct {
    hid_ev_type_t            type;
    hid_host_device_handle_t handle;
} hid_worker_ev_t;

static hid_slot_t    s_hid_slots[MAX_HID_SLOTS];
static QueueHandle_t s_hid_ev_q = NULL;

static void hid_repeat_task(void *arg)
{
    (void)arg;
    while (1) {
        vTaskDelay(pdMS_TO_TICKS(15));
        int64_t now = esp_timer_get_time();
        for (int i = 0; i < MAX_HID_SLOTS; i++) {
            hid_slot_t *slot = &s_hid_slots[i];
            if (!slot->in_use || slot->kind != HID_KIND_KEYBOARD) continue;
            uint8_t code = slot->rep_code;
            uint8_t mod  = slot->rep_mod;
            int64_t next = slot->rep_next_us;
            if (code != 0 && next > 0 && now >= next) {
                /* Verify key is still held */
                bool still_held = false;
                for (int k = 0; k < 6; k++) {
                    if (slot->prev_keys[k] == code) { still_held = true; break; }
                }
                if (still_held) {
                    slot->rep_next_us = now + HID_REPEAT_PERIOD_US;
                    hal_input_push_hid_repeat(mod, code);
                } else {
                    slot->rep_code = 0;
                    slot->rep_next_us = 0;
                }
            }
        }
    }
}

static bool wstr_contains_ci(const wchar_t *ws, const char *needle)
{
    if (!ws || !needle) return false;
    char ascii[64];
    size_t i = 0;
    for (; i < sizeof(ascii) - 1 && ws[i] != 0; i++) {
        ascii[i] = (char)(ws[i] & 0x7F);
    }
    ascii[i] = '\0';
    size_t nlen = strlen(needle);
    if (nlen == 0 || i < nlen) return false;
    for (size_t pos = 0; pos <= i - nlen; pos++) {
        if (strncasecmp(&ascii[pos], needle, nlen) == 0) return true;
    }
    return false;
}

static bool report_desc_is_gamepad(const uint8_t *desc, size_t len)
{
    /* Look for Usage Page Generic Desktop (0x05 0x01) + Usage Joystick (0x09 0x04) or Gamepad (0x09 0x05) */
    if (!desc || len < 4) return false;
    for (size_t i = 0; i + 3 < len; i++) {
        if (desc[i] == 0x05 && desc[i + 1] == 0x01 &&
            desc[i + 2] == 0x09 && (desc[i + 3] == 0x04 || desc[i + 3] == 0x05)) {
            return true;
        }
    }
    return false;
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
    g3k_state_lock();
    g3k_peripherals_t *p = &g3k_state_get()->periph;
    p->keyboard_count = kbd;
    p->scanner_count  = scn;
    p->mouse_count    = mse;
    p->gamepad_count  = pad;
    g3k_state_update_periph_mask(p);
    g3k_state_unlock();
}

static hid_slot_t *find_hid_slot(hid_host_device_handle_t h)
{
    for (int i = 0; i < MAX_HID_SLOTS; i++) {
        if (s_hid_slots[i].in_use && s_hid_slots[i].handle == h) return &s_hid_slots[i];
    }
    return NULL;
}

static void hid_iface_cb(hid_host_device_handle_t h, const hid_host_interface_event_t ev, void *arg)
{
    (void)arg;
    hid_slot_t *slot = find_hid_slot(h);

    if (ev == HID_HOST_INTERFACE_EVENT_INPUT_REPORT) {
        if (!slot) return;
        uint8_t data[64] = {0};
        size_t len = 0;
        if (hid_host_device_get_raw_input_report_data(h, data, sizeof(data), &len) != ESP_OK || len == 0) {
            return;
        }
        if ((slot->kind == HID_KIND_KEYBOARD || slot->kind == HID_KIND_SCANNER) && len >= 8) {
            /* Support both standard 8-byte boot reports and 9-byte Report-ID-prefixed reports */
            const uint8_t *rep = (len == 9 && data[0] >= 1 && data[0] <= 4) ? (data + 1) : data;
            uint8_t mod = rep[0];
            uint8_t newest_code = 0;
            bool rep_still_down = false;
            for (int k = 0; k < 6; k++) {
                uint8_t code = rep[2 + k];
                if (code == 0 || code == 1) continue;
                if (code == slot->rep_code) rep_still_down = true;
                bool was_down = false;
                for (int p = 0; p < 6; p++) {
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
            memcpy(slot->prev_keys, &rep[2], 6);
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
            bool left = (data[0] & 0x01) != 0;
            int8_t dx = (int8_t)data[1];
            int8_t dy = (int8_t)data[2];
            int8_t wh = (len >= 4) ? (int8_t)data[3] : 0;
            hal_input_push_mouse(dx, dy, left, wh);
        }
    } else if (ev == HID_HOST_INTERFACE_EVENT_DISCONNECTED) {
        /* Immediately stop key repeat & free slot; defer hid_host_device_close() to worker task
         * and ALWAYS forward even if slot==NULL so WAIT_USER_DELETION never leaks a USB handle! */
        if (slot) {
            ESP_LOGI(TAG, "HID disconnected (kind=%d)", (int)slot->kind);
            memset(slot, 0, sizeof(*slot));
            update_hid_counts();
        }
        if (s_hid_ev_q) {
            hid_worker_ev_t wev = { .type = HID_EV_DISCONNECTED, .handle = h };
            xQueueSend(s_hid_ev_q, &wev, 0);
        }
    } else if (ev == HID_HOST_INTERFACE_EVENT_TRANSFER_ERROR) {
        if (slot) {
            slot->rep_code = 0;
            slot->rep_next_us = 0;
        }
    }
}

static void hid_driver_cb(hid_host_device_handle_t h, const hid_host_driver_event_t ev, void *arg)
{
    (void)arg;
    if (ev != HID_HOST_DRIVER_EVENT_CONNECTED || !s_hid_ev_q) return;
    /* NEVER call open/close/get_report_descriptor on hid_host_task (deadlocks control xfers) */
    hid_worker_ev_t wev = { .type = HID_EV_CONNECTED, .handle = h };
    xQueueSend(s_hid_ev_q, &wev, 0);
}

static void hid_handle_connected(hid_host_device_handle_t h)
{
    hid_host_dev_params_t params = {0};
    if (hid_host_device_get_params(h, &params) != ESP_OK) return;

    hid_host_dev_info_t info = {0};
    hid_host_get_device_info(h, &info);

    hid_kind_t kind = HID_KIND_NONE;
    if (params.proto == HID_PROTOCOL_KEYBOARD) {
        if (wstr_contains_ci(info.iProduct, "scanner") ||
            wstr_contains_ci(info.iProduct, "barcode") ||
            wstr_contains_ci(info.iManufacturer, "honeywell") ||
            wstr_contains_ci(info.iManufacturer, "symbol") ||
            wstr_contains_ci(info.iManufacturer, "datalogic") ||
            wstr_contains_ci(info.iManufacturer, "zebra")) {
            kind = HID_KIND_SCANNER;
        } else {
            kind = HID_KIND_KEYBOARD;
        }
    } else if (params.proto == HID_PROTOCOL_MOUSE) {
        kind = HID_KIND_MOUSE;
    } else {
        /* Inspect report descriptor only with NULL callback so close() removes iface immediately
         * in one step without entering WAIT_USER_DELETION! */
        hid_host_device_config_t probe_cfg = { .callback = NULL, .callback_arg = NULL };
        if (hid_host_device_open(h, &probe_cfg) != ESP_OK) return;
        size_t rlen = 0;
        uint8_t *rdesc = hid_host_get_report_descriptor(h, &rlen);
        bool is_pad = report_desc_is_gamepad(rdesc, rlen);
        if (!is_pad) {
            /* Leave non-gamepad auxiliary interfaces (e.g. consumer/VIA) closed cleanly */
            hid_host_device_close(h);
            return;
        }
        kind = HID_KIND_GAMEPAD;
        /* Gamepad already opened cleanly; allocate slot without needing input callback */
        hid_slot_t *slot = NULL;
        for (int i = 0; i < MAX_HID_SLOTS; i++) {
            if (!s_hid_slots[i].in_use) { slot = &s_hid_slots[i]; break; }
        }
        if (!slot) {
            hid_host_device_close(h);
            return;
        }
        memset(slot, 0, sizeof(*slot));
        slot->in_use = true;
        slot->handle = h;
        slot->kind   = kind;
        ESP_LOGI(TAG, "HID connected: VID=0x%04X PID=0x%04X kind=%d", info.VID, info.PID, (int)kind);
        update_hid_counts();
        return;
    }

    hid_host_device_config_t dcfg = {
        .callback = hid_iface_cb,
        .callback_arg = NULL,
    };
    if (hid_host_device_open(h, &dcfg) != ESP_OK) {
        ESP_LOGW(TAG, "hid_host_device_open failed (addr=%u iface=%u)", params.addr, params.iface_num);
        return;
    }

    hid_slot_t *slot = NULL;
    for (int i = 0; i < MAX_HID_SLOTS; i++) {
        if (!s_hid_slots[i].in_use) {
            slot = &s_hid_slots[i];
            break;
        }
    }
    if (!slot) {
        hid_host_device_close(h);
        return;
    }

    memset(slot, 0, sizeof(*slot));
    slot->in_use = true;
    slot->handle = h;
    slot->kind   = kind;

    if (hid_host_device_start(h) != ESP_OK) {
        ESP_LOGW(TAG, "hid_host_device_start failed (addr=%u iface=%u)", params.addr, params.iface_num);
        memset(slot, 0, sizeof(*slot));
        hid_host_device_close(h);
        return;
    }

    ESP_LOGI(TAG, "HID connected: VID=0x%04X PID=0x%04X kind=%d (addr=%u iface=%u)",
             info.VID, info.PID, (int)kind, params.addr, params.iface_num);
    update_hid_counts();
}

static void hid_worker_task(void *arg)
{
    (void)arg;
    hid_worker_ev_t ev;
    while (1) {
        if (xQueueReceive(s_hid_ev_q, &ev, portMAX_DELAY) != pdTRUE) continue;
        if (ev.type == HID_EV_CONNECTED) {
            hid_handle_connected(ev.handle);
        } else if (ev.type == HID_EV_DISCONNECTED) {
            esp_err_t err = hid_host_device_close(ev.handle);
            ESP_LOGI(TAG, "HID interface closed (%s)", esp_err_to_name(err));
        }
    }
}

/* ---------- USB-to-RS232 / TTL (CDC-ACM + CP210x + CH34x + FTDI) ---------- */
static cdc_acm_dev_hdl_t s_serial_hdl = NULL;
static volatile bool s_serial_present = false;
static uint16_t s_serial_vid = 0;
static uint16_t s_serial_pid = 0;
static hal_usb_serial_rx_cb_t s_serial_rx_cb = NULL;
static void *s_serial_rx_ctx = NULL;

static bool is_known_serial_vid(uint16_t vid)
{
    return (vid == SILICON_LABS_VID ||
            vid == NANJING_QINHENG_MICROE_VID ||
            vid == FTDI_VID ||
            vid == 0x067B /* Prolific */ ||
            vid == 0x303A /* Espressif USB JTAG/CDC */ ||
            vid == 0x2341 /* Arduino */ ||
            vid == 0x2E8A /* RP2040 */);
}

static void cdc_new_dev_cb(usb_device_handle_t usb_dev)
{
    const usb_device_desc_t *dd = NULL;
    if (usb_host_get_device_descriptor(usb_dev, &dd) != ESP_OK || !dd) return;

    bool is_cdc = (dd->bDeviceClass == USB_CLASS_COMM || dd->bDeviceClass == USB_CLASS_MISC);
    if (is_known_serial_vid(dd->idVendor) || is_cdc) {
        /* Exclude pure UVC cameras by checking known serial VIDs or CDC class */
        if (dd->bDeviceClass == USB_CLASS_COMM || is_known_serial_vid(dd->idVendor)) {
            s_serial_vid = dd->idVendor;
            s_serial_pid = dd->idProduct;
            s_serial_present = true;
            g3k_state_lock();
            g3k_state_get()->periph.serial_count = 1;
            g3k_state_update_periph_mask(&g3k_state_get()->periph);
            g3k_state_unlock();
            ESP_LOGI(TAG, "USB-Serial device detected: %04X:%04X", s_serial_vid, s_serial_pid);
        }
    }
}

static bool serial_data_cb(const uint8_t *data, size_t data_len, void *arg)
{
    (void)arg;
    if (s_serial_rx_cb && data && data_len > 0) {
        s_serial_rx_cb(data, data_len, s_serial_rx_ctx);
    }
    return true;
}

static void serial_event_cb(const cdc_acm_host_dev_event_data_t *event, void *user_ctx)
{
    (void)user_ctx;
    if (event->type == CDC_ACM_HOST_DEVICE_DISCONNECTED) {
        ESP_LOGI(TAG, "USB-Serial disconnected");
        cdc_acm_host_close(event->data.cdc_hdl);
        s_serial_hdl = NULL;
        s_serial_present = false;
        g3k_state_lock();
        g3k_state_get()->periph.serial_count = 0;
        g3k_state_update_periph_mask(&g3k_state_get()->periph);
        g3k_state_unlock();
    }
}

esp_err_t hal_usb_serial_open(uint32_t baudrate, uint8_t data_bits, uint8_t parity, uint8_t stop_bits)
{
    if (s_serial_hdl) {
        hal_usb_serial_close();
    }

    const cdc_acm_host_device_config_t dev_cfg = {
        .connection_timeout_ms = 25,
        .out_buffer_size = 512,
        .in_buffer_size = 512,
        .event_cb = serial_event_cb,
        .data_cb = serial_data_cb,
        .user_arg = NULL,
    };
    cdc_acm_host_device_config_t ftdi_cfg = dev_cfg;
    ftdi_cfg.in_buffer_size = 0;

    esp_err_t err = ESP_ERR_NOT_FOUND;

    /* Try VCP drivers first (CP210x, CH34x, FTDI), then standard CDC-ACM */
    if (err != ESP_OK) err = cp210x_vcp_open(CP210X_PID_AUTO, 0, &dev_cfg, &s_serial_hdl);
    if (err != ESP_OK) err = ch34x_vcp_open(CH34X_PID_AUTO, 0, &dev_cfg, &s_serial_hdl);
    if (err != ESP_OK) err = ftdi_vcp_open(FTDI_PID_AUTO, 0, &ftdi_cfg, &s_serial_hdl);
    if (err != ESP_OK) err = cdc_acm_host_open(CDC_HOST_ANY_VID, CDC_HOST_ANY_PID, 0, &dev_cfg, &s_serial_hdl);

    if (err != ESP_OK || !s_serial_hdl) {
        s_serial_hdl = NULL;
        return err;
    }

    cdc_acm_line_coding_t lc = {
        .dwDTERate   = baudrate,
        .bCharFormat = stop_bits, /* 0=1 stop, 2=2 stop */
        .bParityType = parity,    /* 0=None, 1=Odd, 2=Even */
        .bDataBits   = data_bits,
    };
    cdc_acm_host_line_coding_set(s_serial_hdl, &lc);
    cdc_acm_host_set_control_line_state(s_serial_hdl, true, true);

    s_serial_present = true;
    g3k_state_lock();
    g3k_state_get()->periph.serial_count = 1;
    g3k_state_update_periph_mask(&g3k_state_get()->periph);
    g3k_state_unlock();

    ESP_LOGI(TAG, "USB-Serial opened @ %lu bps", (unsigned long)baudrate);
    return ESP_OK;
}

void hal_usb_serial_close(void)
{
    if (s_serial_hdl) {
        cdc_acm_host_close(s_serial_hdl);
        s_serial_hdl = NULL;
    }
}

bool hal_usb_serial_is_open(void)    { return s_serial_hdl != NULL; }
bool hal_usb_serial_is_present(void) { return s_serial_present || s_serial_hdl != NULL; }

esp_err_t hal_usb_serial_write(const uint8_t *data, size_t len)
{
    if (!s_serial_hdl || !data || len == 0) return ESP_ERR_INVALID_STATE;
    return cdc_acm_host_data_tx_blocking(s_serial_hdl, data, len, 500);
}

void hal_usb_serial_set_rx_cb(hal_usb_serial_rx_cb_t cb, void *ctx)
{
    s_serial_rx_cb = cb;
    s_serial_rx_ctx = ctx;
}

/* ---------- USB Video Class (UVC) ---------- */
static uvc_host_stream_hdl_t s_uvc_stream = NULL;
static volatile bool s_uvc_present = false;
static volatile bool s_uvc_streaming = false;
static volatile uint32_t s_uvc_gen = 0;
static uint8_t s_uvc_dev_addr = 0;
static uint8_t s_uvc_stream_idx = 0;
static hal_usb_uvc_frame_cb_t s_uvc_frame_cb = NULL;
static void *s_uvc_frame_ctx = NULL;
static hal_usb_uvc_mode_t s_uvc_modes[HAL_USB_UVC_MAX_MODES];
static size_t s_uvc_mode_cnt = 0;

static uint8_t uvc_best_fps(const uvc_host_frame_info_t *fi)
{
    uint32_t best_le30 = 0;
    uint32_t min_fps   = 0;

    if (fi->interval_type > 0) {
        size_t n = fi->interval_type;
        if (n > CONFIG_UVC_INTERVAL_ARRAY_SIZE) n = CONFIG_UVC_INTERVAL_ARRAY_SIZE;
        for (size_t i = 0; i < n; i++) {
            uint32_t iv = fi->interval[i];
            if (iv == 0) continue;
            uint32_t fps = (10000000U + iv / 2U) / iv;
            if (fps == 0) fps = 1;
            if (fps <= 30 && fps > best_le30) best_le30 = fps;
            if (min_fps == 0 || fps < min_fps) min_fps = fps;
        }
    } else if (fi->interval_min > 0) {
        uint32_t fmax = (10000000U + fi->interval_min / 2U) / fi->interval_min;
        uint32_t fmin = fi->interval_max > 0 ? (10000000U + fi->interval_max / 2U) / fi->interval_max : fmax;
        if (fmax >= 30 && fmin <= 30) best_le30 = 30;
        else if (fmax < 30)           best_le30 = fmax;
        else                          min_fps   = fmin;
    }

    if (best_le30 == 0 && fi->default_interval > 0) {
        uint32_t dfps = (10000000U + fi->default_interval / 2U) / fi->default_interval;
        if (dfps > 0 && dfps <= 60) best_le30 = dfps;
    }
    uint32_t out = best_le30 ? best_le30 : min_fps;
    if (out > 60) out = 60;
    return (uint8_t)out;
}

static int cmp_uvc_mode_asc(const void *a, const void *b)
{
    const hal_usb_uvc_mode_t *ma = (const hal_usb_uvc_mode_t *)a;
    const hal_usb_uvc_mode_t *mb = (const hal_usb_uvc_mode_t *)b;
    uint32_t aa = (uint32_t)ma->width * ma->height;
    uint32_t ab = (uint32_t)mb->width * mb->height;
    if (aa != ab) return (aa < ab) ? -1 : 1;
    if (ma->width != mb->width) return (ma->width < mb->width) ? -1 : 1;
    return (int)mb->fps - (int)ma->fps;
}

static void uvc_refresh_frame_list(uint8_t dev_addr, uint8_t stream_idx, size_t hint_num)
{
    size_t cap = hint_num > 0 ? hint_num : 32;
    if (cap > 64) cap = 64;
    uvc_host_frame_info_t *raw = calloc(cap, sizeof(uvc_host_frame_info_t));
    if (!raw) return;

    size_t got = cap;
    esp_err_t err = uvc_host_get_frame_list(dev_addr, stream_idx,
                                            (uvc_host_frame_info_t (*)[])raw, &got);
    hal_usb_uvc_mode_t tmp[HAL_USB_UVC_MAX_MODES];
    size_t cnt = 0;

    if (err == ESP_OK && got > 0) {
        /* First pass: MJPEG modes up to 1280x720 (native hardware JPEG decode) */
        for (int pass = 0; pass < 2 && cnt == 0; pass++) {
            uint16_t max_w = (pass == 0) ? 1280 : 1920;
            uint16_t max_h = (pass == 0) ? 720  : 1080;
            for (size_t i = 0; i < got; i++) {
                if (raw[i].format != UVC_VS_FORMAT_MJPEG) continue;
                if (raw[i].h_res == 0 || raw[i].v_res == 0) continue;
                if (raw[i].h_res > max_w || raw[i].v_res > max_h) continue;
                uint16_t w = (uint16_t)raw[i].h_res;
                uint16_t h = (uint16_t)raw[i].v_res;
                uint8_t fps = uvc_best_fps(&raw[i]);
                bool dup = false;
                for (size_t j = 0; j < cnt; j++) {
                    if (tmp[j].width == w && tmp[j].height == h) {
                        if (fps > tmp[j].fps) tmp[j].fps = fps;
                        dup = true;
                        break;
                    }
                }
                if (!dup && cnt < HAL_USB_UVC_MAX_MODES) {
                    tmp[cnt].width  = w;
                    tmp[cnt].height = h;
                    tmp[cnt].fps    = fps;
                    cnt++;
                }
            }
        }
        if (cnt > 1) qsort(tmp, cnt, sizeof(tmp[0]), cmp_uvc_mode_asc);
    }
    free(raw);

    g3k_state_lock();
    s_uvc_mode_cnt = cnt;
    if (cnt > 0) memcpy(s_uvc_modes, tmp, cnt * sizeof(tmp[0]));
    g3k_state_unlock();

    ESP_LOGI(TAG, "UVC enumerated %u MJPEG mode(s) (raw=%u, err=%s)",
             (unsigned)cnt, (unsigned)got, esp_err_to_name(err));
    for (size_t i = 0; i < cnt; i++) {
        ESP_LOGI(TAG, "  UVC mode[%u]: %ux%u @ %ufps",
                 (unsigned)i, (unsigned)tmp[i].width, (unsigned)tmp[i].height, (unsigned)tmp[i].fps);
    }
}

static void uvc_driver_event_cb(const uvc_host_driver_event_data_t *event, void *user_ctx)
{
    (void)user_ctx;
    if (event->type == UVC_HOST_DRIVER_EVENT_DEVICE_CONNECTED) {
        s_uvc_dev_addr   = event->device_connected.dev_addr;
        s_uvc_stream_idx = event->device_connected.uvc_stream_index;
        uvc_refresh_frame_list(s_uvc_dev_addr, s_uvc_stream_idx, event->device_connected.frame_info_num);
        s_uvc_gen++;
        s_uvc_present = true;
        g3k_state_lock();
        g3k_state_get()->periph.uvc_count = 1;
        g3k_state_update_periph_mask(&g3k_state_get()->periph);
        g3k_state_unlock();
        ESP_LOGI(TAG, "UVC camera connected (addr=%u, formats=%u)",
                 s_uvc_dev_addr, (unsigned)event->device_connected.frame_info_num);
    }
}

static void uvc_stream_event_cb(const uvc_host_stream_event_data_t *event, void *user_ctx)
{
    (void)user_ctx;
    if (event->type == UVC_HOST_DEVICE_DISCONNECTED) {
        ESP_LOGI(TAG, "UVC camera disconnected");
        s_uvc_streaming = false;
        s_uvc_present = false;
        s_uvc_gen++;
        if (s_uvc_stream) {
            uvc_host_stream_close(s_uvc_stream);
            s_uvc_stream = NULL;
        }
        g3k_state_lock();
        s_uvc_mode_cnt = 0;
        g3k_state_get()->periph.uvc_count = 0;
        g3k_state_update_periph_mask(&g3k_state_get()->periph);
        g3k_state_unlock();
    }
}

static bool uvc_frame_cb(const uvc_host_frame_t *frame, void *user_ctx)
{
    (void)user_ctx;
    if (s_uvc_frame_cb && frame && frame->data && frame->data_len > 0) {
        if (frame->vs_format.format == UVC_VS_FORMAT_MJPEG) {
            s_uvc_frame_cb(frame->data, frame->data_len,
                           (uint16_t)frame->vs_format.h_res,
                           (uint16_t)frame->vs_format.v_res,
                           s_uvc_frame_ctx);
        }
    }
    return true; /* Return buffer to driver immediately */
}

bool hal_usb_uvc_is_present(void)   { return s_uvc_present; }
bool hal_usb_uvc_is_streaming(void) { return s_uvc_streaming; }
uint32_t hal_usb_uvc_generation(void) { return s_uvc_gen; }

size_t hal_usb_uvc_get_modes(hal_usb_uvc_mode_t *out, size_t max_count)
{
    g3k_state_lock();
    size_t n = s_uvc_mode_cnt < max_count ? s_uvc_mode_cnt : max_count;
    if (out && n > 0) memcpy(out, s_uvc_modes, n * sizeof(hal_usb_uvc_mode_t));
    g3k_state_unlock();
    return n;
}

esp_err_t hal_usb_uvc_start(uint16_t width, uint16_t height, uint8_t fps, hal_usb_uvc_frame_cb_t cb, void *ctx)
{
    if (s_uvc_stream) hal_usb_uvc_stop();

    s_uvc_frame_cb = cb;
    s_uvc_frame_ctx = ctx;

    const uvc_host_stream_config_t cfg = {
        .event_cb = uvc_stream_event_cb,
        .frame_cb = uvc_frame_cb,
        .user_ctx = NULL,
        .usb = {
            .dev_addr = s_uvc_dev_addr,
            .vid = UVC_HOST_ANY_VID,
            .pid = UVC_HOST_ANY_PID,
            .uvc_stream_index = s_uvc_stream_idx,
        },
        .vs_format = {
            .h_res = width,
            .v_res = height,
            .fps = (float)fps,
            .format = UVC_VS_FORMAT_MJPEG,
        },
        .advanced = {
            .number_of_frame_buffers = 3,
            .frame_size = 200 * 1024,
            .frame_heap_caps = MALLOC_CAP_SPIRAM,
            .number_of_urbs = 4,
            .urb_size = 16 * 1024,
            .user_frame_buffers = NULL,
        },
    };

    esp_err_t err = uvc_host_stream_open(&cfg, pdMS_TO_TICKS(2000), &s_uvc_stream);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "UVC open %ux%u failed (%s)", width, height, esp_err_to_name(err));
        return err;
    }
    err = uvc_host_stream_start(s_uvc_stream);
    if (err != ESP_OK) {
        uvc_host_stream_close(s_uvc_stream);
        s_uvc_stream = NULL;
        return err;
    }
    s_uvc_streaming = true;
    ESP_LOGI(TAG, "UVC streaming %ux%u @ %ufps", width, height, fps);
    return ESP_OK;
}

void hal_usb_uvc_stop(void)
{
    s_uvc_streaming = false;
    s_uvc_frame_cb = NULL;
    if (s_uvc_stream) {
        uvc_host_stream_stop(s_uvc_stream);
        uvc_host_stream_close(s_uvc_stream);
        s_uvc_stream = NULL;
    }
}

static void usb_host_lib_task(void *arg)
{
    (void)arg;
    while (1) {
        uint32_t event_flags = 0;
        usb_host_lib_handle_events(portMAX_DELAY, &event_flags);
        if (event_flags & USB_HOST_LIB_EVENT_FLAGS_NO_CLIENTS) {
            usb_host_device_free_all();
        }
    }
}

/* ---------- Master USB Host Initialization ---------- */
esp_err_t hal_usb_init(void)
{
    g3k_state_lock();
    uint8_t usbc_mode = g3k_state_get()->settings.usbc_mode;
    g3k_state_unlock();

    /* Power USB-A High-Speed Host VBUS */
    esp_err_t err = bsp_feature_enable(BSP_FEATURE_USB, true);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "BSP_FEATURE_USB enable failed: %s", esp_err_to_name(err));
        return err;
    }

    unsigned pmap = (1u << 0); /* USB-A OTG High-Speed */
    if (usbc_mode == G3K_USBC_OTG_HOST) {
#if CONFIG_IDF_TARGET_ESP32P4
        /* Tab5 routes USB-C to FSLS PHY0 (GPIO24/25); disable Serial/JTAG pads first so GPIO26/27 I2S stays intact */
        usb_serial_jtag_ll_phy_enable_pad(false);
        usb_wrap_ll_phy_select(&USB_WRAP, 0);
#endif
        pmap |= (1u << 1); /* USB-C OTG Full-Speed Host */
        ESP_LOGI(TAG, "USB-C Mode: USB OTG Host (USB-A HS + USB-C FS)");
    } else {
        ESP_LOGI(TAG, "USB-C Mode: USB Serial/JTAG (USB-A HS Host)");
    }

    const usb_host_config_t host_cfg = {
        .skip_phy_setup = false,
        .intr_flags = ESP_INTR_FLAG_LOWMED,
        .peripheral_map = pmap,
    };
    err = usb_host_install(&host_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "usb_host_install failed: %s", esp_err_to_name(err));
        return err;
    }
    xTaskCreate(usb_host_lib_task, "usb_lib", 4096, NULL, 10, NULL);

    /* Install HID Host (worker queue created BEFORE install so early connects never drop) */
    s_hid_ev_q = xQueueCreate(32, sizeof(hid_worker_ev_t));
    xTaskCreate(hid_worker_task, "hid_wrk", 4096, NULL, 6, NULL);
    const hid_host_driver_config_t hid_cfg = {
        .create_background_task = true,
        .task_priority = 5,
        .stack_size = 4096,
        .core_id = tskNO_AFFINITY,
        .callback = hid_driver_cb,
        .callback_arg = NULL,
    };
    err = hid_host_install(&hid_cfg);
    if (err != ESP_OK) ESP_LOGW(TAG, "hid_host_install failed: %s", esp_err_to_name(err));
    xTaskCreate(hid_repeat_task, "hid_rep", 2560, NULL, 5, NULL);

    /* Install CDC-ACM / VCP Host */
    const cdc_acm_host_driver_config_t cdc_cfg = {
        .driver_task_stack_size = 4096,
        .driver_task_priority = 5,
        .xCoreID = tskNO_AFFINITY,
        .new_dev_cb = cdc_new_dev_cb,
    };
    err = cdc_acm_host_install(&cdc_cfg);
    if (err != ESP_OK) ESP_LOGW(TAG, "cdc_acm_host_install failed: %s", esp_err_to_name(err));

    /* Install UVC Host */
    const uvc_host_driver_config_t uvc_cfg = {
        .driver_task_stack_size = 5120,
        .driver_task_priority = 6,
        .xCoreID = tskNO_AFFINITY,
        .create_background_task = true,
        .event_cb = uvc_driver_event_cb,
        .user_ctx = NULL,
    };
    err = uvc_host_install(&uvc_cfg);
    if (err != ESP_OK) ESP_LOGW(TAG, "uvc_host_install failed: %s", esp_err_to_name(err));

    ESP_LOGI(TAG, "USB Host initialized (HID + VCP/CDC-ACM + UVC)");
    return ESP_OK;
}
