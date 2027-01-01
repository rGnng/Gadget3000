#include "app_config.h"
#include "core/sys_state.h"
#include "core/fonts.h"
#include "core/ime.h"
#include "core/theme.h"
#include "core/nextcloud.h"
#include "core/httpd_cfg.h"
#include "core/timer_svc.h"
#include "hal/hal_power.h"
#include "hal/hal_audio.h"
#include "hal/hal_sdcard.h"
#include "hal/hal_wifi.h"
#include "hal/hal_bt.h"
#include "hal/hal_tab5_kbd.h"
#include "hal/hal_usb.h"
#include "hal/hal_input.h"
#include "hal/hal_launcher.h"
#include "ui/ui_shell.h"

#include "nvs_flash.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_lcd_mipi_dsi.h"
#include "bsp/esp-bsp.h"
#include "esp_app_desc.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_log.h"

static const char *TAG = "gadget3000";

static void  *s_dpi_fb    = NULL;
static size_t s_dpi_fb_sz = 0;

void *g3k_display_get_dpi_fb(size_t *out_sz)
{
    if (out_sz) *out_sz = s_dpi_fb_sz;
    return s_dpi_fb;
}

static void wireless_init_task(void *arg)
{
    (void)arg;
    hal_wifi_init();
    hal_bt_init();
    g3k_nextcloud_init();
#ifdef CONFIG_G3K_WEB_PORTAL
    g3k_httpd_start();
#endif
    vTaskDelete(NULL);
}

void app_main(void)
{
    esp_reset_reason_t rr = esp_reset_reason();
    ESP_LOGI(TAG, "Starting %s %s (%s) rst=%d", G3K_APP_NAME, esp_app_get_description()->version, G3K_HW_TARGET, (int)rr);

    /* 1. NVS */
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    /* 2. Central state (NVS fallback) + mount SD card & load /sdcard/Gadget3000/config.json */
    ESP_ERROR_CHECK(g3k_state_init());
    g3k_cfg_init();
    if (hal_sdcard_mount() == ESP_OK) {
        g3k_state_load_sd();
    }
    hal_sdcard_start_monitor();

    /* 3. Tab5 I2C + Display (mpdtab5 full-screen PSRAM double buffer + 32KB PSRAM LVGL stack + PPA rotation) */
    ESP_ERROR_CHECK(bsp_i2c_init());
    bsp_display_cfg_t disp_cfg = {
        .lvgl_port_cfg = ESP_LVGL_PORT_INIT_CONFIG(),
        .buffer_size = BSP_LCD_H_RES * BSP_LCD_V_RES,
        .double_buffer = true,
        .flags = {
            .buff_dma = true,
            .buff_spiram = true,
            .sw_rotate = true,
        },
    };
    disp_cfg.lvgl_port_cfg.task_stack = 32 * 1024;
    disp_cfg.lvgl_port_cfg.task_stack_caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
    disp_cfg.lvgl_port_cfg.task_affinity = 0;
    lv_display_t *disp = bsp_display_start_with_config(&disp_cfg);
    if (!disp) {
        ESP_LOGE(TAG, "Display init failed!");
        return;
    }

    /* Extract MIPI-DSI DPI framebuffer from esp_lvgl_port display context for direct PPA video blits */
    typedef struct {
        int                       disp_type;    /* LVGL_PORT_DISP_TYPE_DSI == 1 */
        esp_lcd_panel_io_handle_t io_handle;
        esp_lcd_panel_handle_t    panel_handle;
    } g3k_disp_ctx_head_t;
    const g3k_disp_ctx_head_t *dctx = (const g3k_disp_ctx_head_t *)lv_display_get_driver_data(disp);
    if (dctx && dctx->disp_type == 1 && dctx->panel_handle) {
        void *fb = NULL;
        if (esp_lcd_dpi_panel_get_frame_buffer(dctx->panel_handle, 1, &fb) == ESP_OK && fb) {
            s_dpi_fb    = fb;
            s_dpi_fb_sz = (size_t)BSP_LCD_H_RES * BSP_LCD_V_RES * 2;
            ESP_LOGI(TAG, "Direct DPI framebuffer ready: %p (%u bytes, align=%u)",
                     s_dpi_fb, (unsigned)s_dpi_fb_sz, (unsigned)((uintptr_t)s_dpi_fb & 127));
        }
    }

    g3k_state_lock();
    int brightness = g3k_state_get()->settings.brightness;
    int font_delta = g3k_state_get()->settings.font_delta;
    uint8_t ime_scheme = g3k_state_get()->settings.ime_scheme;
    g3k_state_unlock();

    g3k_ime_init();
    g3k_ime_set_cn_scheme(ime_scheme == 1 ? G3K_IME_WB86 : G3K_IME_PY);

    hal_power_prepare_brightness(brightness);

    bsp_display_lock(0);
    bsp_display_rotate(disp, LV_DISPLAY_ROTATION_90);
    g3k_fonts_init(font_delta);
    g3k_theme_init(disp);
    hal_input_init(disp);
    ui_shell_init();
    bsp_display_unlock();

    /* Turn on backlight with saved brightness (PWM floored at 50% to prevent Tab5 flicker) */
    hal_power_apply_brightness(brightness);

    /* 4. Hardware peripherals */
    hal_power_init();
    hal_audio_init();
    g3k_timer_svc_init();
    hal_tab5_kbd_init();
    hal_usb_init();
    hal_launcher_init();
    xTaskCreate(wireless_init_task, "g3k_net_init", 8192, NULL, 4, NULL);

    /* Confirm OTA boot valid so bootloader does not roll back to factory OTA stub */
    esp_ota_mark_app_valid_cancel_rollback();

    ESP_LOGI(TAG, "%s ready", G3K_APP_NAME);
}
