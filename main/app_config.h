#pragma once

#include <stdint.h>
#include <stdbool.h>

#define G3K_APP_NAME          "Gadget3000"
#define G3K_HW_TARGET         "M5Stack Tab5 (ESP32-P4 + ESP32-C6)"

/* Landscape 1280x720 (rotated from native 720x1280 MIPI-DSI) */
#define G3K_SCREEN_W          1280
#define G3K_SCREEN_H          720
#define G3K_STATUS_BAR_H      48
#define G3K_KEYBAR_H          32
#define G3K_CONTENT_H         (G3K_SCREEN_H - G3K_STATUS_BAR_H - G3K_KEYBAR_H)

/* Storage mount points & unified Gadget3000 workspace */
#define G3K_SD_MOUNT          "/sdcard"
#define G3K_DIR_ROOT          "/sdcard/Gadget3000"
#define G3K_DIR_CONFIG        "/sdcard/Gadget3000"
#define G3K_DIR_SSH           "/sdcard/Gadget3000/ssh"
#define G3K_SSH_PRIVKEY_PATH  "/sdcard/Gadget3000/ssh/id_ecdsa"
#define G3K_SSH_PUBKEY_PATH   "/sdcard/Gadget3000/ssh/id_ecdsa.pub"
#define G3K_CONFIG_PATH       "/sdcard/Gadget3000/config.json"
#define G3K_DIR_NOTES         "/sdcard/Gadget3000/notes"
#define G3K_DIR_DCIM          "/sdcard/Gadget3000/dcim"
#define G3K_DIR_LOGS          "/sdcard/Gadget3000/logs"
#define G3K_DIR_APPS          "/sdcard/Gadget3000/apps"
#define G3K_DIR_DICT          "/sdcard/dict"
#define G3K_DIR_FONTS         "/sdcard/fonts"

#define G3K_MAX_SSH_HOSTS     12
#define G3K_MAX_TELNET_HOSTS  12
#define G3K_MAX_STREAMS       12
#define G3K_MAX_ALARMS        6
#define G3K_MAX_WORLD_CITIES  12

/* Tab5 Hardware I2C Addresses & Ext.Port1 Pins */
#define G3K_RTC_RX8130_ADDR   0x32
#define G3K_INA226_ADDR       0x41

#define G3K_EXT1_I2C_SDA      0
#define G3K_EXT1_I2C_SCL      1
#define G3K_EXT1_INT_GPIO     50
#define G3K_TAB5_KBD_ADDR     0x6D

/* NVS Namespace (essential Wi-Fi credentials only; all other config lives on SD) */
#define G3K_NVS_NS_WIFI       "g3k_wifi"

/* USB-C (J8) port operating mode */
typedef enum {
    G3K_USBC_SERIAL_JTAG = 0, /* USB Serial/JTAG (Console) */
    G3K_USBC_OTG_HOST    = 1, /* USB OTG (Host) */
} g3k_usbc_mode_t;

/* Visual theme (strict square geometry across all themes) */
typedef enum {
    G3K_THEME_GRAY = 0,       /* High-contrast monochrome dark */
    G3K_THEME_AQUA = 1,       /* Classic light slate + blue accent */
} g3k_theme_id_t;

/* App IDs (matching user requested numbering) */
typedef enum {
    G3K_APP_LAUNCHER = 0,
    G3K_APP_MARKDOWN = 1,
    G3K_APP_SERIAL   = 2,
    G3K_APP_SSH      = 3,
    G3K_APP_UVC      = 4,
    G3K_APP_FILES    = 5,
    G3K_APP_VIDEO    = 6,
    G3K_APP_KVM      = 7,
    G3K_APP_TODO     = 8,
    G3K_APP_SETTINGS = 9,
    G3K_APP_DICT     = 10,
    G3K_APP_CALC     = 11,
    G3K_APP_WEATHER  = 12,
    G3K_APP_CALENDAR = 13,
    G3K_APP_UTILITY  = 14,
    G3K_APP_NETDIAG  = 15,
    G3K_APP_ELF_APPS = 16,
    G3K_APP_TELNET     = 17,
    G3K_APP_TIMER      = 18,
    G3K_APP_ALARM      = 19,
    G3K_APP_WORLDCLOCK = 20,
} g3k_app_id_t;
