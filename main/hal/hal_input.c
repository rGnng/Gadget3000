#include "hal/hal_input.h"
#include "hal/hal_power.h"
#include "ui/ui_cursor_icon.h"
#include "app_config.h"

#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "esp_timer.h"
#include "esp_log.h"

static const char *TAG = "hal_input";

typedef struct {
    uint32_t         lv_key;
    uint8_t          mod;
    uint8_t          hid;
    hal_input_mode_t mode;
    bool             is_repeat;
} key_ev_t;

static volatile hal_input_mode_t s_input_mode = HAL_INPUT_MODE_KEYBOARD;
static bool                      s_cur_key_repeat = false;

static QueueHandle_t s_key_q = NULL;
static lv_indev_t *s_kbd_indev = NULL;
static lv_indev_t *s_mouse_indev = NULL;
static lv_group_t *s_group = NULL;

static hal_key_intercept_cb_t s_intercept_cb = NULL;
static void *s_intercept_ctx = NULL;

static hal_raw_kbd_cb_t   s_raw_kbd_cb   = NULL;
static hal_raw_mouse_cb_t s_raw_mouse_cb = NULL;
static void              *s_raw_hid_ctx  = NULL;

/* Mouse state */
static int32_t s_mouse_x = G3K_SCREEN_W / 2;
static int32_t s_mouse_y = G3K_SCREEN_H / 2;
static bool    s_mouse_left = false;
static volatile int64_t s_mouse_active_until_us = 0;
static lv_obj_t *s_cursor_obj = NULL;

/* Keypress state machine for LVGL keypad indev */
static bool     s_pending_release = false;
static uint32_t s_last_key = 0;

/* Standard US QWERTY HID keycode -> ASCII lookup tables */
static const char s_hid_lower[128] = {
    [0x04] = 'a', [0x05] = 'b', [0x06] = 'c', [0x07] = 'd', [0x08] = 'e',
    [0x09] = 'f', [0x0A] = 'g', [0x0B] = 'h', [0x0C] = 'i', [0x0D] = 'j',
    [0x0E] = 'k', [0x0F] = 'l', [0x10] = 'm', [0x11] = 'n', [0x12] = 'o',
    [0x13] = 'p', [0x14] = 'q', [0x15] = 'r', [0x16] = 's', [0x17] = 't',
    [0x18] = 'u', [0x19] = 'v', [0x1A] = 'w', [0x1B] = 'x', [0x1C] = 'y',
    [0x1D] = 'z',
    [0x1E] = '1', [0x1F] = '2', [0x20] = '3', [0x21] = '4', [0x22] = '5',
    [0x23] = '6', [0x24] = '7', [0x25] = '8', [0x26] = '9', [0x27] = '0',
    [0x2C] = ' ', [0x2D] = '-', [0x2E] = '=', [0x2F] = '[', [0x30] = ']',
    [0x31] = '\\',[0x33] = ';', [0x34] = '\'',[0x35] = '`', [0x36] = ',',
    [0x37] = '.', [0x38] = '/',
    /* Keypad digits */
    [0x59] = '1', [0x5A] = '2', [0x5B] = '3', [0x5C] = '4', [0x5D] = '5',
    [0x5E] = '6', [0x5F] = '7', [0x60] = '8', [0x61] = '9', [0x62] = '0',
    [0x54] = '/', [0x55] = '*', [0x56] = '-', [0x57] = '+', [0x63] = '.',
};

