#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "nvs_flash.h"

#include "app_camera.h"
#include "app_cli.h"
#include "app_config.h"
#include "app_net.h"
#include "app_osd.h"
#include "app_web.h"

#define TAG "m5cam"

static void led_status_task(void *arg)
{
    (void)arg;
    while (1) {
        if (app_board_is_shutting_down()) {
            vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }
        app_cfg_t cfg;
        app_cfg_get(&cfg);
        if (!cfg.led_enable) {
            app_board_set_led(false);
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }
        app_net_status_t st;
        app_net_get_status(&st);
        if (st.ap_active && !st.wifi_connected) {
            /* Fast blink: AP config mode */
            app_board_set_led(true);
            vTaskDelay(pdMS_TO_TICKS(150));
            app_board_set_led(false);
            vTaskDelay(pdMS_TO_TICKS(150));
        } else if (!st.wifi_connected) {
            /* Medium blink: connecting Wi-Fi */
            app_board_set_led(true);
            vTaskDelay(pdMS_TO_TICKS(400));
            app_board_set_led(false);
            vTaskDelay(pdMS_TO_TICKS(400));
        } else if (st.wg_state == WG_STATE_UP) {
            /* Double-heartbeat: Wi-Fi + WireGuard UP */
            app_board_set_led(true);
            vTaskDelay(pdMS_TO_TICKS(100));
            app_board_set_led(false);
            vTaskDelay(pdMS_TO_TICKS(120));
            app_board_set_led(true);
            vTaskDelay(pdMS_TO_TICKS(100));
            app_board_set_led(false);
            vTaskDelay(pdMS_TO_TICKS(2000));
        } else {
            /* Gentle heartbeat: Wi-Fi ready */
            app_board_set_led(true);
            vTaskDelay(pdMS_TO_TICKS(80));
            app_board_set_led(false);
            vTaskDelay(pdMS_TO_TICKS(2000));
        }
    }
}

void app_main(void)
{
    /* 1. Latch Timer Camera F battery power ASAP */
    app_board_init();
    ESP_LOGI(TAG, "=== M5Cam Stream starting ===");

    /* 2. Init NVS */
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    /* 3. Load config */
    app_cfg_t cfg;
    app_cfg_load(&cfg);

    /* 4. Init OV3660 camera & zero-copy JPEG timestamp OSD */
    app_osd_init();
    app_camera_init(&cfg);

    /* 5. Init Wi-Fi + WireGuard */
    app_net_init(&cfg);

    /* 6. Start Web UI (:80) and MJPEG Stream (:81/stream) */
    app_web_start();

    /* 7. Serial CLI (115200) & LED status indicator */
    app_cli_start();
    xTaskCreate(led_status_task, "led_st", 2048, NULL, 2, NULL);
}
