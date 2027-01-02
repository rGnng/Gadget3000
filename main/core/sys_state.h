#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"
#include "app_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Connected peripheral bitmask */
typedef enum {
    G3K_PERIPH_NONE        = 0,
    G3K_PERIPH_KEYBOARD    = (1 << 0), /* Tab5 I2C keyboard or USB HID keyboard */
    G3K_PERIPH_SCANNER     = (1 << 1), /* USB HID barcode scanner */
    G3K_PERIPH_MOUSE       = (1 << 2), /* USB HID mouse */
    G3K_PERIPH_GAMEPAD     = (1 << 3), /* USB HID game controller */
    G3K_PERIPH_USB_SERIAL  = (1 << 4), /* USB-to-RS232/TTL (VCP / CDC-ACM) */
    G3K_PERIPH_UVC_CAM     = (1 << 5), /* USB Video Class camera */
} g3k_periph_mask_t;

typedef enum {
    G3K_NC_IDLE = 0,
    G3K_NC_SYNCING,
    G3K_NC_SYNCED,
    G3K_NC_ERROR,
    G3K_NC_UNCONFIGURED,
} g3k_nc_status_t;

#define G3K_MAX_SAVED_WIFI 16

typedef struct {
    char ssid[64];
    char password[64];
} g3k_wifi_cred_t;

typedef struct {
    char ssid[64];
    char password[64];
    bool enabled;
    bool connected;
    int8_t rssi;
    char ip_str[20];
    g3k_wifi_cred_t saved[G3K_MAX_SAVED_WIFI];
    size_t saved_count;
} g3k_wifi_state_t;

typedef enum {
    G3K_USB_NET_NONE = 0,
    G3K_USB_NET_ECM,     /* Standard USB CDC-ECM Ethernet adapter */
    G3K_USB_NET_IPHONE,  /* Apple iPhone USB Tethering (usbmux + ipheth) */
} g3k_usb_net_kind_t;

typedef enum {
    G3K_USB_NET_ST_DISCONNECTED = 0,
    G3K_USB_NET_ST_DETECTED,
    G3K_USB_NET_ST_PAIRING,
    G3K_USB_NET_ST_TRUST_WAIT,
    G3K_USB_NET_ST_WAIT_HOTSPOT,
    G3K_USB_NET_ST_DHCP,
    G3K_USB_NET_ST_CONNECTED,
    G3K_USB_NET_ST_ERROR,
} g3k_usb_net_phase_t;

typedef struct {
    bool                 attached;
    bool                 carrier;
    bool                 connected;     /* IPv4 address acquired */
    g3k_usb_net_kind_t   kind;
    g3k_usb_net_phase_t  phase;
    bool                 paired;        /* iPhone PairRecord persisted */
    char                 status_msg[40];
    char                 udid[48];      /* iPhone UDID (USB serial) */
    char                 ip_str[20];
    char                 gw_str[20];
    char                 mask_str[20];
    char                 dns_str[20];
    char                 mac_str[20];
} g3k_usb_net_state_t;

typedef struct {
    bool enabled;
    bool scanning;
    bool connected;
    char peer_name[48];
    char peer_addr[24];
    bool hid_connected;
    char hid_name[48];
    char hid_addr[24];
    int  hid_battery;    /* 0..100, or -1 if unavailable */
} g3k_bt_state_t;

typedef struct {
    bool present;
    float voltage_v;
    float current_ma;
    int percent;
    bool charging;
} g3k_battery_state_t;

typedef struct {
    bool mounted;
    uint64_t total_mb;
    uint64_t free_mb;
    char card_name[16];
} g3k_sdcard_state_t;

typedef struct {
    char url[128];       /* e.g. https://cloud.example.com */
    char username[64];
    char password[64];
    char remote_dir[64]; /* e.g. /Gadget3000 */
    bool auto_sync;
    g3k_nc_status_t status;
    char last_sync_msg[64];
} g3k_nextcloud_state_t;

