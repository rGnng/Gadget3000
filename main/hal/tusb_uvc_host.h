#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"
#include "hal/hal_usb.h"
#include "tusb.h"
#include "host/usbh_pvt.h"

#ifdef __cplusplus
extern "C" {
#endif

/* TinyUSB custom host class driver for UVC 1.0/1.1 MJPEG cameras & capture cards */
const usbh_class_driver_t *tusb_uvc_host_get_driver(void);

bool      tusb_uvc_is_present(void);
bool      tusb_uvc_is_streaming(void);
uint32_t  tusb_uvc_generation(void);
size_t    tusb_uvc_get_modes(hal_usb_uvc_mode_t *out, size_t max_count);
esp_err_t tusb_uvc_start(uint16_t width, uint16_t height, uint8_t fps,
                         hal_usb_uvc_frame_cb_t cb, void *ctx);
void      tusb_uvc_stop(void);

#ifdef __cplusplus
}
#endif