static const char s_hid_upper[128] = {
    [0x04] = 'A', [0x05] = 'B', [0x06] = 'C', [0x07] = 'D', [0x08] = 'E',
    [0x09] = 'F', [0x0A] = 'G', [0x0B] = 'H', [0x0C] = 'I', [0x0D] = 'J',
    [0x0E] = 'K', [0x0F] = 'L', [0x10] = 'M', [0x11] = 'N', [0x12] = 'O',
    [0x13] = 'P', [0x14] = 'Q', [0x15] = 'R', [0x16] = 'S', [0x17] = 'T',
    [0x18] = 'U', [0x19] = 'V', [0x1A] = 'W', [0x1B] = 'X', [0x1C] = 'Y',
    [0x1D] = 'Z',
    [0x1E] = '!', [0x1F] = '@', [0x20] = '#', [0x21] = '$', [0x22] = '%',
    [0x23] = '^', [0x24] = '&', [0x25] = '*', [0x26] = '(', [0x27] = ')',
    [0x2C] = ' ', [0x2D] = '_', [0x2E] = '+', [0x2F] = '{', [0x30] = '}',
    [0x31] = '|', [0x33] = ':', [0x34] = '"', [0x35] = '~', [0x36] = '<',
    [0x37] = '>', [0x38] = '?',
};

uint32_t hal_input_hid_to_lvkey(uint8_t mod, uint8_t code)
{
    bool shift = (mod & (HAL_MOD_LSHIFT | HAL_MOD_RSHIFT)) != 0;
    bool ctrl  = (mod & (HAL_MOD_LCTRL  | HAL_MOD_RCTRL))  != 0;

    switch (code) {
    case 0x28: case 0x58: return LV_KEY_ENTER;
    case 0x29: return LV_KEY_ESC;
    case 0x2A: return LV_KEY_BACKSPACE;
    case 0x2B: return shift ? LV_KEY_PREV : LV_KEY_NEXT;
    case 0x4A: return LV_KEY_HOME;
    case 0x46: return HAL_KEY_PRINTSCREEN;
    case 0x4B: return HAL_KEY_PGUP;
    case 0x4C: return LV_KEY_DEL;
    case 0x4D: return LV_KEY_END;
    case 0x4E: return HAL_KEY_PGDN;
    case 0x4F: return LV_KEY_RIGHT;
    case 0x50: return LV_KEY_LEFT;
    case 0x51: return LV_KEY_DOWN;
    case 0x52: return LV_KEY_UP;
    case 0x7F: return HAL_KEY_MUTE;
    case 0x80: return HAL_KEY_VOL_UP;
    case 0x81: return HAL_KEY_VOL_DOWN;
    default: break;
    }

    if (ctrl && code >= 0x04 && code <= 0x1D) {
        /* Ctrl+A..Z -> 0x01..0x1A */
        return (uint32_t)(code - 0x04 + 1);
    }

    if (code < 128) {
        char c = shift ? s_hid_upper[code] : s_hid_lower[code];
        if (c != 0) return (uint32_t)(uint8_t)c;
    }
    return 0;
}

hal_input_mode_t hal_input_get_mode(void)
{
    return s_input_mode;
}

bool hal_input_is_key_repeat(void)
{
    return s_cur_key_repeat;
}

void hal_input_push_hid_key(uint8_t modifier, uint8_t hid_keycode)
{
    if (hid_keycode == 0) return;
    if (hal_power_wake_if_asleep()) return;
    s_mouse_active_until_us = 0;
    s_input_mode = HAL_INPUT_MODE_KEYBOARD;
    if (!s_key_q) return;
    uint32_t lv_key = hal_input_hid_to_lvkey(modifier, hid_keycode);
    if (lv_key == 0) return;
    key_ev_t ev = { .lv_key = lv_key, .mod = modifier, .hid = hid_keycode, .mode = HAL_INPUT_MODE_KEYBOARD, .is_repeat = false };
    xQueueSend(s_key_q, &ev, 0);
}

