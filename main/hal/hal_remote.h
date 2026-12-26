#pragma once

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Initialize BLE HID remote (Ugoos UR02 & generic HOGP) decoder + key-repeat timer */
void hal_remote_init(void);

/* Feed an incoming HOGP Input Report (Report ID 1=Keyboard, 2=Consumer, 3=Mouse) */
void hal_remote_on_hid_report(uint8_t report_id, const uint8_t *data, size_t len);

/* Reset held-key state on BLE remote disconnect */
void hal_remote_on_disconnect(void);

#ifdef __cplusplus
}
#endif
