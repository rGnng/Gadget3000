#include "hal/hal_tab5_kbd.h"
#include "hal/hal_input.h"
#include "hal/hal_power.h"
#include "core/sys_state.h"
#include "core/nextcloud.h"
#include "core/caldav.h"
#include "app_config.h"

#include <math.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/i2c_master.h"
#include "driver/gpio.h"
#include "bsp/m5stack_tab5.h"
#include "esp_timer.h"
#include "esp_log.h"

static const char *TAG = "hal_tab5_kbd";

/* Tab5 Keyboard I2C Registers (M5STACK-A164 Protocol V1.0) */
#define KBD_REG_INT_CFG    0x00
#define KBD_REG_INT_STA    0x01
#define KBD_REG_EVENT_NUM  0x02
#define KBD_REG_BRIGHTNESS 0x03
#define KBD_REG_MODE       0x10 /* [0]=0:Normal, 1:HID, 2:Character */
#define KBD_REG_RGB_MODE   0x11 /* 0:Bind (firmware), 1:Custom (host RGB) */
#define KBD_REG_HID_EVENT  0x30 /* 2 bytes: [modifier, keycode], 0xFF if empty */
#define KBD_REG_RGB1_B     0x60
#define KBD_REG_RGB1_G     0x61
#define KBD_REG_RGB1_R     0x62
#define KBD_REG_RGB2_B     0x64
#define KBD_REG_RGB2_G     0x65
#define KBD_REG_RGB2_R     0x66

/* Use full brightness scale in Custom RGB mode so r/g/b control exact 8-bit WS2812E
 * PWM levels (0..12) for smooth low-glare breathing instead of coarse 0..5 quantization. */
#define KBD_LED_BRIGHTNESS_CUSTOM 100
#define KBD_LED_SLEEP_PEAK        8     /* Calm green breath peak while screen is off */
#define KBD_LED_SYNC_PEAK         10    /* Gentle blue breath peak during Nextcloud sync */
#define KBD_LED_ERR_LEVEL         12    /* Crisp red error flash level */
#define KBD_LED_SLEEP_PERIOD_MS   2400
#define KBD_LED_SYNC_PERIOD_MS    1400
#define KBD_LED_ERR_ON_MS         180
#define KBD_LED_ERR_PERIOD_MS     360
#define KBD_LED_ERR_FLASHES       3

typedef enum {
    LED_MODE_OFF = 0,
    LED_MODE_SLEEP_BREATH,
    LED_MODE_SYNC_BREATH,
    LED_MODE_ERR_FLASH,
} kbd_led_mode_t;

static i2c_master_bus_handle_t s_ext_bus = NULL;
static i2c_master_dev_handle_t s_kbd_dev = NULL;
static volatile bool     s_attached      = false;
static volatile uint32_t s_sync_err_seq  = 0;
static uint32_t          s_seen_err_seq  = 0;
static bool              s_err_pending   = false;
static kbd_led_mode_t    s_led_mode      = LED_MODE_OFF;
static int64_t           s_mode_start_us = 0;
static uint8_t           s_led_r         = 0;
static uint8_t           s_led_g         = 0;
static uint8_t           s_led_b         = 0;
static uint8_t           s_led_bri       = 0xFF;
static bool              s_led_synced    = false;

static esp_err_t kbd_write_u8(uint8_t reg, uint8_t val)
{
    uint8_t buf[2] = { reg, val };
    return i2c_master_transmit(s_kbd_dev, buf, 2, 50);
}

static esp_err_t kbd_read(uint8_t reg, uint8_t *out, size_t len)
{
    return i2c_master_transmit_receive(s_kbd_dev, &reg, 1, out, len, 50);
}

static esp_err_t kbd_write_regs(uint8_t start_reg, const uint8_t *vals, size_t len)
{
    uint8_t buf[10];
    if (len == 0 || len + 1 > sizeof(buf)) return ESP_ERR_INVALID_ARG;
    buf[0] = start_reg;
    memcpy(&buf[1], vals, len);
    return i2c_master_transmit(s_kbd_dev, buf, len + 1, 50);
}

static esp_err_t kbd_set_rgb(uint8_t idx, uint8_t r, uint8_t g, uint8_t b)
{
    uint8_t base = (idx == 0) ? KBD_REG_RGB1_B : KBD_REG_RGB2_B;
    uint8_t bgr[3] = { b, g, r };
    return kbd_write_regs(base, bgr, sizeof(bgr));
}

