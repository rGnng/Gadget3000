#include "app_camera.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "esp_camera.h"
#include "esp_log.h"
#include "esp_psram.h"
#include "esp_sleep.h"
#include "esp_wifi.h"

#define TAG "app_cam"

static bool s_cam_ready = false;
static volatile bool s_shutting_down = false;
static char s_sensor_name[24] = "none";

void app_board_init(void)
{
    gpio_hold_dis(BOARD_PIN_BAT_HOLD);

    /* Latch battery power on M5Stack Timer Camera F */
    gpio_config_t hold = {
        .pin_bit_mask = (1ULL << BOARD_PIN_BAT_HOLD) | (1ULL << BOARD_PIN_LED),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&hold);
    gpio_set_level(BOARD_PIN_BAT_HOLD, 1);
    gpio_set_level(BOARD_PIN_LED, 1);
}

void app_board_set_led(bool on)
{
    gpio_set_level(BOARD_PIN_LED, on ? 1 : 0);
}

bool app_board_is_shutting_down(void)
{
    return s_shutting_down;
}

void app_board_power_off(void)
{
    if (s_shutting_down) return;
    s_shutting_down = true;
    ESP_LOGW(TAG, "Powering off (dropping BAT_HOLD GPIO%d)...", BOARD_PIN_BAT_HOLD);

    /* Rapid 3-blink confirmation on status LED */
    for (int i = 0; i < 3; i++) {
        gpio_set_level(BOARD_PIN_LED, 1);
        vTaskDelay(pdMS_TO_TICKS(60));
        gpio_set_level(BOARD_PIN_LED, 0);
        vTaskDelay(pdMS_TO_TICKS(60));
    }

    esp_wifi_stop();
    gpio_set_level(BOARD_PIN_LED, 0);

    /* Cut battery power latch and enter deep sleep */
    gpio_set_level(BOARD_PIN_BAT_HOLD, 0);
    gpio_hold_en(BOARD_PIN_BAT_HOLD);
    esp_deep_sleep_start();
}

esp_err_t app_camera_apply_cfg(const app_cfg_t *cfg)
{
    if (!s_cam_ready || !cfg) return ESP_ERR_INVALID_STATE;
    sensor_t *s = esp_camera_sensor_get();
    if (!s) return ESP_FAIL;

    /* Set PLL & base mode first via set_framesize, then override with binned 16:9 raw window if requested */
    if (s->id.PID == OV3660_PID && (cfg->cam_framesize == 3 || cfg->cam_framesize == 4) && s->set_res_raw) {
        int out_w = (cfg->cam_framesize == 3) ? 640 : 896;
        int out_h = (cfg->cam_framesize == 3) ? 360 : 504;
        s->set_framesize(s, FRAMESIZE_SVGA);
        /* OV3660 16:9 crop (1920x1080) with 2x2 hardware binning (total_y = 662) -> high FPS! */
        s->set_res_raw(s, 64, 242, 2015, 1333, 8, 2, 2172, 662, out_w, out_h, true, true);
    } else {
        framesize_t fs = FRAMESIZE_VGA;
        switch (cfg->cam_framesize) {
        case 0: fs = FRAMESIZE_QVGA; break;
        case 1: fs = FRAMESIZE_VGA;  break;
        case 2: fs = FRAMESIZE_SVGA; break;
        case 3: fs = FRAMESIZE_VGA;  break;
        case 4: fs = FRAMESIZE_SVGA; break;
        default: fs = FRAMESIZE_VGA; break;
        }
        s->set_framesize(s, fs);
    }

    s->set_quality(s, cfg->cam_quality);
    s->set_hmirror(s, cfg->cam_hmirror ? 1 : 0);
    /* OV3660 on Timer Camera F is mounted vertically inverted relative to OV2640 */
    bool vflip = cfg->cam_vflip;
    if (s->id.PID == OV3660_PID) {
        vflip = !vflip;
    }
    s->set_vflip(s, vflip ? 1 : 0);
    return ESP_OK;
}

esp_err_t app_camera_init(const app_cfg_t *cfg)
{
    bool has_psram = esp_psram_is_initialized();
    ESP_LOGI(TAG, "PSRAM initialized=%d size=%u", has_psram,
             has_psram ? (unsigned)esp_psram_get_size() : 0U);

    camera_config_t c = {
        .pin_pwdn     = CAM_PIN_PWDN,
        .pin_reset    = CAM_PIN_RESET,
        .pin_xclk     = CAM_PIN_XCLK,
        .pin_sccb_sda = CAM_PIN_SIOD,
        .pin_sccb_scl = CAM_PIN_SIOC,
        .pin_d7       = CAM_PIN_D7,
        .pin_d6       = CAM_PIN_D6,
        .pin_d5       = CAM_PIN_D5,
        .pin_d4       = CAM_PIN_D4,
        .pin_d3       = CAM_PIN_D3,
        .pin_d2       = CAM_PIN_D2,
        .pin_d1       = CAM_PIN_D1,
        .pin_d0       = CAM_PIN_D0,
        .pin_vsync    = CAM_PIN_VSYNC,
        .pin_href     = CAM_PIN_HREF,
        .pin_pclk     = CAM_PIN_PCLK,

        .xclk_freq_hz = 20000000,
        .ledc_timer   = LEDC_TIMER_0,
        .ledc_channel = LEDC_CHANNEL_0,
        .pixel_format = PIXFORMAT_JPEG,
        /* Allocate up to XGA in PSRAM (all <= XGA use OV3660 2x2 binning for high FPS) */
        .frame_size   = has_psram ? FRAMESIZE_XGA : FRAMESIZE_VGA,
        .jpeg_quality = cfg ? cfg->cam_quality : 14,
        .fb_count     = has_psram ? 3 : 1,
        .fb_location  = has_psram ? CAMERA_FB_IN_PSRAM : CAMERA_FB_IN_DRAM,
        .grab_mode    = CAMERA_GRAB_LATEST,
    };

    esp_err_t err = esp_camera_init(&c);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_camera_init failed: %s", esp_err_to_name(err));
        s_cam_ready = false;
        return err;
    }

    s_cam_ready = true;
    sensor_t *s = esp_camera_sensor_get();
    if (s) {
        if (s->id.PID == OV3660_PID) {
            snprintf(s_sensor_name, sizeof(s_sensor_name), "OV3660");
            /* Improve default OV3660 exposure & color; keep aec2 (Night Mode!) OFF for high FPS */
            s->set_brightness(s, 1);
            s->set_saturation(s, -1);
            s->set_whitebal(s, 1);
            s->set_awb_gain(s, 1);
            s->set_exposure_ctrl(s, 1);
            s->set_aec2(s, 0);
            s->set_gain_ctrl(s, 1);
            s->set_lenc(s, 1);
        } else if (s->id.PID == OV2640_PID) {
            snprintf(s_sensor_name, sizeof(s_sensor_name), "OV2640");
        } else {
            snprintf(s_sensor_name, sizeof(s_sensor_name), "PID-0x%04X", s->id.PID);
        }
        ESP_LOGI(TAG, "Camera ready: %s", s_sensor_name);
    }

    if (cfg) {
        app_camera_apply_cfg(cfg);
    }
    return ESP_OK;
}

bool app_camera_is_ready(void)
{
    return s_cam_ready;
}

const char *app_camera_sensor_name(void)
{
    return s_sensor_name;
}
