#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Capture the current 1280x720 hardware DPI framebuffer to /sdcard/Gadget3000/dcim/SCR_*.png
 * asynchronously (lossless PNG via ESP32-P4 ROM miniz, collision-free naming, Nextcloud dirty notify).
 * Safe to call from LVGL key handlers across all built-in apps, KVM, and ELF apps. */
bool g3k_screenshot_take_async(void);
bool g3k_screenshot_is_busy(void);

#ifdef __cplusplus
}
#endif
