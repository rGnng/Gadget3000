#include "hal/hal_power.h"
#include "hal/hal_wifi.h"
#include "apps/app_elf.h"
#include "core/sys_state.h"
#include "core/nc_push.h"
#include "app_config.h"

#include <string.h>
#include <stdlib.h>
#include <sys/time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "bsp/esp-bsp.h"
#include "driver/i2c_master.h"
#include "esp_sleep.h"
#include "esp_timer.h"
#include "esp_log.h"

static const char *TAG = "hal_power";

static i2c_master_dev_handle_t s_ina226_dev = NULL;
static i2c_master_dev_handle_t s_rtc_dev    = NULL;
static SemaphoreHandle_t       s_exp1_mtx   = NULL;

/* INA226 registers (0x41) */
#define INA226_REG_CONFIG    0x00
#define INA226_REG_SHUNT_V   0x01
#define INA226_REG_BUS_V     0x02

/* Tab5 IO Expander 1 (0x44) charger & poweroff control pins */
#define TAB5_CHG_ENABLE_PIN  IO_EXPANDER_PIN_NUM_7
#define TAB5_CHG_STATUS_PIN  IO_EXPANDER_PIN_NUM_6
#define TAB5_CHG_NORMAL_PIN  IO_EXPANDER_PIN_NUM_5
#define TAB5_PWROFF_PIN      IO_EXPANDER_PIN_NUM_4
#define TAB5_MIN_PACK_MV     5500
#define TAB5_MAX_PACK_MV     9000

/* RX8130CE registers (0x32) */
#define RX8130_REG_SEC       0x10
#define RX8130_REG_CTRL0     0x1E

static uint8_t bcd2dec(uint8_t v) { return (uint8_t)(((v >> 4) * 10) + (v & 0x0F)); }
static uint8_t dec2bcd(uint8_t v) { return (uint8_t)(((v / 10) << 4) | (v % 10)); }

static esp_err_t i2c_read_reg(i2c_master_dev_handle_t dev, uint8_t reg, uint8_t *buf, size_t len)
{
    if (!dev) return ESP_ERR_INVALID_STATE;
    return i2c_master_transmit_receive(dev, &reg, 1, buf, len, 50);
}

static esp_err_t i2c_write_reg(i2c_master_dev_handle_t dev, uint8_t reg, const uint8_t *data, size_t len)
{
    if (!dev) return ESP_ERR_INVALID_STATE;
    uint8_t tmp[16];
    if (len + 1 > sizeof(tmp)) return ESP_ERR_INVALID_SIZE;
    tmp[0] = reg;
    memcpy(&tmp[1], data, len);
    return i2c_master_transmit(dev, tmp, len + 1, 50);
}

static void charger_configure(bool enable)
{
    if (!s_exp1_mtx) return;
    xSemaphoreTake(s_exp1_mtx, portMAX_DELAY);
    esp_io_expander_handle_t io = bsp_io_expander1_init();
    if (io) {
        esp_io_expander_set_dir(io, TAB5_CHG_ENABLE_PIN, IO_EXPANDER_OUTPUT);
        esp_io_expander_set_level(io, TAB5_CHG_ENABLE_PIN, 0);
        esp_io_expander_set_output_mode(io, TAB5_CHG_ENABLE_PIN, IO_EXPANDER_OUTPUT_MODE_PUSH_PULL);

        esp_io_expander_set_dir(io, TAB5_CHG_STATUS_PIN, IO_EXPANDER_INPUT);

        esp_io_expander_set_dir(io, TAB5_CHG_NORMAL_PIN, IO_EXPANDER_OUTPUT);
        esp_io_expander_set_level(io, TAB5_CHG_NORMAL_PIN, 1);
        esp_io_expander_set_output_mode(io, TAB5_CHG_NORMAL_PIN, IO_EXPANDER_OUTPUT_MODE_PUSH_PULL);

        if (enable) {
            esp_io_expander_set_level(io, TAB5_CHG_ENABLE_PIN, 1);
        }
    }
    xSemaphoreGive(s_exp1_mtx);
}