void hal_input_push_hid_repeat(uint8_t modifier, uint8_t hid_keycode)
{
    if (hid_keycode == 0) return;
    if (hal_power_wake_if_asleep()) return;
    s_input_mode = HAL_INPUT_MODE_KEYBOARD;
    if (!s_key_q) return;
    /* Never pile up auto-repeat events while LVGL hasn't drained the previous step */
    if (uxQueueMessagesWaiting(s_key_q) > 0) return;
    uint32_t lv_key = hal_input_hid_to_lvkey(modifier, hid_keycode);
    if (lv_key == 0) return;
    key_ev_t ev = { .lv_key = lv_key, .mod = modifier, .hid = hid_keycode, .mode = HAL_INPUT_MODE_KEYBOARD, .is_repeat = true };
    xQueueSend(s_key_q, &ev, 0);
}

void hal_input_push_gamepad_key(uint32_t lv_key, uint8_t mod, uint8_t hid_keycode)
{
    if (lv_key == 0) return;
    if (hal_power_wake_if_asleep()) return;
    s_mouse_active_until_us = 0;
    s_input_mode = HAL_INPUT_MODE_GAMEPAD;
    if (!s_key_q) return;
    key_ev_t ev = { .lv_key = lv_key, .mod = mod, .hid = hid_keycode, .mode = HAL_INPUT_MODE_GAMEPAD, .is_repeat = false };
    xQueueSend(s_key_q, &ev, 0);
}

void hal_input_push_gamepad_repeat(uint32_t lv_key, uint8_t mod, uint8_t hid_keycode)
{
    if (lv_key == 0) return;
    if (hal_power_wake_if_asleep()) return;
    s_input_mode = HAL_INPUT_MODE_GAMEPAD;
    if (!s_key_q) return;
    if (uxQueueMessagesWaiting(s_key_q) > 0) return;
    key_ev_t ev = { .lv_key = lv_key, .mod = mod, .hid = hid_keycode, .mode = HAL_INPUT_MODE_GAMEPAD, .is_repeat = true };
    xQueueSend(s_key_q, &ev, 0);
}

void hal_input_push_remote_key(uint32_t lv_key, uint8_t mod, uint8_t hid_keycode)
{
    if (lv_key == 0) return;
    if (hal_power_wake_if_asleep()) return;
    s_mouse_active_until_us = 0;
    s_input_mode = HAL_INPUT_MODE_REMOTE;
    if (!s_key_q) return;
    key_ev_t ev = { .lv_key = lv_key, .mod = mod, .hid = hid_keycode, .mode = HAL_INPUT_MODE_REMOTE, .is_repeat = false };
    xQueueSend(s_key_q, &ev, 0);
}

void hal_input_push_remote_repeat(uint32_t lv_key, uint8_t mod, uint8_t hid_keycode)
{
    if (lv_key == 0) return;
    if (hal_power_wake_if_asleep()) return;
    s_input_mode = HAL_INPUT_MODE_REMOTE;
    if (!s_key_q) return;
    if (uxQueueMessagesWaiting(s_key_q) > 0) return;
    key_ev_t ev = { .lv_key = lv_key, .mod = mod, .hid = hid_keycode, .mode = HAL_INPUT_MODE_REMOTE, .is_repeat = true };
    xQueueSend(s_key_q, &ev, 0);
}

void hal_input_push_key(uint32_t lv_key)
{
    if (lv_key == 0) return;
    if (hal_power_wake_if_asleep()) return;
    s_mouse_active_until_us = 0;
    s_input_mode = HAL_INPUT_MODE_KEYBOARD;
    if (!s_key_q) return;
    key_ev_t ev = { .lv_key = lv_key, .mod = 0, .hid = 0, .mode = HAL_INPUT_MODE_KEYBOARD, .is_repeat = false };
    xQueueSend(s_key_q, &ev, 0);
}

void hal_input_flush(void)
{
    if (s_key_q) {
        xQueueReset(s_key_q);
    }
    s_pending_release = false;
}

