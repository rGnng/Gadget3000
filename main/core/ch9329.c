#include "core/ch9329.h"
#include "hal/hal_usb.h"

#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_timer.h"
#include "esp_log.h"

static const char *TAG = "ch9329";

#define CH9329_HEAD1                0x57
#define CH9329_HEAD2                0xAB
#define CH9329_ADDR                 0x00

#define CH9329_CMD_GET_INFO         0x01
#define CH9329_CMD_SEND_KB_GENERAL  0x02
#define CH9329_CMD_SEND_MS_ABS      0x04
#define CH9329_CMD_SEND_MS_REL      0x05
#define CH9329_CMD_RESET            0x0F

#define CH9329_RSP_GET_INFO         0x81

#define CH9329_MAX_PKT              24
#define CH9329_TX_QUEUE_LEN         48

typedef struct {
    uint8_t len;
    uint8_t data[CH9329_MAX_PKT];
    bool    is_tap_release;
} ch9329_tx_pkt_t;

static QueueHandle_t      s_tx_q        = NULL;
static TaskHandle_t       s_tx_task     = NULL;
static esp_timer_handle_t s_rel_timer   = NULL;
static volatile bool      s_active      = false;
static uint32_t           s_baud        = CH9329_DEFAULT_BAUD;
static ch9329_info_t      s_info        = {0};

/* RX packet parser state (scans for 0x57 0xAB ... SUM) */
static uint8_t s_rx_buf[32];
static size_t  s_rx_len = 0;

static size_t build_packet(uint8_t cmd, const uint8_t *payload, uint8_t plen, uint8_t *out)
{
    uint32_t sum = CH9329_HEAD1 + CH9329_HEAD2 + CH9329_ADDR + cmd + plen;
    out[0] = CH9329_HEAD1;
    out[1] = CH9329_HEAD2;
    out[2] = CH9329_ADDR;
    out[3] = cmd;
    out[4] = plen;
    for (uint8_t i = 0; i < plen; i++) {
        out[5 + i] = payload[i];
        sum += payload[i];
    }
    out[5 + plen] = (uint8_t)(sum & 0xFF);
    return (size_t)(6 + plen);
}

static void enqueue_packet(uint8_t cmd, const uint8_t *payload, uint8_t plen)
{
    if (!s_active || !s_tx_q) return;
    ch9329_tx_pkt_t pkt;
    memset(&pkt, 0, sizeof(pkt));
    pkt.len = (uint8_t)build_packet(cmd, payload, plen, pkt.data);
    if (xQueueSend(s_tx_q, &pkt, 0) != pdTRUE) {
        /* Drop oldest packet to keep interactive latency low */
        ch9329_tx_pkt_t dummy;
        xQueueReceive(s_tx_q, &dummy, 0);
        xQueueSend(s_tx_q, &pkt, 0);
    }
}

static void tap_release_timer_cb(void *arg)
{
    (void)arg;
    static const uint8_t zeros[8] = {0};
    enqueue_packet(CH9329_CMD_SEND_KB_GENERAL, zeros, 8);
}

static void ch9329_rx_cb(const uint8_t *data, size_t len, void *ctx)
{
    (void)ctx;
    if (!data || len == 0) return;

    for (size_t i = 0; i < len; i++) {
        uint8_t b = data[i];
        if (s_rx_len == 0) {
            if (b != CH9329_HEAD1) continue;
            s_rx_buf[s_rx_len++] = b;
        } else if (s_rx_len == 1) {
            if (b == CH9329_HEAD2) {
                s_rx_buf[s_rx_len++] = b;
            } else if (b == CH9329_HEAD1) {
                s_rx_buf[0] = CH9329_HEAD1;
                s_rx_len = 1;
            } else {
                s_rx_len = 0;
            }
        } else {
            if (s_rx_len < sizeof(s_rx_buf)) {
                s_rx_buf[s_rx_len++] = b;
            } else {
                s_rx_len = 0;
                continue;
            }

            if (s_rx_len >= 6) {
                uint8_t plen = s_rx_buf[4];
                if (plen > 20) {
                    s_rx_len = 0;
                    continue;
                }
                size_t total = (size_t)6 + plen;
                if (s_rx_len >= total) {
                    /* Verify checksum */
                    uint32_t sum = 0;
                    for (size_t k = 0; k < total - 1; k++) sum += s_rx_buf[k];
                    if ((uint8_t)(sum & 0xFF) == s_rx_buf[total - 1]) {
                        uint8_t cmd = s_rx_buf[3];
                        if (cmd == CH9329_RSP_GET_INFO && plen >= 3 && s_rx_buf[5] >= 0x30) {
                            s_info.valid         = true;
                            s_info.version_raw   = s_rx_buf[5];
                            s_info.usb_connected = (s_rx_buf[6] != 0);
                            s_info.num_lock      = (s_rx_buf[7] & 0x01) != 0;
                            s_info.caps_lock     = (s_rx_buf[7] & 0x02) != 0;
                            s_info.scroll_lock   = (s_rx_buf[7] & 0x04) != 0;
                            ESP_LOGI(TAG, "CH9329 V1.%u targetUSB=%d caps=%d num=%d",
                                     (unsigned)(s_info.version_raw - 0x30),
                                     (int)s_info.usb_connected,
                                     (int)s_info.caps_lock,
                                     (int)s_info.num_lock);
                        }
                    }
                    s_rx_len = 0;
                }
            }
        }
    }
}

static void ch9329_tx_task(void *arg)
{
    (void)arg;
    ch9329_tx_pkt_t pkt;
    while (1) {
        if (xQueueReceive(s_tx_q, &pkt, portMAX_DELAY) != pdTRUE) continue;
        if (!s_active || pkt.len == 0) continue;
        if (hal_usb_serial_is_open()) {
            hal_usb_serial_write(pkt.data, pkt.len);
        }
    }
}

