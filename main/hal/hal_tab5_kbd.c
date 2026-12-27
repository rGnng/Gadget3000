#include "hal/hal_tab5_kbd.h"
#include "hal/hal_input.h"
#include "hal/hal_power.h"
#include "core/sys_state.h"
#include "app_config.h"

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

/* Hardcoded constant brightness for the keyboard indicator LED (0..100) */
#define KBD_LED_BRIGHTNESS_CONST  2
/* Blink cadence in DIM / SLEEP states (ms) */
#define KBD_LED_BLINK_ON_MS       500
#define KBD_LED_BLINK_PERIOD_MS   1500

static i2c_master_bus_handle_t s_ext_bus = NULL;
static i2c_master_dev_handle_t s_kbd_dev = NULL;
static volatile bool s_attached   = false;
static bool          s_led_on     = false;
static bool          s_led_synced = false;
static int64_t       s_blink_start_us = 0;

static esp_err_t kbd_write_u8(uint8_t reg, uint8_t val)
{
    uint8_t buf[2] = { reg, val };
    return i2c_master_transmit(s_kbd_dev, buf, 2, 50);
}

static esp_err_t kbd_read(uint8_t reg, uint8_t *out, size_t len)
{
    return i2c_master_transmit_receive(s_kbd_dev, &reg, 1, out, len, 50);
}

static void kbd_set_rgb(uint8_t idx, uint8_t r, uint8_t g, uint8_t b)
{
    uint8_t base = (idx == 0) ? KBD_REG_RGB1_B : KBD_REG_RGB2_B;
    kbd_write_u8(base,     b);
    kbd_write_u8(base + 1, g);
    kbd_write_u8(base + 2, r);
}

static void update_kbd_led(void)
{
    hal_pwr_state_t pwr = hal_power_get_state();
    bool want_on = false;

    if (pwr == HAL_PWR_DIMMED || pwr == HAL_PWR_SLEEP) {
        if (s_blink_start_us == 0) {
            s_blink_start_us = esp_timer_get_time();
        }
        int64_t elapsed_ms = (esp_timer_get_time() - s_blink_start_us) / 1000LL;
        if (elapsed_ms < 0) elapsed_ms = 0;
        want_on = ((elapsed_ms % KBD_LED_BLINK_PERIOD_MS) < KBD_LED_BLINK_ON_MS);
    } else {
        s_blink_start_us = 0;
        want_on = false;
    }

    if (!s_led_synced || want_on != s_led_on) {
        kbd_set_rgb(1, 0, want_on ? 255 : 0, 0);
        s_led_on     = want_on;
        s_led_synced = true;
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
            .scl_speed_hz    = 400000,
        };
        if (i2c_master_bus_add_device(s_ext_bus, &dcfg, &s_kbd_dev) != ESP_OK) {
            return false;
        }
    }
    /* Allow keyboard MCU to finish powering up after hot-plug, then configure HID mode */
    vTaskDelay(pdMS_TO_TICKS(120));
    if (kbd_write_u8(KBD_REG_MODE, 0x01) != ESP_OK) return false;
    if (kbd_write_u8(KBD_REG_INT_CFG, 0x02) != ESP_OK) return false;
    kbd_write_u8(KBD_REG_BRIGHTNESS, KBD_LED_BRIGHTNESS_CONST);
    /* Custom RGB mode: off while screen is awake, blink green on DIM/SLEEP */
    kbd_write_u8(KBD_REG_RGB_MODE, 0x01);
    kbd_set_rgb(0, 0, 0, 0);
    kbd_set_rgb(1, 0, 0, 0);
    s_led_on         = false;
    s_led_synced     = false;
    s_blink_start_us = 0;
    kbd_write_u8(KBD_REG_EVENT_NUM, 0x00);
    kbd_write_u8(KBD_REG_INT_STA, 0x00);
    return true;
}

static void tab5_kbd_task(void *arg)
{
    (void)arg;
    int probe_div = 0;

    while (1) {
        if (!s_attached) {
            if (configure_keyboard()) {
                set_attached(true);
            } else {
                vTaskDelay(pdMS_TO_TICKS(500));
                continue;
            }
        }

        /* Keep keyboard green LED synced with awake / dim / sleep state */
        update_kbd_led();

        /* Poll when INT is low (active-low) or periodically to detect detach */
        bool int_low = (gpio_get_level(G3K_EXT1_INT_GPIO) == 0);
        if (int_low || (++probe_div >= 25)) {
            probe_div = 0;
            uint8_t count = 0;
            if (kbd_read(KBD_REG_EVENT_NUM, &count, 1) != ESP_OK) {
                set_attached(false);
                vTaskDelay(pdMS_TO_TICKS(250));
                continue;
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
                    bool is_local = ((ev[0] & (HAL_MOD_LALT | HAL_MOD_RALT)) != 0) &&
                                    (ev[1] == 0x1D || ev[1] == 0x14);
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