void hal_input_push_mouse(int dx, int dy, bool left_btn, int8_t wheel)
{
    (void)wheel;
    if (dx != 0 || dy != 0 || left_btn || wheel != 0) {
        if (hal_power_wake_if_asleep()) {
            left_btn = false;
        }
    }
    if (dx != 0 || dy != 0) {
        s_mouse_active_until_us = esp_timer_get_time() + 3000000LL;
    }
    s_mouse_x += dx;
    s_mouse_y += dy;
    if (s_mouse_x < 0) s_mouse_x = 0;
    if (s_mouse_x >= G3K_SCREEN_W) s_mouse_x = G3K_SCREEN_W - 1;
    if (s_mouse_y < 0) s_mouse_y = 0;
    if (s_mouse_y >= G3K_SCREEN_H) s_mouse_y = G3K_SCREEN_H - 1;
    s_mouse_left = left_btn;
}

bool hal_input_is_mouse_active(void)
{
    return s_mouse_active_until_us > 0 && esp_timer_get_time() < s_mouse_active_until_us;
}

void hal_input_set_intercept(hal_key_intercept_cb_t cb, void *ctx)
{
    s_intercept_cb = cb;
    s_intercept_ctx = ctx;
}

void hal_input_set_raw_hid(hal_raw_kbd_cb_t kbd_cb, hal_raw_mouse_cb_t mouse_cb, void *ctx)
{
    s_raw_kbd_cb   = kbd_cb;
    s_raw_mouse_cb = mouse_cb;
    s_raw_hid_ctx  = ctx;
}

bool hal_input_is_raw_kbd_active(void)
{
    return s_raw_kbd_cb != NULL;
}

bool hal_input_dispatch_raw_kbd(uint8_t mod, const uint8_t keys[6], bool is_tap)
{
    hal_raw_kbd_cb_t cb = s_raw_kbd_cb;
    if (!cb) return false;
    if (hal_power_wake_if_asleep()) return true;
    return cb(mod, keys, is_tap, s_raw_hid_ctx);
}

bool hal_input_dispatch_raw_mouse(uint8_t buttons, int8_t dx, int8_t dy, int8_t wheel)
{
    hal_raw_mouse_cb_t cb = s_raw_mouse_cb;
    if (!cb) return false;
    if (buttons != 0 || dx != 0 || dy != 0 || wheel != 0) {
        if (hal_power_wake_if_asleep()) return true;
    }
    s_mouse_active_until_us = 0; /* Keep local Tab5 arrow cursor hidden while KVM owns mouse */
    return cb(buttons, dx, dy, wheel, s_raw_hid_ctx);
}

static void kbd_read_cb(lv_indev_t *indev, lv_indev_data_t *data)
{
    (void)indev;
    if (s_pending_release) {
        data->state = LV_INDEV_STATE_RELEASED;
        data->key = s_last_key;
        s_pending_release = false;
        /* Drain remaining queued keys in the same frame before redraw */
        data->continue_reading = (uxQueueMessagesWaiting(s_key_q) > 0);
        return;
    }

    key_ev_t ev;
    int64_t t0 = esp_timer_get_time();
    int handled = 0;
    while (xQueueReceive(s_key_q, &ev, 0) == pdTRUE) {
        s_input_mode = ev.mode;
        s_cur_key_repeat = ev.is_repeat;
        bool intercepted = (s_intercept_cb && s_intercept_cb(ev.lv_key, ev.mod, ev.hid, s_intercept_ctx));
        s_cur_key_repeat = false;
        if (intercepted) {
            handled++;
            /* Yield back to LVGL display refresh after navigation keys or 6ms budget
             * so held arrow keys render every scroll step smoothly instead of freezing UI */
            bool is_nav = (ev.lv_key == LV_KEY_UP || ev.lv_key == LV_KEY_DOWN ||
                           ev.lv_key == LV_KEY_LEFT || ev.lv_key == LV_KEY_RIGHT ||
                           ev.lv_key == HAL_KEY_PGUP || ev.lv_key == HAL_KEY_PGDN);
            if (is_nav || handled >= 6 || (esp_timer_get_time() - t0) >= 6000) {
                break;
            }
            continue;
        }
        s_last_key = ev.lv_key;
        s_pending_release = true;
        data->state = LV_INDEV_STATE_PRESSED;
        data->key = ev.lv_key;
        /* Immediately emit RELEASED in the same read cycle -> zero per-key frame lag */
        data->continue_reading = true;
        return;
    }

    data->state = LV_INDEV_STATE_RELEASED;
    data->key = s_last_key;
    data->continue_reading = false;
}

