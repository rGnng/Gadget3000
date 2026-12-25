#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define HAL_BT_MAX_DEVICES 48

typedef struct {
    char    name[40];
    uint8_t addr[6];
    uint8_t addr_type;
    int8_t  rssi;
    bool    has_nus; /* Advertises BLE UART service (0xFFE0 or Nordic NUS) */
} hal_bt_device_t;

typedef void (*hal_bt_rx_cb_t)(const uint8_t *data, size_t len, void *ctx);

esp_err_t hal_bt_init(void);
esp_err_t hal_bt_set_enabled(bool enable);
bool      hal_bt_is_enabled(void);
esp_err_t hal_bt_scan_start(void);
void      hal_bt_scan_stop(void);
size_t    hal_bt_get_devices(hal_bt_device_t *out, size_t max_count);

/* Connect to a BLE peripheral (discovers configured RX/TX UUIDs, FFE1 or NUS) */
esp_err_t hal_bt_connect(const hal_bt_device_t *dev);
esp_err_t hal_bt_connect_addr(const char *mac_str, uint8_t addr_type, const char *name);
esp_err_t hal_bt_disconnect(void);

/* Configure BLE Serial RX (notify/read, -r) & TX (write, -w) characteristic UUIDs.
 * Supports 16-bit ("FFE1") and 128-bit ("0000ffe1-0000-1000-8000-00805f9b34fb"). */
esp_err_t hal_bt_serial_set_uuids(const char *rx_uuid, const char *tx_uuid);

/* BLE Serial TX/RX */
esp_err_t   hal_bt_serial_send(const uint8_t *data, size_t len);
void        hal_bt_serial_set_rx_cb(hal_bt_rx_cb_t cb, void *ctx);
bool        hal_bt_serial_is_ready(void);
bool        hal_bt_is_connecting(void);
const char *hal_bt_serial_active_uuid(void); /* Short label of actual matched TX/RX UUID, e.g. "FFF6" / "FFE1" / "NUS" */
int         hal_bt_peer_battery(void);       /* Connected BLE peer battery 0..100, or -1 if unavailable */

#ifdef __cplusplus
}
#endif
