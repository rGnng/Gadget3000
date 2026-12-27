#include "hal/hal_usb.h"
#include "hal/tusb_uvc_host.h"
#include "hal/hal_input.h"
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

static const char *TAG = "hal_usb";

/* ESP32-P4 Tab5 USB-A High-Speed OTG = TinyUSB Port 1 (UTMI PHY) */
#define G3K_TUH_RHPORT  1

static usb_phy_handle_t s_phy_hdl = NULL;

/* ---------- Register Custom TinyUSB Host Class Drivers (UVC) ---------- */
const usbh_class_driver_t *usbh_app_driver_get_cb(uint8_t *driver_count)
{
    *driver_count = 1;
    return tusb_uvc_host_get_driver();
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
#define HID_REPEAT_DELAY_US  380000LL
#define HID_REPEAT_PERIOD_US  65000LL

typedef struct {
    bool       in_use;
    uint8_t    daddr;
    uint8_t    idx;
    hid_kind_t kind;
    uint8_t    prev_keys[6];
    uint8_t    rep_mod;
    uint8_t    rep_code;
    int64_t    rep_next_us;
} hid_slot_t;

static hid_slot_t s_hid_slots[MAX_HID_SLOTS];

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
                bool still_held = false;
                for (int k = 0; k < 6; k++) {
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
        if (report_desc_is_gamepad(desc_report, desc_len)) {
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
    slot->in_use = true;
    slot->daddr  = dev_addr;
    slot->idx    = idx;
    slot->kind   = kind;

    ESP_LOGI(TAG, "HID mounted: daddr=%u idx=%u VID=0x%04X PID=0x%04X proto=%u kind=%d",
             (unsigned)dev_addr, (unsigned)idx, (unsigned)vid, (unsigned)pid,
             (unsigned)proto, (int)kind);
    update_hid_counts();

    if (kind != HID_KIND_GAMEPAD) {
        if (!tuh_hid_receive_report(dev_addr, idx)) {
            ESP_LOGW(TAG, "tuh_hid_receive_report failed (daddr=%u idx=%u)",
                     (unsigned)dev_addr, (unsigned)idx);
        }
    }
}

void tuh_hid_umount_cb(uint8_t dev_addr, uint8_t idx)
{
    hid_slot_t *slot = find_hid_slot(dev_addr, idx);
    if (slot) {
        ESP_LOGI(TAG, "HID unmounted: daddr=%u idx=%u kind=%d",
                 (unsigned)dev_addr, (unsigned)idx, (int)slot->kind);
        memset(slot, 0, sizeof(*slot));
        update_hid_counts();
    }
}

void tuh_hid_report_received_cb(uint8_t dev_addr, uint8_t idx, const uint8_t *report, uint16_t len)
{
    hid_slot_t *slot = find_hid_slot(dev_addr, idx);
    if (!slot || !report || len == 0) {
        if (slot) tuh_hid_receive_report(dev_addr, idx);
        return;
    }

    if ((slot->kind == HID_KIND_KEYBOARD || slot->kind == HID_KIND_SCANNER) && len >= 8) {
        const uint8_t *rep = (len == 9 && report[0] >= 1 && report[0] <= 4) ? (report + 1) : report;
        uint8_t mod = rep[0];

        /* Reserve Alt+Z (menu) and Alt+Q (exit) for Gadget3000 even during raw KVM capture */
        bool has_local_chord = false;
        if ((mod & (HAL_MOD_LALT | HAL_MOD_RALT)) != 0) {
            for (int k = 0; k < 6; k++) {
                if (rep[2 + k] == 0x1D || rep[2 + k] == 0x14) {
                    has_local_chord = true;
                    break;
                }
            }
        }
        if (!has_local_chord && hal_input_dispatch_raw_kbd(mod, &rep[2], false)) {
            memcpy(slot->prev_keys, &rep[2], 6);
            slot->rep_code    = 0;
            slot->rep_next_us = 0;
            tuh_hid_receive_report(dev_addr, idx);
            return;
        }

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
        uint8_t btns = report[0] & 0x07;
        int8_t dx = (int8_t)report[1];
        int8_t dy = (int8_t)report[2];
        int8_t wh = (len >= 4) ? (int8_t)report[3] : 0;
        if (!hal_input_dispatch_raw_mouse(btns, dx, dy, wh)) {
            hal_input_push_mouse(dx, dy, (btns & 0x01) != 0, wh);
        }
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
    ESP_LOGI(TAG, "TinyUSB Host running on RHPort %d (OTG_HS + DMA + Hub TT + HID + Serial + UVC)",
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

    ESP_LOGI(TAG, "TinyUSB Host initialized (USB-A HS + Hub TT + HID + Serial + UVC)");
    return ESP_OK;
}
