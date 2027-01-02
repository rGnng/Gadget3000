#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool (*is_alive)(uint32_t gen);
    int  (*usb_send)(uint32_t gen, const uint8_t *data, size_t len, uint32_t timeout_ms);
    int  (*usb_recv)(uint32_t gen, uint8_t *out, size_t max_len, uint32_t timeout_ms);
    void (*on_status)(uint32_t gen, int phase, bool paired, const char *msg);
} iphone_usbmux_io_t;

/* Runs the usbmux v2 + lockdownd Pair / StartSession + TLS 1.2 handshake on the caller's task.
 * Loads/persists PairRecord at /sdcard/Gadget3000/iphone/<udid>.pair (with NVS fallback).
 * Returns ESP_OK once the iPhone trusts/validates this host and ipheth can come online. */
esp_err_t iphone_usbmux_run_session(uint32_t gen, const char *udid, const iphone_usbmux_io_t *io);

/* Returns true if a persisted PairRecord exists for the given UDID. */
bool iphone_usbmux_has_pair_record(const char *udid);

/* Deletes the persisted PairRecord for the given UDID (SD card + NVS). */
esp_err_t iphone_usbmux_forget_pair(const char *udid);

#ifdef __cplusplus
}
#endif
