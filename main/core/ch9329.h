#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Official Sipeed NanoKVM-USB / CH9329 default baud rate */
#define CH9329_DEFAULT_BAUD  57600

/* Mouse button bits (standard USB HID + CH9329) */
#define CH9329_BTN_LEFT      (1U << 0)
#define CH9329_BTN_RIGHT     (1U << 1)
#define CH9329_BTN_MIDDLE    (1U << 2)

typedef struct {
    bool    valid;
    uint8_t version_raw;      /* 0x30 = V1.0, 0x31 = V1.1, ... */
    bool    usb_connected;    /* Target PC USB enumeration state */
    bool    num_lock;
    bool    caps_lock;
    bool    scroll_lock;
} ch9329_info_t;

/* Lifecycle (opens USB-Serial at baudrate, installs RX parser + async TX task) */
esp_err_t ch9329_start(uint32_t baudrate);
void      ch9329_stop(void);
bool      ch9329_is_open(void);
uint32_t  ch9329_get_baud(void);

/* Query chip info (async GET_INFO; response updates cached ch9329_get_info()) */
void      ch9329_request_info(void);
bool      ch9329_get_info(ch9329_info_t *out);

/* Keyboard HID reports (non-blocking via TX queue) */
void      ch9329_send_kbd_report(uint8_t modifier, const uint8_t keys[6]);
void      ch9329_send_key_tap(uint8_t modifier, uint8_t hid_code);
void      ch9329_release_all(void);

/* Mouse HID reports (non-blocking via TX queue) */
void      ch9329_send_mouse_rel(uint8_t buttons, int8_t dx, int8_t dy, int8_t wheel);
void      ch9329_send_mouse_abs(uint8_t buttons, uint16_t x_4096, uint16_t y_4096, int8_t wheel);

/* Soft-reset CH9329 chip */
void      ch9329_reset(void);

#ifdef __cplusplus
}
#endif
