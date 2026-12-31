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

typedef struct {
    uint8_t *data;
    size_t   len;
    size_t   cap;
    bool     oom;
} png_vec_t;

static bool png_vec_append(png_vec_t *v, const void *src, size_t n)
{
    if (v->oom) return false;
    if (n == 0) return true;
    if (v->len + n > v->cap) {
        size_t ncap = v->cap ? v->cap : (256 * 1024);
        while (ncap < v->len + n) ncap *= 2;
        uint8_t *nb = heap_caps_realloc(v->data, ncap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!nb) {
            v->oom = true;
            return false;
        }
        v->data = nb;
        v->cap  = ncap;
    }
    memcpy(v->data + v->len, src, n);
    v->len += n;
    return true;
}

static mz_bool png_put_cb(const void *pBuf, int len, void *pUser)
{
    if (len <= 0) return MZ_TRUE;
    return png_vec_append((png_vec_t *)pUser, pBuf, (size_t)len) ? MZ_TRUE : MZ_FALSE;
}

static void png_put_be32(uint8_t *dst, uint32_t v)
{
    dst[0] = (uint8_t)(v >> 24);
    dst[1] = (uint8_t)(v >> 16);
    dst[2] = (uint8_t)(v >> 8);
    dst[3] = (uint8_t)(v & 0xFF);
}

static bool png_write_chunk(png_vec_t *v, const char tag[4], const uint8_t *payload, uint32_t plen)
{
    uint8_t hdr[8];
    png_put_be32(hdr, plen);
    memcpy(hdr + 4, tag, 4);
    if (!png_vec_append(v, hdr, 8)) return false;
    if (plen > 0 && !png_vec_append(v, payload, plen)) return false;
    mz_ulong crc = mz_crc32(MZ_CRC32_INIT, (const unsigned char *)tag, 4);
    if (plen > 0) crc = mz_crc32(crc, payload, plen);
    uint8_t cbuf[4];
    png_put_be32(cbuf, (uint32_t)crc);
    return png_vec_append(v, cbuf, 4);
}

/* ROM miniz is compiled with MINIZ_NO_MALLOC, so tdefl_write_image_to_png_file_in_memory_ex()
 * returns NULL. Stream PNG Sub-filtered scanlines through ROM tdefl_init + tdefl_compress_buffer
 * using our own PSRAM compressor and output buffer. */