static void charger_set_paused(bool paused)
{
    if (!s_exp1_mtx) return;
    xSemaphoreTake(s_exp1_mtx, portMAX_DELAY);
    esp_io_expander_handle_t io = bsp_io_expander1_init();
    if (io) {
        esp_io_expander_set_level(io, TAB5_CHG_ENABLE_PIN, paused ? 0 : 1);
    }
    xSemaphoreGive(s_exp1_mtx);
}

static bool  s_bat_ema_init  = false;
static float s_bat_v_ema     = 0.0f;
static bool  s_chg_latched   = false;
static int   s_chg_on_cnt    = 0;
static int   s_chg_off_cnt   = 0;

static volatile hal_pwr_state_t s_pwr_state       = HAL_PWR_AWAKE;
static volatile int64_t         s_last_act_us     = 0;
static volatile bool            s_idle_inhibited  = false;
static volatile uint32_t        s_contrast_scale5 = 32U;
static hal_pwr_state_cb_t       s_pwr_state_cb    = NULL;

static uint32_t calc_contrast_scale5(int br)
{
    if (br <= 0 || br >= HAL_BACKLIGHT_PWM_MIN) return 32U;
    /* Smooth perceptual mapping for 1..49% -> 8..31 (/32):
     *   50% -> 32/32 (bypassed, 0 overhead)
     *   40% -> 27/32   30% -> 22/32   20% -> 17/32   10% -> 12/32 */
    uint32_t s = 7U + (uint32_t)((br * 25 + 25) / HAL_BACKLIGHT_PWM_MIN);
    if (s < 8U)  s = 8U;
    if (s > 31U) s = 31U;
    return s;
}

void hal_power_prepare_brightness(int brightness_pct)
{
    if (brightness_pct < 0)   brightness_pct = 0;
    if (brightness_pct > 100) brightness_pct = 100;
    s_contrast_scale5 = calc_contrast_scale5(brightness_pct);
}

bool hal_power_apply_brightness(int brightness_pct)
{
    if (brightness_pct < 0)   brightness_pct = 0;
    if (brightness_pct > 100) brightness_pct = 100;

    uint32_t next_scale = calc_contrast_scale5(brightness_pct);
    bool scale_changed  = (next_scale != s_contrast_scale5);
    s_contrast_scale5   = next_scale;

    int hw_pwm = (brightness_pct == 0) ? 0
                 : (brightness_pct < HAL_BACKLIGHT_PWM_MIN ? HAL_BACKLIGHT_PWM_MIN : brightness_pct);
    bsp_display_brightness_set(hw_pwm);
    return scale_changed;
}

uint32_t hal_power_get_contrast_scale5(void)
{
    return s_contrast_scale5;
}

static void set_pwr_state(hal_pwr_state_t next)
{
    if (s_pwr_state == next) return;
    s_pwr_state = next;

    g3k_state_lock();
    int user_br = g3k_state_get()->settings.brightness;
    g3k_state_unlock();
    if (user_br < 10)  user_br = 10;
    if (user_br > 100) user_br = 100;

    if (next == HAL_PWR_AWAKE) {
        hal_power_apply_brightness(user_br);
        hal_wifi_set_sleep(false);
    } else if (next == HAL_PWR_DIMMED) {
        /* Keep hardware PWM at flicker-free 50% floor; display flush renders dim monochrome */
        bsp_display_brightness_set(HAL_BACKLIGHT_PWM_MIN);
    } else if (next == HAL_PWR_SLEEP) {
        bsp_display_brightness_set(0);
        hal_wifi_set_sleep(true);
    }

    if (s_pwr_state_cb) {
        s_pwr_state_cb(next);
    }
    g3k_nc_push_poke();
}

void hal_power_set_state_cb(hal_pwr_state_cb_t cb)
{
    s_pwr_state_cb = cb;
}

