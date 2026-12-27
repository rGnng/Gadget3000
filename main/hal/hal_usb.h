#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*hal_usb_serial_rx_cb_t)(const uint8_t *data, size_t len, void *ctx);
typedef void (*hal_usb_uvc_frame_cb_t)(const uint8_t *mjpeg_data, size_t len, uint16_t w, uint16_t h, void *ctx);

/* Starts USB Host (Tab5 USB-A Host) + HID + CDC-ACM/VCP + UVC class drivers */
esp_err_t hal_usb_init(void);

/* USB-to-RS232/TTL (CDC-ACM / CP210x / CH34x / FTDI / PL2303) */
esp_err_t hal_usb_serial_open(uint32_t baudrate, uint8_t data_bits, uint8_t parity, uint8_t stop_bits);
void      hal_usb_serial_close(void);
bool      hal_usb_serial_is_open(void);
bool      hal_usb_serial_is_present(void);
uint32_t  hal_usb_serial_generation(void);
bool      hal_usb_serial_get_vid_pid(uint16_t *vid, uint16_t *pid);
esp_err_t hal_usb_serial_write(const uint8_t *data, size_t len);
void      hal_usb_serial_set_rx_cb(hal_usb_serial_rx_cb_t cb, void *ctx);

/* USB Video Class (UVC) Camera */
#define HAL_USB_UVC_MAX_MODES 12

typedef struct {
    uint16_t width;
    uint16_t height;
    uint8_t  fps; /* Best supported fps (1..60), or 0 for device default */
} hal_usb_uvc_mode_t;

bool      hal_usb_uvc_is_present(void);
bool      hal_usb_uvc_is_streaming(void);
uint32_t  hal_usb_uvc_generation(void);
size_t    hal_usb_uvc_get_modes(hal_usb_uvc_mode_t *out, size_t max_count);
esp_err_t hal_usb_uvc_start(uint16_t width, uint16_t height, uint8_t fps, hal_usb_uvc_frame_cb_t cb, void *ctx);
void      hal_usb_uvc_stop(void);

#ifdef __cplusplus
}
#endif
