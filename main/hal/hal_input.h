#pragma once

#include <stdint.h>
#include <stdbool.h>
#include "lvgl.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Unified HID modifier bitmask (USB HID standard) */
#define HAL_MOD_LCTRL   (1 << 0)
#define HAL_MOD_LSHIFT  (1 << 1)
#define HAL_MOD_LALT    (1 << 2)
#define HAL_MOD_LGUI    (1 << 3)
#define HAL_MOD_RCTRL   (1 << 4)
#define HAL_MOD_RSHIFT  (1 << 5)
#define HAL_MOD_RALT    (1 << 6)
#define HAL_MOD_RGUI    (1 << 7)

/* Context menu chord: Alt + Z */
#define HAL_IS_MENU_KEY(lv_key, mod, hid) \
    (((mod) & (HAL_MOD_LALT | HAL_MOD_RALT)) != 0 && ((hid) == 0x1D || (lv_key) == 'z' || (lv_key) == 'Z'))

/* Exit current app chord: Alt + Q */
#define HAL_IS_QUIT_KEY(lv_key, mod, hid) \
    (((mod) & (HAL_MOD_LALT | HAL_MOD_RALT)) != 0 && ((hid) == 0x14 || (lv_key) == 'q' || (lv_key) == 'Q'))

/* Global screenshot chord: Alt + P or PrintScreen */
#define HAL_IS_SCREENSHOT_KEY(lv_key, mod, hid) \
    ((hid) == 0x46 || (lv_key) == HAL_KEY_PRINTSCREEN || \
     (((mod) & (HAL_MOD_LALT | HAL_MOD_RALT)) != 0 && ((hid) == 0x13 || (lv_key) == 'p' || (lv_key) == 'P')))

/* Extended non-ASCII navigation & media passthrough keys */
#define HAL_KEY_PGUP        0xE001
#define HAL_KEY_PGDN        0xE002
#define HAL_KEY_VOL_UP      0xE003
#define HAL_KEY_VOL_DOWN    0xE004
#define HAL_KEY_MUTE        0xE005
#define HAL_KEY_PRINTSCREEN 0xE006

/* Active UI input source for bottom tooltip rendering (defaults to keyboard) */
typedef enum {
    HAL_INPUT_MODE_KEYBOARD = 0,
    HAL_INPUT_MODE_GAMEPAD  = 1,
    HAL_INPUT_MODE_REMOTE   = 2,
} hal_input_mode_t;

typedef bool (*hal_key_intercept_cb_t)(uint32_t lv_key, uint8_t hid_mod, uint8_t hid_code, void *ctx);

/* Raw HID passthrough hooks (used by KVM to forward full press/release keyboard & 3-button mouse) */
typedef bool (*hal_raw_kbd_cb_t)(uint8_t mod, const uint8_t keys[6], bool is_tap, void *ctx);
typedef bool (*hal_raw_mouse_cb_t)(uint8_t buttons, int8_t dx, int8_t dy, int8_t wheel, void *ctx);

esp_err_t  hal_input_init(lv_display_t *disp);
lv_group_t *hal_input_get_group(void);
hal_input_mode_t hal_input_get_mode(void);
/* True only during key-intercept dispatch of an auto-repeated key event */
bool       hal_input_is_key_repeat(void);

/* Push a raw USB/Tab5 HID key press (called by hal_tab5_kbd and hal_usb) */
void hal_input_push_hid_key(uint8_t modifier, uint8_t hid_keycode);

/* Push a synthetic key-repeat press (skipped if queue is non-empty to prevent lag/overshoot) */
void hal_input_push_hid_repeat(uint8_t modifier, uint8_t hid_keycode);

/* Push a gamepad-translated UI navigation/action key (switches tooltips to gamepad mode) */
void hal_input_push_gamepad_key(uint32_t lv_key, uint8_t mod, uint8_t hid_keycode);
void hal_input_push_gamepad_repeat(uint32_t lv_key, uint8_t mod, uint8_t hid_keycode);

/* Push a BLE remote-translated key (switches tooltips to remote mode) */
void hal_input_push_remote_key(uint32_t lv_key, uint8_t mod, uint8_t hid_keycode);
void hal_input_push_remote_repeat(uint32_t lv_key, uint8_t mod, uint8_t hid_keycode);

/* Push a direct ASCII/LVGL key */
void hal_input_push_key(uint32_t lv_key);

/* Discard any buffered/queued key events (e.g. when returning from an ELF app) */
void hal_input_flush(void);

/* Push mouse movement & buttons (called by hal_usb HID mouse & BLE Air Mouse) */
void hal_input_push_mouse(int dx, int dy, bool left_btn, int8_t wheel);
bool hal_input_is_mouse_active(void);

/* Allow active app (e.g. Launcher, Serial Console, SSH) to intercept keys before LVGL */
void hal_input_set_intercept(hal_key_intercept_cb_t cb, void *ctx);

/* Raw HID passthrough registration & dispatch (returns true if consumed by KVM/ELF app) */
void hal_input_set_raw_hid(hal_raw_kbd_cb_t kbd_cb, hal_raw_mouse_cb_t mouse_cb, void *ctx);
bool hal_input_is_raw_kbd_active(void);
bool hal_input_dispatch_raw_kbd(uint8_t mod, const uint8_t keys[6], bool is_tap);
bool hal_input_dispatch_raw_mouse(uint8_t buttons, int8_t dx, int8_t dy, int8_t wheel);

/* Translate USB HID keycode + modifier to LVGL key / ASCII */
uint32_t hal_input_hid_to_lvkey(uint8_t mod, uint8_t code);

#ifdef __cplusplus
}
#endif
