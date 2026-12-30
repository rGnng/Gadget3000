#include "core/screenshot.h"
#include "core/nextcloud.h"
#include "apps/app_elf.h"
#include "hal/hal_audio.h"
#include "hal/hal_sdcard.h"
#include "ui/ui_shell.h"
#include "app_config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "bsp/esp-bsp.h"
#include "esp_cache.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "miniz.h"

static const char *TAG = "g3k_scr";

static volatile bool s_busy = false;

typedef struct {
    uint16_t *fb_copy;
    int64_t   t0_us;
    bool      show_toast;
    bool      used_caps;
} scr_job_t;

static void show_toast_safe(const char *msg)
{
    if (!msg || !msg[0] || app_elf_is_running()) return;
    if (bsp_display_lock(200)) {
        if (!app_elf_is_running()) {
            ui_shell_toast(msg);
        }
        bsp_display_unlock();
    }
}

static void rotate_rgb565_to_rgb888(const uint16_t *dpi, uint8_t *rgb)
{
    /* 64x64 tile in internal SRAM: eliminates cache-thrashing strided PSRAM writes
     * when transposing the 720x1280 portrait DPI buffer to 1280x720 landscape RGB888. */
    uint8_t *tile = heap_caps_malloc(64 * 64 * 3, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!tile) tile = heap_caps_malloc(64 * 64 * 3, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);

    if (tile) {
        for (int ly0 = 0; ly0 < G3K_SCREEN_H; ly0 += 64) {
            int th = G3K_SCREEN_H - ly0;
            if (th > 64) th = 64;
            for (int lx0 = 0; lx0 < G3K_SCREEN_W; lx0 += 64) {
                for (int dy = 0; dy < 64; dy++) {
                    const int py = (G3K_SCREEN_W - 1) - (lx0 + dy);
                    const uint16_t *src = dpi + (size_t)py * G3K_SCREEN_H + ly0;
                    for (int dx = 0; dx < th; dx++) {
                        uint16_t p = src[dx];
                        uint8_t r5 = (uint8_t)((p >> 11) & 0x1Fu);
                        uint8_t g6 = (uint8_t)((p >> 5)  & 0x3Fu);
                        uint8_t b5 = (uint8_t)( p        & 0x1Fu);
                        uint8_t *dst = tile + ((size_t)dx * 64 + (size_t)dy) * 3;
                        dst[0] = (uint8_t)((r5 << 3) | (r5 >> 2));
                        dst[1] = (uint8_t)((g6 << 2) | (g6 >> 4));
                        dst[2] = (uint8_t)((b5 << 3) | (b5 >> 2));
                    }
                }
                for (int dx = 0; dx < th; dx++) {
                    memcpy(rgb + ((size_t)(ly0 + dx) * G3K_SCREEN_W + (size_t)lx0) * 3,
                           tile + (size_t)dx * 64 * 3,
                           64 * 3);
                }
            }
        }
        heap_caps_free(tile);
        return;
    }

    /* Fallback scalar transpose if SRAM + PSRAM tile allocation failed */
    for (int ly = 0; ly < G3K_SCREEN_H; ly++) {
        uint8_t *row = rgb + (size_t)ly * G3K_SCREEN_W * 3;
        for (int lx = 0; lx < G3K_SCREEN_W; lx++) {
            const int py = (G3K_SCREEN_W - 1) - lx;
            uint16_t p = dpi[(size_t)py * G3K_SCREEN_H + ly];
            uint8_t r5 = (uint8_t)((p >> 11) & 0x1Fu);
            uint8_t g6 = (uint8_t)((p >> 5)  & 0x3Fu);
            uint8_t b5 = (uint8_t)( p        & 0x1Fu);
            row[lx * 3 + 0] = (uint8_t)((r5 << 3) | (r5 >> 2));
            row[lx * 3 + 1] = (uint8_t)((g6 << 2) | (g6 >> 4));
            row[lx * 3 + 2] = (uint8_t)((b5 << 3) | (b5 >> 2));
        }
    }
}