void hal_power_set_idle_inhibit(bool inhibit)
{
    s_idle_inhibited = inhibit;
    s_last_act_us = esp_timer_get_time();
    if (inhibit && s_pwr_state != HAL_PWR_AWAKE) {
        set_pwr_state(HAL_PWR_AWAKE);
    }
}

bool hal_power_is_idle_inhibited(void)
{
    return s_idle_inhibited;
}

hal_pwr_state_t hal_power_get_state(void)
{
    return s_pwr_state;
}

void hal_power_set_state(hal_pwr_state_t state)
{
    if (s_idle_inhibited && state != HAL_PWR_AWAKE) return;
    if (state == HAL_PWR_AWAKE) s_last_act_us = esp_timer_get_time();
    set_pwr_state(state);
}

void hal_power_sleep_manual(void)
{
    set_pwr_state(HAL_PWR_SLEEP);
}

void hal_power_note_activity(void)
{
    s_last_act_us = esp_timer_get_time();
    if (s_pwr_state != HAL_PWR_AWAKE) {
        set_pwr_state(HAL_PWR_AWAKE);
    }
}

uint32_t hal_power_idle_ms(void)
{
    int64_t last = s_last_act_us;
    if (last <= 0) return 60000U;
    int64_t diff = esp_timer_get_time() - last;
    if (diff <= 0) return 0U;
    int64_t ms = diff / 1000LL;
    return (ms > (int64_t)UINT32_MAX) ? UINT32_MAX : (uint32_t)ms;
}

bool hal_power_wake_if_asleep(void)
{
    s_last_act_us = esp_timer_get_time();
    if (s_pwr_state == HAL_PWR_SLEEP) {
        set_pwr_state(HAL_PWR_AWAKE);
        return true; /* Caller should swallow the wake-up event */
    }
    if (s_pwr_state == HAL_PWR_DIMMED) {
        set_pwr_state(HAL_PWR_AWAKE);
    }
    return false;
}

void hal_power_shutdown(void)
{
    ESP_LOGW(TAG, "Auto power-off triggered");
    bsp_display_brightness_set(0);

    if (s_exp1_mtx) xSemaphoreTake(s_exp1_mtx, pdMS_TO_TICKS(500));
    esp_io_expander_handle_t io = bsp_io_expander1_init();
    if (io) {
        esp_io_expander_set_dir(io, TAB5_PWROFF_PIN, IO_EXPANDER_OUTPUT);
        esp_io_expander_set_output_mode(io, TAB5_PWROFF_PIN, IO_EXPANDER_OUTPUT_MODE_PUSH_PULL);
        /* Official Tab5 poweroff pulse sequence (3x HIGH 100ms / LOW 100ms) */
        for (int i = 0; i < 3; i++) {
            esp_io_expander_set_level(io, TAB5_PWROFF_PIN, 1);
            vTaskDelay(pdMS_TO_TICKS(100));
            esp_io_expander_set_level(io, TAB5_PWROFF_PIN, 0);
            vTaskDelay(pdMS_TO_TICKS(100));
        }
    }
    if (s_exp1_mtx) xSemaphoreGive(s_exp1_mtx);

    /* Fallback if USB-C keeps power rail alive after PWROFF pulse */
    vTaskDelay(pdMS_TO_TICKS(300));
    esp_deep_sleep_start();
}

static void check_idle_power(void)
{
    if (s_idle_inhibited) {
        s_last_act_us = esp_timer_get_time();
        return;
    }
    if (s_last_act_us == 0) {
        s_last_act_us = esp_timer_get_time();
        return;
    }
    int64_t idle_sec = (esp_timer_get_time() - s_last_act_us) / 1000000LL;
    if (idle_sec < 0) idle_sec = 0;

    g3k_state_lock();
    uint16_t dim_m = g3k_state_get()->settings.dim_after_min;
    uint16_t slp_m = g3k_state_get()->settings.sleep_after_min;
    uint16_t off_m = g3k_state_get()->settings.poweroff_after_min;
    g3k_state_unlock();

    if (off_m > 0 && idle_sec >= (int64_t)off_m * 60LL) {
        hal_power_shutdown();
        return;
    }
    if (slp_m > 0 && idle_sec >= (int64_t)slp_m * 60LL) {
        if (s_pwr_state != HAL_PWR_SLEEP) set_pwr_state(HAL_PWR_SLEEP);
        return;
    }
    if (dim_m > 0 && idle_sec >= (int64_t)dim_m * 60LL) {
        if (s_pwr_state == HAL_PWR_AWAKE) set_pwr_state(HAL_PWR_DIMMED);
    }
}