static void mouse_read_cb(lv_indev_t *indev, lv_indev_data_t *data)
{
    if (s_cursor_obj) {
        if (hal_input_is_mouse_active()) lv_obj_remove_flag(s_cursor_obj, LV_OBJ_FLAG_HIDDEN);
        else                             lv_obj_add_flag(s_cursor_obj, LV_OBJ_FLAG_HIDDEN);
    }
    int32_t lx = s_mouse_x;
    int32_t ly = s_mouse_y;
    lv_display_t *disp = lv_indev_get_display(indev);
    lv_display_rotation_t rot = disp ? lv_display_get_rotation(disp) : LV_DISPLAY_ROTATION_0;
    int32_t w = disp ? lv_display_get_horizontal_resolution(disp) : G3K_SCREEN_W;
    int32_t h = disp ? lv_display_get_vertical_resolution(disp) : G3K_SCREEN_H;

    /* Pre-invert LVGL's automatic lv_display_rotate_point() so logical (lx, ly) matches screen */
    switch (rot) {
    case LV_DISPLAY_ROTATION_90:
        data->point.x = ly;
        data->point.y = w - 1 - lx;
        break;
    case LV_DISPLAY_ROTATION_180:
        data->point.x = w - 1 - lx;
        data->point.y = h - 1 - ly;
        break;
    case LV_DISPLAY_ROTATION_270:
        data->point.x = h - 1 - ly;
        data->point.y = lx;
        break;
    default:
        data->point.x = lx;
        data->point.y = ly;
        break;
    }
    data->state = s_mouse_left ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

esp_err_t hal_input_init(lv_display_t *disp)
{
    s_key_q = xQueueCreate(128, sizeof(key_ev_t));
    if (!s_key_q) return ESP_ERR_NO_MEM;

    s_group = lv_group_create();
    lv_group_set_default(s_group);

    s_kbd_indev = lv_indev_create();
    lv_indev_set_type(s_kbd_indev, LV_INDEV_TYPE_KEYPAD);
    lv_indev_set_display(s_kbd_indev, disp);
    lv_indev_set_read_cb(s_kbd_indev, kbd_read_cb);
    lv_indev_set_group(s_kbd_indev, s_group);
    lv_timer_t *kbd_tmr = lv_indev_get_read_timer(s_kbd_indev);
    if (kbd_tmr) lv_timer_set_period(kbd_tmr, 10);

    s_mouse_indev = lv_indev_create();
    lv_indev_set_type(s_mouse_indev, LV_INDEV_TYPE_POINTER);
    lv_indev_set_display(s_mouse_indev, disp);
    lv_indev_set_read_cb(s_mouse_indev, mouse_read_cb);

    /* Crisp ARGB8888 arrow pointer cursor (white fill + black outline, hotspot at top-left tip) */
    s_cursor_obj = lv_image_create(lv_layer_sys());
    lv_image_set_src(s_cursor_obj, &g3k_cursor_arrow);
    lv_obj_remove_flag(s_cursor_obj, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_cursor_obj, LV_OBJ_FLAG_HIDDEN);
    lv_indev_set_cursor(s_mouse_indev, s_cursor_obj);

    ESP_LOGI(TAG, "Unified keypad + mouse LVGL input initialized");
    return ESP_OK;
}

lv_group_t *hal_input_get_group(void)
{
    return s_group;
}