static uint8_t breath_level(int64_t elapsed_ms, int period_ms, uint8_t peak, bool deep_rest)
{
    if (elapsed_ms <= 0 || elapsed_ms >= period_ms) return 0;
    float phase = (float)elapsed_ms / (float)period_ms;
    float u = 0.5f * (1.0f - cosf(2.0f * 3.14159265f * phase));
    float shaped = deep_rest ? (u * u) : (u * sqrtf(u));
    int val = (int)lroundf(shaped * (float)peak);
    if (val < 0) val = 0;
    if (val > peak) val = peak;
    return (uint8_t)val;
}

static void update_kbd_led(void)
{
    int64_t now_us = esp_timer_get_time();
    bool nc_syncing = g3k_nextcloud_is_busy() || g3k_caldav_is_syncing();
    bool pwr_sleep  = (hal_power_get_state() == HAL_PWR_SLEEP);

    uint32_t err_seq = s_sync_err_seq;
    if (err_seq != s_seen_err_seq) {
        s_seen_err_seq = err_seq;
        s_err_pending  = true;
    }

    uint8_t r = 0, g = 0, b = 0;

    if (s_led_mode == LED_MODE_SYNC_BREATH) {
        int64_t elapsed_ms = (now_us - s_mode_start_us) / 1000LL;
        if (elapsed_ms < 0) elapsed_ms = 0;

        if (elapsed_ms < KBD_LED_SYNC_PERIOD_MS) {
            /* Always finish the active blue breathing cycle smoothly to 0 */
            b = breath_level(elapsed_ms, KBD_LED_SYNC_PERIOD_MS, KBD_LED_SYNC_PEAK, false);
        } else if (nc_syncing) {
            /* Sync still running: begin next cycle seamlessly */
            s_mode_start_us = now_us;
            b = 0;
        } else if (s_err_pending) {
            s_err_pending   = false;
            s_led_mode      = LED_MODE_ERR_FLASH;
            s_mode_start_us = now_us;
            r = KBD_LED_ERR_LEVEL;
        } else if (pwr_sleep) {
            s_led_mode      = LED_MODE_SLEEP_BREATH;
            s_mode_start_us = now_us;
        } else {
            s_led_mode      = LED_MODE_OFF;
            s_mode_start_us = now_us;
        }
    } else if (s_led_mode == LED_MODE_ERR_FLASH) {
        int64_t elapsed_ms = (now_us - s_mode_start_us) / 1000LL;
        if (elapsed_ms < 0) elapsed_ms = 0;
        int total_ms = KBD_LED_ERR_PERIOD_MS * KBD_LED_ERR_FLASHES;

        if (elapsed_ms < total_ms) {
            int phase_ms = (int)(elapsed_ms % KBD_LED_ERR_PERIOD_MS);
            if (phase_ms < KBD_LED_ERR_ON_MS) {
                r = KBD_LED_ERR_LEVEL;
            }
        } else if (s_err_pending) {
            s_err_pending   = false;
            s_mode_start_us = now_us;
            r = KBD_LED_ERR_LEVEL;
        } else if (nc_syncing) {
            s_led_mode      = LED_MODE_SYNC_BREATH;
            s_mode_start_us = now_us;
        } else if (pwr_sleep) {
            s_led_mode      = LED_MODE_SLEEP_BREATH;
            s_mode_start_us = now_us;
        } else {
            s_led_mode      = LED_MODE_OFF;
            s_mode_start_us = now_us;
        }
    } else if (s_led_mode == LED_MODE_SLEEP_BREATH) {
        if (nc_syncing) {
            s_led_mode      = LED_MODE_SYNC_BREATH;
            s_mode_start_us = now_us;
        } else if (s_err_pending) {
            s_err_pending   = false;
            s_led_mode      = LED_MODE_ERR_FLASH;
            s_mode_start_us = now_us;
            r = KBD_LED_ERR_LEVEL;
        } else if (!pwr_sleep) {
            s_led_mode      = LED_MODE_OFF;
            s_mode_start_us = now_us;
        } else {
            int64_t elapsed_ms = (now_us - s_mode_start_us) / 1000LL;
            if (elapsed_ms < 0) elapsed_ms = 0;
            g = breath_level(elapsed_ms % KBD_LED_SLEEP_PERIOD_MS,
                             KBD_LED_SLEEP_PERIOD_MS, KBD_LED_SLEEP_PEAK, true);
        }
    } else {
        /* LED_MODE_OFF */
        if (nc_syncing) {
            s_led_mode      = LED_MODE_SYNC_BREATH;
            s_mode_start_us = now_us;
        } else if (s_err_pending) {
            s_err_pending   = false;
            s_led_mode      = LED_MODE_ERR_FLASH;
            s_mode_start_us = now_us;
            r = KBD_LED_ERR_LEVEL;
        } else if (pwr_sleep) {
            s_led_mode      = LED_MODE_SLEEP_BREATH;
            s_mode_start_us = now_us;
        }
    }

    uint8_t bri = (r | g | b) ? KBD_LED_BRIGHTNESS_CUSTOM : 0;
    if (!s_led_synced || r != s_led_r || g != s_led_g || b != s_led_b || bri != s_led_bri) {
        esp_err_t err = ESP_OK;
        bool need_bri = (!s_led_synced || s_led_bri != bri);
        /* Set RGB atomically before changing brightness. When brightness changes,
         * wait 5ms for the keyboard STM32 WS2812 DMA + rgb_update() to finish so its
         * non-atomic flag clear cannot swallow rgb_brightness_update_flag. */
        err = kbd_set_rgb(1, r, g, b);
        if (err == ESP_OK && need_bri) {
            vTaskDelay(pdMS_TO_TICKS(5));
            err = kbd_write_u8(KBD_REG_BRIGHTNESS, bri);
        }
        if (err == ESP_OK) {
            s_led_r      = r;
            s_led_g      = g;
            s_led_b      = b;
            s_led_bri    = bri;
            s_led_synced = true;
        }
    }
}

