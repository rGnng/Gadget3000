#pragma once

#include "sdkconfig.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ==================== Common Configuration ==================== */
#define CFG_TUSB_MCU                  OPT_MCU_ESP32P4
#define CFG_TUSB_OS                   OPT_OS_FREERTOS
#define CFG_TUSB_DEBUG                1

/* ESP32-P4 D-Cache line size (L1 internal SRAM = 64 bytes) */
#define CFG_TUD_MEM_DCACHE_LINE_SIZE  CONFIG_CACHE_L1_CACHE_LINE_SIZE
#define CFG_TUH_MEM_DCACHE_LINE_SIZE  CONFIG_CACHE_L1_CACHE_LINE_SIZE

/* ==================== Role & Root Hub Port ==================== */
/* ESP32-P4: Port 0 = OTG_FS (USB-C), Port 1 = OTG_HS (USB-A UTMI) */
#define CFG_TUD_ENABLED               0
#define CFG_TUH_ENABLED               1
#define CFG_TUSB_RHPORT1_MODE         (OPT_MODE_HOST | OPT_MODE_HIGH_SPEED)

/* DWC2 Buffer DMA mode: supports HCD_SPLIT (HS Hub TT for FS/LS) + HS Isochronous */
#define CFG_TUH_DWC2_DMA_ENABLE       1
#define CFG_TUH_MEM_DCACHE_ENABLE     1

/* ==================== Host Stack Limits ==================== */
/* Large enough for UVC capture card config descriptors + HID report descriptors */
#define CFG_TUH_ENUMERATION_BUFSIZE   4096

/* Support multi-level hubs + mixed-speed devices behind HS hubs (TT) */
#define CFG_TUH_HUB                   2
#define CFG_TUH_DEVICE_MAX            8
#define CFG_TUH_INTERFACE_MAX         16

/* Enable endpoint transfer API for custom host class drivers (UVC) */
#define CFG_TUH_API_EDPT_XFER         1

/* ==================== Class Drivers ==================== */
#define CFG_TUH_HID                   8
#define CFG_TUH_HID_EPIN_BUFSIZE      128
#define CFG_TUH_HID_EPOUT_BUFSIZE     64

/* USB-Serial: CDC-ACM + CH340/CH341 + CP210x + FTDI + PL2303 */
#define CFG_TUH_CDC                   2
#define CFG_TUH_CDC_CH34X             1
#define CFG_TUH_CDC_CP210X            1
#define CFG_TUH_CDC_FTDI              1
#define CFG_TUH_CDC_PL2303            1
#define CFG_TUH_CDC_RX_BUFSIZE        1024
#define CFG_TUH_CDC_TX_BUFSIZE        1024

#define CFG_TUH_MSC                   0
#define CFG_TUH_VENDOR                0

#ifdef __cplusplus
}
#endif