typedef struct {
    char hostname[32];   /* Device hostname (default "GADGET3000", shown top-left & DHCP) */
    char timezone[48];   /* POSIX TZ string, default "UTC0" or "CST-8" */
    bool ntp_enabled;
    bool use_24h;
    int  brightness;     /* 10..100 */
    bool touch_enabled;  /* Touchscreen input on/off (default true) */
    uint16_t dim_after_min;      /* Auto-dim display minutes (0=Off, default 5) */
    uint16_t sleep_after_min;    /* Auto-sleep (screen off) minutes (0=Off, default 10) */
    uint16_t poweroff_after_min; /* Auto turn-off minutes (0=Disabled, default 0) */
    int  font_delta;     /* +9 (Normal), +12 (Large) */
    uint8_t usbc_mode;   /* g3k_usbc_mode_t */
    uint8_t theme;       /* g3k_theme_id_t */
    bool sound_enabled;  /* UI sound effects on/off */
    int  sound_volume;   /* 0..100 */
    uint8_t ime_scheme;  /* 0=Pinyin (拼), 1=Wubi86 (五) */
    bool md_render;      /* Live GitHub-style Markdown rendering on/off */
    int  editor_zoom;    /* Editor font size delta (-8..+16) */
    char language[16];   /* "en" */

    /* Serial Console persistent settings */
    uint32_t serial_baud;        /* Default 115200 */
    uint8_t  serial_eol;         /* 0=CR (\r), 1=CRLF (\r\n), 2=LF (\n), 3=None */
    bool     serial_hex;         /* false=ASCII, true=HEX */
    bool     serial_live;        /* true=Live (minicom real-time), false=Line (compose & send) */
    bool     serial_local_echo;  /* Local echo in Live mode (default false) */
    char     serial_ble_rx[40];  /* BLE notify/read UUID (-r), default 0000ffe1-... */
    char     serial_ble_tx[40];  /* BLE write UUID (-w), default 0000ffe1-... */
    char     serial_ble_mac[24]; /* Saved BLE peer MAC (AA:BB:CC:DD:EE:FF) */
    uint8_t  serial_ble_atype;   /* BLE peer addr_type (0=public, 1=random) */
    char     serial_ble_name[40];/* Saved BLE peer display name */

    /* BLE HID Remote (e.g. Ugoos UR02) persistent pairing & GATT handle cache */
    char     remote_ble_mac[24];
    uint8_t  remote_ble_atype;
    char     remote_ble_name[40];
    uint8_t  remote_hid_rep_cnt;
    struct {
        uint16_t val_handle;
        uint16_t cccd_handle;
        uint8_t  report_id;
        uint8_t  report_type;
    } remote_hid_reps[8];
    uint16_t remote_hid_bat_val_h;
    uint16_t remote_hid_bat_cccd_h;

    /* Secure Shell persistent settings */
    uint16_t ssh_default_port;   /* Default 22 */
    uint8_t  ssh_term_type;      /* 0=dumb, 1=vt100, 2=xterm */
    uint16_t ssh_keepalive;      /* Keepalive seconds (0=Off, 15, 30, 60, 120) */
    uint16_t ssh_timeout;        /* Connect timeout seconds (5..60, default 10) */
    bool     ssh_live;           /* true=Live (real-time PTY), false=Line (compose & send) */

    /* Telnet persistent settings */
    uint8_t  telnet_term_type;   /* 0=dumb, 1=vt100, 2=xterm */
    uint16_t telnet_keepalive;   /* Keepalive seconds (0=Off, 15, 30, 60, 120) */
    uint16_t telnet_timeout;     /* Connect timeout seconds (5..60, default 10) */
    bool     telnet_live;        /* true=Live (real-time), false=Line (compose & send) */

    /* ToDo (Nextcloud CalDAV Tasks) persistent selection */
    char     todo_cal_href[160];
    char     todo_cal_name[48];

    /* Weather (Open-Meteo) persistent location */
    char     weather_city[48];
    float    weather_lat;
    float    weather_lon;

    /* Global Timer & Alarm defaults */
    int32_t  timer_cd_sec;       /* Countdown preset seconds (default 300) */
    int32_t  timer_pomo_work;    /* Pomodoro work minutes (default 25) */
    int32_t  timer_pomo_brk;     /* Pomodoro break minutes (default 5) */
    int32_t  timer_pomo_rounds;  /* Pomodoro rounds (default 4) */
    int32_t  timer_int_work;     /* Interval work seconds (default 30) */
    int32_t  timer_int_rest;     /* Interval rest seconds (default 15) */
    int32_t  timer_int_rounds;   /* Interval rounds (default 6) */
    uint8_t  timer_ringtone;     /* g3k_ringtone_t (default G3K_RING_CHIME) */
} g3k_sys_settings_t;

typedef enum {
    G3K_RING_CHIME = 0,
    G3K_RING_BEEP,
    G3K_RING_BELL,
    G3K_RING_PULSE,
    G3K_RING_SILENT,
    G3K_RING_COUNT,
} g3k_ringtone_t;

#define G3K_ALARM_REPEAT_ONCE     0x00u
#define G3K_ALARM_REPEAT_DAILY    0x7Fu
#define G3K_ALARM_REPEAT_WEEKDAYS 0x3Eu /* Mon(1)..Fri(5), bit0=Sun..bit6=Sat */
#define G3K_ALARM_REPEAT_WEEKENDS 0x41u /* Sun(0) | Sat(6) */

