#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "esp_netif.h"
#include "tusb.h"
#include "host/usbh_pvt.h"

#ifdef __cplusplus
extern "C" {
#endif

/* TinyUSB Host custom class driver for USB CDC-ECM and Apple iPhone (usbmux + ipheth). */
const usbh_class_driver_t *tusb_usbnet_host_get_driver(void);

/* Returns the esp_netif handle ("USB_NET") when initialized, or NULL. */
esp_netif_t *tusb_usbnet_get_netif(void);

/* Trigger manual reconnect / re-pair attempt on currently attached USB network device. */
void tusb_usbnet_reconnect(void);

/* Forget saved iPhone PairRecord for currently attached iPhone and immediately re-pair. */
esp_err_t tusb_usbnet_forget_pairing(void);

/* Debug status dump to stdout (for serial console `usbnet` command). */
void tusb_usbnet_debug_dump(void);

#ifdef __cplusplus
}
#endif