static uint8_t *encode_rgb888_png(const uint8_t *rgb, uint32_t w, uint32_t h, size_t *out_len)
{
    *out_len = 0;
    const size_t stride = (size_t)w * 3;
    tdefl_compressor *comp = heap_caps_calloc(1, sizeof(tdefl_compressor),
                                              MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    uint8_t *row_buf = heap_caps_malloc(1 + stride, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!row_buf) row_buf = heap_caps_malloc(1 + stride, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!comp || !row_buf) {
        heap_caps_free(comp);
        heap_caps_free(row_buf);
        return NULL;
    }

    png_vec_t vec = {0};
    static const uint8_t sig[8] = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
    uint8_t ihdr[13];
    png_put_be32(ihdr + 0, w);
    png_put_be32(ihdr + 4, h);
    ihdr[8] = 8;  /* 8-bit depth */
    ihdr[9] = 2;  /* RGB truecolor */
    ihdr[10] = 0; /* deflate */
    ihdr[11] = 0; /* adaptive filter */
    ihdr[12] = 0; /* no interlace */

    bool ok = png_vec_append(&vec, sig, sizeof(sig)) &&
              png_write_chunk(&vec, "IHDR", ihdr, sizeof(ihdr));

    size_t idat_hdr_off = vec.len;
    uint8_t idat_hdr[8] = { 0, 0, 0, 0, 'I', 'D', 'A', 'T' };
    if (ok) ok = png_vec_append(&vec, idat_hdr, sizeof(idat_hdr));

    if (ok) {
        int flags = TDEFL_WRITE_ZLIB_HEADER | TDEFL_GREEDY_PARSING_FLAG | 16;
        ok = (tdefl_init(comp, png_put_cb, &vec, flags) == TDEFL_STATUS_OKAY);
    }

    for (uint32_t y = 0; ok && y < h; y++) {
        const uint8_t *src = rgb + (size_t)y * stride;
        row_buf[0] = 1; /* PNG Sub filter: great compression for flat UI screens */
        row_buf[1] = src[0];
        row_buf[2] = src[1];
        row_buf[3] = src[2];
        for (size_t i = 3; i < stride; i++) {
            row_buf[1 + i] = (uint8_t)(src[i] - src[i - 3]);
        }
        ok = (tdefl_compress_buffer(comp, row_buf, 1 + stride, TDEFL_NO_FLUSH) == TDEFL_STATUS_OKAY);
    }
    if (ok) {
        ok = (tdefl_compress_buffer(comp, NULL, 0, TDEFL_FINISH) == TDEFL_STATUS_DONE);
    }

    if (ok && !vec.oom) {
        uint32_t idat_len = (uint32_t)(vec.len - (idat_hdr_off + 8));
        png_put_be32(vec.data + idat_hdr_off, idat_len);
        mz_ulong crc = mz_crc32(MZ_CRC32_INIT, vec.data + idat_hdr_off + 4, 4 + idat_len);
        uint8_t cbuf[4];
        png_put_be32(cbuf, (uint32_t)crc);
        ok = png_vec_append(&vec, cbuf, 4) && png_write_chunk(&vec, "IEND", NULL, 0);
    }

    heap_caps_free(comp);
    heap_caps_free(row_buf);
    if (!ok || vec.oom) {
        heap_caps_free(vec.data);
        return NULL;
    }
    *out_len = vec.len;
    return vec.data;
}

static void rotate_rgb565_to_rgb888(const uint16_t *dpi, uint8_t *rgb)
{
    /* Try 64x64 (12 KB), then 32x32 (3 KB) in internal SRAM so fragmented SRAM
     * never degrades screenshot transpose from ~0.7s to ~2.4s. */
    int tsz = 64;
    uint8_t *tile = heap_caps_malloc(64 * 64 * 3, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!tile) {
        tsz = 32;
        tile = heap_caps_malloc(32 * 32 * 3, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (!tile) {
        tsz = 64;
        tile = heap_caps_malloc(64 * 64 * 3, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }

    if (tile) {
        for (int ly0 = 0; ly0 < G3K_SCREEN_H; ly0 += tsz) {
            int th = G3K_SCREEN_H - ly0;
            if (th > tsz) th = tsz;
            for (int lx0 = 0; lx0 < G3K_SCREEN_W; lx0 += tsz) {
                for (int dy = 0; dy < tsz; dy++) {
                    const int py = (G3K_SCREEN_W - 1) - (lx0 + dy);
                    const uint16_t *src = dpi + (size_t)py * G3K_SCREEN_H + ly0;
                    for (int dx = 0; dx < th; dx++) {
                        uint16_t p = src[dx];
                        uint8_t r5 = (uint8_t)((p >> 11) & 0x1Fu);
                        uint8_t g6 = (uint8_t)((p >> 5)  & 0x3Fu);
                        uint8_t b5 = (uint8_t)( p        & 0x1Fu);
                        uint8_t *dst = tile + ((size_t)dx * (size_t)tsz + (size_t)dy) * 3;
                        dst[0] = (uint8_t)((r5 << 3) | (r5 >> 2));
                        dst[1] = (uint8_t)((g6 << 2) | (g6 >> 4));
                        dst[2] = (uint8_t)((b5 << 3) | (b5 >> 2));
                    }
                }
                for (int dx = 0; dx < th; dx++) {
                    memcpy(rgb + ((size_t)(ly0 + dx) * G3K_SCREEN_W + (size_t)lx0) * 3,
                           tile + (size_t)dx * (size_t)tsz * 3,
                           (size_t)tsz * 3);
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
    uint8_t *png = NULL;
    if (rgb) {
        png = encode_rgb888_png(rgb, G3K_SCREEN_W, G3K_SCREEN_H, &png_len);
        heap_caps_free(rgb);
        rgb = NULL;
    }

    if (png && png_len > 0) {
        ok = hal_sdcard_save_dcim_file("SCR", "png", png, png_len, fname, sizeof(fname));
    }
    if (png) heap_caps_free(png);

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

bool g3k_screenshot_is_busy(void)
{
    return s_busy;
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

    /* Flush PPA/DMA writes to memory before CPU copy (dpi & need are 128B aligned) */
    esp_cache_msync((void *)dpi, need, ESP_CACHE_MSYNC_FLAG_DIR_M2C);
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

    if (xTaskCreatePinnedToCoreWithCaps(screenshot_worker_task, "g3k_scr", 16384, job, 4, NULL, 1,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        job->used_caps = false;
        if (xTaskCreate(screenshot_worker_task, "g3k_scr", 16384, job, 4, NULL) != pdPASS) {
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