/* Background battery & idle-power monitor matching M5Unified Tab5 (INA226 + IP2326):
 * Probe pack presence ONCE at boot (or while pack is absent); NEVER pause
 * CHG_EN while a battery is present, because toggling IP2326 CHG_EN resets
 * its charge-complete latch and forces repeated top-off cycles when full. */
static void battery_monitor_task(void *arg)
{
    (void)arg;
    bool pack_present = false;
    bool need_probe   = true;
    int  no_pack_wait = 0;
    int  elf_bat_div  = 0;
    s_last_act_us     = esp_timer_get_time();

    while (1) {
        check_idle_power();

        if (!s_ina226_dev) {
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }

        if (need_probe) {
            charger_set_paused(true);
            vTaskDelay(pdMS_TO_TICKS(1000));
            uint8_t bus_raw[2] = {0};
            int probe_mv = -1;
            if (i2c_read_reg(s_ina226_dev, INA226_REG_BUS_V, bus_raw, 2) == ESP_OK) {
                uint16_t bus_u16 = ((uint16_t)bus_raw[0] << 8) | bus_raw[1];
                probe_mv = (int)bus_u16 * 5 / 4;
            }
            charger_set_paused(false);

            pack_present = (probe_mv >= TAB5_MIN_PACK_MV && probe_mv <= TAB5_MAX_PACK_MV);
            g3k_state_lock();
            g3k_state_get()->battery.present = pack_present;
            if (!pack_present) {
                g3k_state_get()->battery.voltage_v  = probe_mv > 0 ? (probe_mv / 1000.0f) : 0.0f;
                g3k_state_get()->battery.current_ma = 0.0f;
                g3k_state_get()->battery.percent    = 0;
                g3k_state_get()->battery.charging   = false;
                s_bat_ema_init = false;
                s_chg_latched  = false;
                s_chg_on_cnt   = 0;
                s_chg_off_cnt  = 0;
            }
            g3k_state_unlock();

            need_probe   = false;
            no_pack_wait = 15;
            vTaskDelay(pdMS_TO_TICKS(1500));
            continue;
        }

        if (pack_present) {
            /* Throttle INA226 + IOExp1 I2C reads to every 10 s during sleep and 5 s during ELF apps */
            int bat_div = (s_pwr_state == HAL_PWR_SLEEP) ? 10 : (app_elf_is_running() ? 5 : 1);
            if (bat_div <= 1 || (++elf_bat_div >= bat_div)) {
                elf_bat_div = 0;
                hal_power_update_battery();
                g3k_state_lock();
                float v = g3k_state_get()->battery.voltage_v;
                g3k_state_unlock();

                /* Only re-probe if bus voltage leaves valid 2S NP-F550 range */
                if (v < (TAB5_MIN_PACK_MV / 1000.0f) || v > (TAB5_MAX_PACK_MV / 1000.0f)) {
                    need_probe = true;
                }
            }
        } else {
            if (--no_pack_wait <= 0) {
                need_probe = true;
            }
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

esp_err_t hal_power_init(void)
{
    if (!s_exp1_mtx) s_exp1_mtx = xSemaphoreCreateMutex();

    /* Mute onboard speaker Class-D amp on boot to eliminate idle noise floor */
    bsp_feature_enable(BSP_FEATURE_SPEAKER, false);

    /* Enable 500 mA battery charger cleanly via IO Expander 1 */
    charger_configure(true);

    i2c_master_bus_handle_t bus = bsp_i2c_get_handle();
    if (!bus) {
        ESP_LOGW(TAG, "Internal I2C bus unavailable");
        return ESP_FAIL;
    }

    /* Probe & attach INA226 (0x41) */
    if (i2c_master_probe(bus, G3K_INA226_ADDR, 50) == ESP_OK) {
        i2c_device_config_t cfg = {
            .dev_addr_length = I2C_ADDR_BIT_LEN_7,
            .device_address = G3K_INA226_ADDR,
            .scl_speed_hz = 100000,
        };
        if (i2c_master_bus_add_device(bus, &cfg, &s_ina226_dev) == ESP_OK) {
            uint8_t init_cfg[2] = { 0x45, 0x27 };
            i2c_write_reg(s_ina226_dev, INA226_REG_CONFIG, init_cfg, 2);
            ESP_LOGI(TAG, "INA226 battery monitor attached at 0x%02X", G3K_INA226_ADDR);
        }
    } else {
        ESP_LOGW(TAG, "INA226 not detected at 0x%02X", G3K_INA226_ADDR);
    }
    xTaskCreate(battery_monitor_task, "g3k_bat", 4096, NULL, 3, NULL);

    /* Probe & attach RX8130CE RTC (0x32) */
    if (i2c_master_probe(bus, G3K_RTC_RX8130_ADDR, 50) == ESP_OK) {
        i2c_device_config_t cfg = {
            .dev_addr_length = I2C_ADDR_BIT_LEN_7,
            .device_address = G3K_RTC_RX8130_ADDR,
            .scl_speed_hz = 100000,
        };
        if (i2c_master_bus_add_device(bus, &cfg, &s_rtc_dev) == ESP_OK) {
            ESP_LOGI(TAG, "RX8130CE RTC attached at 0x%02X", G3K_RTC_RX8130_ADDR);
            struct tm rtc_tm = {0};
            if (hal_rtc_read(&rtc_tm) == ESP_OK && rtc_tm.tm_year >= 120) {
                time_t t = mktime(&rtc_tm);
                struct timeval tv = { .tv_sec = t, .tv_usec = 0 };
                settimeofday(&tv, NULL);
            }
        }
    } else {
        ESP_LOGW(TAG, "RX8130CE RTC not detected at 0x%02X", G3K_RTC_RX8130_ADDR);
    }

    g3k_state_lock();
    char tz[48];
    snprintf(tz, sizeof(tz), "%s", g3k_state_get()->settings.timezone);
    g3k_state_unlock();
    hal_rtc_apply_timezone(tz);

    return ESP_OK;
}

esp_err_t hal_power_update_battery(void)
{
    if (!s_ina226_dev) return ESP_ERR_NOT_FOUND;

    uint8_t bus_raw[2] = {0}, shunt_raw[2] = {0};
    if (i2c_read_reg(s_ina226_dev, INA226_REG_BUS_V, bus_raw, 2) != ESP_OK) {
        return ESP_FAIL;
    }
    i2c_read_reg(s_ina226_dev, INA226_REG_SHUNT_V, shunt_raw, 2);

    uint16_t bus_u16 = ((uint16_t)bus_raw[0] << 8) | bus_raw[1];
    int16_t shunt_i16 = (int16_t)(((uint16_t)shunt_raw[0] << 8) | shunt_raw[1]);

    float voltage_v  = (bus_u16 * 5.0f / 4.0f) / 1000.0f;
    float shunt_mv   = shunt_i16 * 0.0025f;
    /* Positive current_ma = charging into NP-F550 pack; negative = discharging */
    float current_ma = -(shunt_mv / 0.005f);

    /* Smooth voltage with light EMA so percentage doesn't jitter on Wi-Fi bursts */
    if (!s_bat_ema_init) {
        s_bat_v_ema    = voltage_v;
        s_bat_ema_init = true;
    } else {
        s_bat_v_ema = 0.30f * voltage_v + 0.70f * s_bat_v_ema;
    }

    int pct = (int)(((s_bat_v_ema - 6.20f) / (8.30f - 6.20f)) * 100.0f);
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;

    /* External power / charging indicator with hysteresis:
     * - Plugged in & charging: current_ma > +20 mA
     * - Plugged in & 100% full (external power carries system load): current_ma ~ -5..+5 mA
     * - Unplugged (battery powering Tab5): current_ma <= -120..-500 mA
     * Keep charging icon ON whenever external power is present (even when full),
     * and turn OFF cleanly once genuine battery discharge (<= -60 mA) occurs. */
    if (!s_chg_latched) {
        if (current_ma >= -25.0f) {
            if (++s_chg_on_cnt >= 2) {
                s_chg_latched = true;
                s_chg_off_cnt = 0;
            }
        } else {
            s_chg_on_cnt = 0;
        }
    } else {
        if (current_ma <= -60.0f) {
            if (++s_chg_off_cnt >= 2) {
                s_chg_latched = false;
                s_chg_on_cnt  = 0;
            }
        } else {
            s_chg_off_cnt = 0;
        }
    }

    g3k_state_lock();
    g3k_state_t *s = g3k_state_get();
    if (s->battery.present) {
        s->battery.voltage_v  = s_bat_v_ema;
        s->battery.current_ma = current_ma;
        s->battery.percent    = pct;
        s->battery.charging   = s_chg_latched;
    }
    g3k_state_unlock();

    return ESP_OK;
}

esp_err_t hal_rtc_read(struct tm *out_tm)
{
    if (!s_rtc_dev || !out_tm) return ESP_ERR_INVALID_STATE;
    uint8_t buf[7] = {0};
    esp_err_t err = i2c_read_reg(s_rtc_dev, RX8130_REG_SEC, buf, sizeof(buf));
    if (err != ESP_OK) return err;

    memset(out_tm, 0, sizeof(*out_tm));
    out_tm->tm_sec  = bcd2dec(buf[0] & 0x7F);
    out_tm->tm_min  = bcd2dec(buf[1] & 0x7F);
    out_tm->tm_hour = bcd2dec(buf[2] & 0x3F);
    out_tm->tm_mday = bcd2dec(buf[4] & 0x3F);
    out_tm->tm_mon  = bcd2dec(buf[5] & 0x1F) - 1;
    out_tm->tm_year = bcd2dec(buf[6]) + 100;
    return ESP_OK;
}

esp_err_t hal_rtc_write(const struct tm *tm_val)
{
    if (!tm_val) return ESP_ERR_INVALID_ARG;

    struct tm copy = *tm_val;
    time_t t = mktime(&copy);
    struct timeval tv = { .tv_sec = t, .tv_usec = 0 };
    settimeofday(&tv, NULL);

    if (!s_rtc_dev) return ESP_OK;

    uint8_t stop_bit = 0x40;
    i2c_write_reg(s_rtc_dev, RX8130_REG_CTRL0, &stop_bit, 1);

    uint8_t buf[7];
    buf[0] = dec2bcd((uint8_t)tm_val->tm_sec);
    buf[1] = dec2bcd((uint8_t)tm_val->tm_min);
    buf[2] = dec2bcd((uint8_t)tm_val->tm_hour);
    buf[3] = (uint8_t)(1U << (tm_val->tm_wday % 7));
    buf[4] = dec2bcd((uint8_t)tm_val->tm_mday);
    buf[5] = dec2bcd((uint8_t)(tm_val->tm_mon + 1));
    buf[6] = dec2bcd((uint8_t)(tm_val->tm_year >= 100 ? tm_val->tm_year - 100 : 26));

    esp_err_t err = i2c_write_reg(s_rtc_dev, RX8130_REG_SEC, buf, sizeof(buf));

    uint8_t zero = 0x00;
    i2c_write_reg(s_rtc_dev, RX8130_REG_CTRL0, &zero, 1);
    return err;
}

void hal_rtc_apply_timezone(const char *posix_tz)
{
    if (!posix_tz || !posix_tz[0]) posix_tz = "UTC0";
    setenv("TZ", posix_tz, 1);
    tzset();
}