static void set_attached(bool attached)
{
    if (s_attached == attached) return;
    s_attached = attached;
    g3k_state_lock();
    g3k_state_get()->periph.tab5_kbd_attached = attached;
    g3k_state_update_periph_mask(&g3k_state_get()->periph);
    g3k_state_unlock();
    ESP_LOGI(TAG, "Tab5 Keyboard %s", attached ? "attached" : "detached");
}

static bool configure_keyboard(void)
{
    if (i2c_master_probe(s_ext_bus, G3K_TAB5_KBD_ADDR, 30) != ESP_OK) {
        return false;
    }
    if (!s_kbd_dev) {
        i2c_device_config_t dcfg = {
            .dev_addr_length = I2C_ADDR_BIT_LEN_7,
            .device_address  = G3K_TAB5_KBD_ADDR,
            .scl_speed_hz    = 100000, /* 100 kHz: rock-solid with keyboard MCU I2C slave on cold boot */
        };
        if (i2c_master_bus_add_device(s_ext_bus, &dcfg, &s_kbd_dev) != ESP_OK) {
            return false;
        }
    }
    /* Allow keyboard MCU to finish cold-boot power-up before writing control registers */
    vTaskDelay(pdMS_TO_TICKS(150));

    /* 1. Kill brightness FIRST and wait 5ms for STM32 rgb_update() + WS2812 DMA to
     * finish. In M5Tab5-Keyboard-Internal-FW (user_rgb.c), rgb_update() clears all
     * update flags AFTER update_indicator_buffer()/rgb_send() without masking I2C IRQ;
     * back-to-back BRIGHTNESS->RGB_MODE writes can race with rgb_update(), latching
     * BIND-mode LEDs at 100% brightness while swallowing rgb_mode_update_flag. */
    if (kbd_write_u8(KBD_REG_BRIGHTNESS, 0) != ESP_OK) return false;
    vTaskDelay(pdMS_TO_TICKS(5));

    /* 2. Atomically switch both KEYBOARD_MODE=HID (1) and RGB_MODE=USER (1) in one
     * I2C burst so the STM32 never renders HID indicator LEDs in BIND mode. */
    const uint8_t modes[2] = { 0x01, 0x01 };
    if (kbd_write_regs(KBD_REG_MODE, modes, sizeof(modes)) != ESP_OK) return false;
    vTaskDelay(pdMS_TO_TICKS(5));

    /* 3. Zero both LEDs (0x60..0x66) atomically in one burst, then configure INT */
    const uint8_t zero_rgb[7] = { 0 };
    if (kbd_write_regs(KBD_REG_RGB1_B, zero_rgb, sizeof(zero_rgb)) != ESP_OK) return false;
    if (kbd_write_u8(KBD_REG_INT_CFG, 0x02) != ESP_OK) return false;

    /* 4. Read-back verify MODE, RGB_MODE, and BRIGHTNESS */
    uint8_t mode_rb[2] = { 0xFF, 0xFF };
    uint8_t bri_rb = 0xFF;
    if (kbd_read(KBD_REG_MODE, mode_rb, sizeof(mode_rb)) != ESP_OK ||
        mode_rb[0] != 0x01 || mode_rb[1] != 0x01) {
        ESP_LOGW(TAG, "Keyboard mode verify failed (mode=0x%02X rgb=0x%02X); retrying",
                 mode_rb[0], mode_rb[1]);
        return false;
    }
    if (kbd_read(KBD_REG_BRIGHTNESS, &bri_rb, 1) != ESP_OK || bri_rb != 0x00) {
        ESP_LOGW(TAG, "Keyboard brightness verify failed (got %u); retrying", bri_rb);
        return false;
    }

    s_led_r = s_led_g = s_led_b = 0;
    s_led_bri        = 0;
    s_led_synced     = true;
    s_led_mode       = LED_MODE_OFF;
    s_mode_start_us  = 0;
    kbd_write_u8(KBD_REG_EVENT_NUM, 0x00);
    kbd_write_u8(KBD_REG_INT_STA, 0x00);
    return true;
}