esp_err_t ch9329_start(uint32_t baudrate)
{
    if (baudrate == 0) baudrate = CH9329_DEFAULT_BAUD;
    s_baud = baudrate;
    memset(&s_info, 0, sizeof(s_info));
    s_rx_len = 0;

    if (!s_tx_q) {
        s_tx_q = xQueueCreate(CH9329_TX_QUEUE_LEN, sizeof(ch9329_tx_pkt_t));
        if (!s_tx_q) return ESP_ERR_NO_MEM;
    } else {
        xQueueReset(s_tx_q);
    }

    if (!s_rel_timer) {
        const esp_timer_create_args_t targs = {
            .callback = tap_release_timer_cb,
            .arg = NULL,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "ch9329_rel",
        };
        esp_timer_create(&targs, &s_rel_timer);
    }

    if (!s_tx_task) {
        xTaskCreate(ch9329_tx_task, "ch9329_tx", 3072, NULL, 7, &s_tx_task);
    }

    hal_usb_serial_set_rx_cb(ch9329_rx_cb, NULL);
    esp_err_t err = hal_usb_serial_open(baudrate, 8, 0, 0);
    if (err != ESP_OK) {
        s_active = false;
        return err;
    }

    s_active = true;
    ch9329_request_info();
    ESP_LOGI(TAG, "CH9329 bridge active @ %lu bps", (unsigned long)baudrate);
    return ESP_OK;
}

void ch9329_stop(void)
{
    if (s_rel_timer) esp_timer_stop(s_rel_timer);
    if (s_active && hal_usb_serial_is_open()) {
        /* Synchronously send all-keys-release before closing so nothing sticks */
        uint8_t pkt[16];
        uint8_t zeros[8] = {0};
        size_t n = build_packet(CH9329_CMD_SEND_KB_GENERAL, zeros, 8, pkt);
        hal_usb_serial_write(pkt, n);
        uint8_t mrel[5] = { 0x01, 0, 0, 0, 0 };
        n = build_packet(CH9329_CMD_SEND_MS_REL, mrel, 5, pkt);
        hal_usb_serial_write(pkt, n);
    }
    s_active = false;
    if (s_tx_q) xQueueReset(s_tx_q);
    hal_usb_serial_set_rx_cb(NULL, NULL);
    hal_usb_serial_close();
    memset(&s_info, 0, sizeof(s_info));
    s_rx_len = 0;
}

bool ch9329_is_open(void)
{
    return s_active && hal_usb_serial_is_open();
}

uint32_t ch9329_get_baud(void)
{
    return s_baud;
}

void ch9329_request_info(void)
{
    enqueue_packet(CH9329_CMD_GET_INFO, NULL, 0);
}

bool ch9329_get_info(ch9329_info_t *out)
{
    if (out) *out = s_info;
    return s_info.valid;
}

void ch9329_send_kbd_report(uint8_t modifier, const uint8_t keys[6])
{
    if (!s_active) return;
    if (s_rel_timer) esp_timer_stop(s_rel_timer);
    uint8_t pay[8] = { modifier, 0x00, 0, 0, 0, 0, 0, 0 };
    if (keys) memcpy(&pay[2], keys, 6);
    enqueue_packet(CH9329_CMD_SEND_KB_GENERAL, pay, 8);
}

void ch9329_send_key_tap(uint8_t modifier, uint8_t hid_code)
{
    if (!s_active) return;
    uint8_t pay[8] = { modifier, 0x00, hid_code, 0, 0, 0, 0, 0 };
    enqueue_packet(CH9329_CMD_SEND_KB_GENERAL, pay, 8);
    if (s_rel_timer) {
        esp_timer_stop(s_rel_timer);
        esp_timer_start_once(s_rel_timer, 30000); /* 30 ms tap duration */
    }
}

void ch9329_release_all(void)
{
    if (!s_active) return;
    if (s_rel_timer) esp_timer_stop(s_rel_timer);
    uint8_t kzeros[8] = {0};
    enqueue_packet(CH9329_CMD_SEND_KB_GENERAL, kzeros, 8);
    uint8_t mzeros[5] = { 0x01, 0, 0, 0, 0 };
    enqueue_packet(CH9329_CMD_SEND_MS_REL, mzeros, 5);
}

void ch9329_send_mouse_rel(uint8_t buttons, int8_t dx, int8_t dy, int8_t wheel)
{
    if (!s_active) return;
    uint8_t pay[5] = {
        0x01,
        (uint8_t)(buttons & 0x07),
        (uint8_t)dx,
        (uint8_t)dy,
        (uint8_t)wheel,
    };
    enqueue_packet(CH9329_CMD_SEND_MS_REL, pay, 5);
}

void ch9329_send_mouse_abs(uint8_t buttons, uint16_t x_4096, uint16_t y_4096, int8_t wheel)
{
    if (!s_active) return;
    if (x_4096 > 4095) x_4096 = 4095;
    if (y_4096 > 4095) y_4096 = 4095;
    uint8_t pay[7] = {
        0x02,
        (uint8_t)(buttons & 0x07),
        (uint8_t)(x_4096 & 0xFF),
        (uint8_t)((x_4096 >> 8) & 0xFF),
        (uint8_t)(y_4096 & 0xFF),
        (uint8_t)((y_4096 >> 8) & 0xFF),
        (uint8_t)wheel,
    };
    enqueue_packet(CH9329_CMD_SEND_MS_ABS, pay, 7);
}

void ch9329_reset(void)
{
    if (!s_active) return;
    enqueue_packet(CH9329_CMD_RESET, NULL, 0);
}
