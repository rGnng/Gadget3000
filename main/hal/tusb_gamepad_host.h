#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "tusb.h"
#include "host/usbh_pvt.h"
#include "hal/hal_usb.h"

#ifdef __cplusplus
extern "C" {
#endif

/* TinyUSB Host custom class driver for XInput (0xFF/0x5D/0x01) and
 * Nintendo Switch Pro / 8BitDo Switch-mode (0x057E:0x2009) controllers. */
const usbh_class_driver_t *tusb_gamepad_host_get_driver(void);

/* Protocol gamepad queries (thread-safe) */
bool tusb_gamepad_is_connected(void);
bool tusb_gamepad_get_state(hal_usb_gamepad_t *out);
uint32_t tusb_gamepad_peek_buttons(void);
void tusb_gamepad_set_rumble(uint8_t strength_0_to_8);

/* Returns true if this VID/PID is handled by the protocol driver so generic
 * TinyUSB HID ignores its auxiliary interfaces (e.g. 8BitDo XInput receiver). */
bool tusb_gamepad_is_protocol_device(uint16_t vid, uint16_t pid);

/* Generic USB HID Gamepad Report Descriptor parser & decoder (ported from tab5tris) */
#define TUSB_HID_GP_MAX_FIELDS 48

typedef struct {
    uint16_t offset;
    uint8_t  width;
    uint8_t  report_id;
    uint32_t usage;
    int32_t  minimum;
    int32_t  maximum;
} tusb_hid_gp_field_t;

typedef struct {
    tusb_hid_gp_field_t fields[TUSB_HID_GP_MAX_FIELDS];
    size_t   size;
    bool     extended_buttons;
    bool     report_ids;
    uint32_t report_states[256];
} tusb_hid_gp_layout_t;

bool tusb_gamepad_hid_parse(const uint8_t *desc, size_t len, tusb_hid_gp_layout_t *out);
bool tusb_gamepad_hid_decode(tusb_hid_gp_layout_t *layout, const uint8_t *data, size_t len,
                             uint32_t *out_buttons, int8_t *out_lx, int8_t *out_ly, int *out_battery);

/* Internal hook implemented in hal_usb.c to refresh peripheral counts when a
 * protocol controller connects or disconnects. */
void hal_usb_on_gamepad_state_changed(void);

#ifdef __cplusplus
}
#endif