static void tab5_kbd_task(void *arg)
{
    (void)arg;
    int probe_div = 0;
    int verify_div = 0;

    while (1) {
        if (!s_attached) {
            if (configure_keyboard()) {
                set_attached(true);
                probe_div  = 0;
                verify_div = 0;
            } else {
                vTaskDelay(pdMS_TO_TICKS(500));
                continue;
            }
        }

        /* Keep keyboard status LED synced: off while screen is on, smooth breath on sync/sleep */
        update_kbd_led();

        /* Poll when INT is low (active-low) or periodically to detect detach / MCU self-reset */
        bool int_low = (gpio_get_level(G3K_EXT1_INT_GPIO) == 0);
        if (int_low || (++probe_div >= 25)) {
            probe_div = 0;
            uint8_t count = 0;
            if (kbd_read(KBD_REG_EVENT_NUM, &count, 1) != ESP_OK) {
                set_attached(false);
                vTaskDelay(pdMS_TO_TICKS(250));
                continue;
            }
            /* Every ~1.5s verify keyboard MCU did not reset back to default Bind/bright mode */
            if (!int_low && (++verify_div >= 5)) {
                verify_div = 0;
                uint8_t mode_rb[2] = { 0xFF, 0xFF };
                if (kbd_read(KBD_REG_MODE, mode_rb, sizeof(mode_rb)) != ESP_OK ||
                    mode_rb[0] != 0x01 || mode_rb[1] != 0x01) {
                    ESP_LOGW(TAG, "Keyboard config drifted (mode=0x%02X rgb=0x%02X); reconfiguring",
                             mode_rb[0], mode_rb[1]);
                    set_attached(false);
                    vTaskDelay(pdMS_TO_TICKS(100));
                    continue;
                }
            }
            if (count > 32) count = 32;
            while (count > 0) {
                uint8_t ev[2] = { 0xFF, 0xFF };
                if (kbd_read(KBD_REG_HID_EVENT, ev, 2) != ESP_OK) {
                    set_attached(false);
                    break;
                }
                if (ev[0] == 0xFF && ev[1] == 0xFF) break;
                if (ev[1] != 0x00 && ev[1] != 0xFF) {
                    bool is_local = (ev[1] == 0x46) ||
                                    (((ev[0] & (HAL_MOD_LALT | HAL_MOD_RALT)) != 0) &&
                                     (ev[1] == 0x1D || ev[1] == 0x14 || ev[1] == 0x13));
                    uint8_t keys6[6] = { ev[1], 0, 0, 0, 0, 0 };
                    if (is_local || !hal_input_dispatch_raw_kbd(ev[0], keys6, true)) {
                        hal_input_push_hid_key(ev[0], ev[1]);
                    }
                }
                count--;
            }
            if (int_low) {
                kbd_write_u8(KBD_REG_INT_STA, 0x00);
            }
        }
        vTaskDelay(pdMS_TO_TICKS(12));
    }
}

esp_err_t hal_tab5_kbd_init(void)
{
    /* Configure Ext.Port1 INT pin (GPIO50, active-low input with pull-up) */
    gpio_config_t io_cfg = {
        .pin_bit_mask = (1ULL << G3K_EXT1_INT_GPIO),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&io_cfg);

    /* Use the I2C port not claimed by BSP internal bus */
    i2c_port_num_t ext_port = (BSP_I2C_NUM == I2C_NUM_0) ? I2C_NUM_1 : I2C_NUM_0;
    i2c_master_bus_config_t bus_cfg = {
        .i2c_port = ext_port,
        .sda_io_num = G3K_EXT1_I2C_SDA,
        .scl_io_num = G3K_EXT1_I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    esp_err_t err = i2c_new_master_bus(&bus_cfg, &s_ext_bus);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Failed to init Ext.Port1 I2C bus (%s)", esp_err_to_name(err));
        return err;
    }

    xTaskCreate(tab5_kbd_task, "tab5_kbd", 4096, NULL, 6, NULL);
    ESP_LOGI(TAG, "Tab5 Keyboard driver started (I2C%d SDA=%d SCL=%d INT=%d)",
             (int)ext_port, G3K_EXT1_I2C_SDA, G3K_EXT1_I2C_SCL, G3K_EXT1_INT_GPIO);
    return ESP_OK;
}

bool hal_tab5_kbd_is_attached(void)
{
    return s_attached;
}

void hal_tab5_kbd_notify_sync_error(void)
{
    s_sync_err_seq++;
}