typedef struct {
    bool    enabled;
    uint8_t hour;        /* 0..23 */
    uint8_t minute;      /* 0..59 */
    uint8_t repeat_mask; /* 0=Once, bit d (0=Sun..6=Sat) */
    uint8_t ringtone;    /* g3k_ringtone_t */
    char    label[28];   /* Optional label */
} g3k_alarm_t;

typedef struct {
    char    city[32];
    char    tz[12];
    int16_t utc_offset_min; /* Minutes east of UTC (e.g. +480 for UTC+8, -300 for UTC-5) */
} g3k_world_city_t;

typedef struct {
    uint32_t periph_mask;
    uint8_t  keyboard_count;
    uint8_t  scanner_count;
    uint8_t  mouse_count;
    uint8_t  gamepad_count;
    uint8_t  serial_count;
    uint8_t  uvc_count;
    bool     tab5_kbd_attached;
} g3k_peripherals_t;

typedef enum {
    G3K_SSH_MODE_SSH = 0,
    G3K_SSH_MODE_REX = 1,
} g3k_ssh_mode_t;

typedef struct {
    char     name[32];
    char     host[64];
    uint16_t port;
    char     user[32];
    char     pass[64];
    char     cmd[128]; /* Optional startup command run after SSH connects */
    uint8_t  mode;     /* g3k_ssh_mode_t: 0=SSH (default), 1=Rex */
} g3k_ssh_host_t;

typedef struct {
    char     name[32];
    char     host[64];
    uint16_t port;     /* Default 23 */
    char     cmd[128]; /* Optional startup command run after Telnet connects */
} g3k_telnet_host_t;

typedef struct {
    char    name[32];
    char    url[160];
    uint8_t codec; /* 0=auto, 1=mjpeg, 2=jpeg, 3=h264 */
} g3k_media_stream_t;

typedef struct {
    g3k_wifi_state_t      wifi;
    g3k_usb_net_state_t   usb_net;
    g3k_bt_state_t        bt;
    g3k_battery_state_t   battery;
    g3k_sdcard_state_t    sdcard;
    g3k_nextcloud_state_t nextcloud;
    g3k_sys_settings_t    settings;
    g3k_peripherals_t     periph;
    g3k_ssh_host_t        ssh_hosts[G3K_MAX_SSH_HOSTS];
    size_t                ssh_host_count;
    g3k_telnet_host_t     telnet_hosts[G3K_MAX_TELNET_HOSTS];
    size_t                telnet_host_count;
    g3k_media_stream_t    streams[G3K_MAX_STREAMS];
    size_t                stream_count;
    g3k_alarm_t           alarms[G3K_MAX_ALARMS];
    size_t                alarm_count;
    g3k_world_city_t      world_cities[G3K_MAX_WORLD_CITIES];
    size_t                world_city_count;
} g3k_state_t;

esp_err_t g3k_state_init(void);
void      g3k_state_lock(void);
void      g3k_state_unlock(void);
g3k_state_t *g3k_state_get(void);

static inline bool g3k_state_is_online(const g3k_state_t *s)
{
    return s && (s->usb_net.connected || s->wifi.connected);
}

/* Helper to recompute peripheral bitmask and total count */
int  g3k_state_periph_total_count(const g3k_peripherals_t *p);
void g3k_state_update_periph_mask(g3k_peripherals_t *p);

/* Saved Wi-Fi history helpers (index 0 is always the most recently used) */
void g3k_state_wifi_remember(const char *ssid, const char *password);
bool g3k_state_wifi_find_saved(const char *ssid, char *pass_out, size_t pass_sz);
bool g3k_state_wifi_forget(const char *ssid);

/* Persistence: all config on SD (/sdcard/Gadget3000/config.json); Wi-Fi also mirrored in NVS */
esp_err_t g3k_state_load_sd(void);
bool      g3k_state_is_sd_loaded(void);
void      g3k_state_flush_sd(void);
esp_err_t g3k_state_sync_ota_nvs(void);
esp_err_t g3k_state_save_settings(void);
esp_err_t g3k_state_save_wifi(void);
esp_err_t g3k_state_save_nextcloud(void);
esp_err_t g3k_state_save_ssh(void);
esp_err_t g3k_state_save_telnet(void);
esp_err_t g3k_state_save_streams(void);
esp_err_t g3k_state_save_timer(void);
esp_err_t g3k_state_save_world_clocks(void);

#ifdef __cplusplus
}
#endif