static void screenshot_worker_task(void *arg)
{
    scr_job_t *job = (scr_job_t *)arg;
    bool used_caps = job->used_caps;
    bool ok = false;
    char fname[64] = {0};

    const size_t rgb_bytes = (size_t)G3K_SCREEN_W * G3K_SCREEN_H * 3;
    uint8_t *rgb = heap_caps_malloc(rgb_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (rgb) {
        rotate_rgb565_to_rgb888(job->fb_copy, rgb);
    }
    heap_caps_free(job->fb_copy);
    job->fb_copy = NULL;

    size_t png_len = 0;
    void *png = NULL;
    if (rgb) {
        /* Level 1 fast zlib deflate in ESP32-P4 silicon ROM: lossless & fast (~120-200ms) */
        png = tdefl_write_image_to_png_file_in_memory_ex(
            rgb, G3K_SCREEN_W, G3K_SCREEN_H, 3, &png_len, 1, 0);
        heap_caps_free(rgb);
        rgb = NULL;
    }

    if (png && png_len > 0) {
        ok = hal_sdcard_save_dcim_file("SCR", "png", png, png_len, fname, sizeof(fname));
    }
    if (png) free(png);

    uint32_t ms = (uint32_t)((esp_timer_get_time() - job->t0_us) / 1000LL);
    if (ok) {
        ESP_LOGI(TAG, "Saved %s (%u bytes in %u ms)", fname, (unsigned)png_len, (unsigned)ms);
        g3k_nextcloud_notify_dirty();
        if (job->show_toast) {
            char msg[80];
            snprintf(msg, sizeof(msg), "Saved %s", fname);
            show_toast_safe(msg);
        }
    } else {
        ESP_LOGE(TAG, "Screenshot failed (png=%p len=%u sd=%d)",
                 png, (unsigned)png_len, (int)hal_sdcard_is_mounted());
        hal_audio_play(HAL_SFX_ERROR);
        if (job->show_toast) show_toast_safe("Screenshot failed");
    }

    free(job);
    s_busy = false;
    if (used_caps) vTaskDeleteWithCaps(NULL);
    else           vTaskDelete(NULL);
}

bool g3k_screenshot_take_async(void)
{
    if (s_busy) return false;
    if (!hal_sdcard_is_mounted()) {
        hal_audio_play(HAL_SFX_ERROR);
        if (!app_elf_is_running()) ui_shell_toast("No SD card");
        return false;
    }

    size_t fb_bytes = 0;
    const uint16_t *dpi = (const uint16_t *)g3k_display_get_dpi_fb(&fb_bytes);
    const size_t need = (size_t)G3K_SCREEN_W * G3K_SCREEN_H * sizeof(uint16_t);
    if (!dpi || fb_bytes < need) {
        hal_audio_play(HAL_SFX_ERROR);
        if (!app_elf_is_running()) ui_shell_toast("Display unavailable");
        return false;
    }

    uint16_t *copy = heap_caps_malloc(need, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!copy) {
        hal_audio_play(HAL_SFX_ERROR);
        if (!app_elf_is_running()) ui_shell_toast("Out of memory");
        return false;
    }

    /* Flush PPA/DMA writes to memory before CPU copy */
    esp_cache_msync((void *)dpi, need,
                    ESP_CACHE_MSYNC_FLAG_DIR_M2C | ESP_CACHE_MSYNC_FLAG_UNALIGNED);
    memcpy(copy, dpi, need);

    scr_job_t *job = calloc(1, sizeof(scr_job_t));
    if (!job) {
        heap_caps_free(copy);
        hal_audio_play(HAL_SFX_ERROR);
        return false;
    }
    job->fb_copy    = copy;
    job->t0_us      = esp_timer_get_time();
    job->show_toast = !app_elf_is_running();
    job->used_caps  = true;

    s_busy = true;
    hal_audio_play(HAL_SFX_SHUTTER);

    if (xTaskCreatePinnedToCoreWithCaps(screenshot_worker_task, "g3k_scr", 16384, job, 2, NULL, 1,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        job->used_caps = false;
        if (xTaskCreate(screenshot_worker_task, "g3k_scr", 16384, job, 2, NULL) != pdPASS) {
            s_busy = false;
            heap_caps_free(copy);
            free(job);
            hal_audio_play(HAL_SFX_ERROR);
            if (!app_elf_is_running()) ui_shell_toast("Screenshot task error");
            return false;
        }
    }
    return true;
}
