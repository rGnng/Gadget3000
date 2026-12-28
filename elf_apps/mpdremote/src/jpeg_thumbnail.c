#include "jpeg_thumbnail.h"
#include "tjpgd.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define STB_IMAGE_IMPLEMENTATION
#define STBI_NO_STDIO
#ifndef STBI_NO_THREAD_LOCALS
#define STBI_NO_THREAD_LOCALS
#endif
#define STBI_ONLY_JPEG
#define STBI_ONLY_PNG
#define STBI_NO_HDR
#define STBI_NO_LINEAR
#define STBI_MALLOC(sz)        heap_caps_malloc((sz), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
#define STBI_REALLOC(p, newsz) heap_caps_realloc((p), (newsz), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
#define STBI_FREE(p)           heap_caps_free((p))
#include "stb_image.h"

/* ==================== FAST STREAMING BASELINE JPEG (tjpgd) ==================== */
typedef struct {
    FILE     *fp;
    uint8_t  *dst_rgb565;
    unsigned  dst_size;
    unsigned  src_w;
    unsigned  src_h;
    int64_t   last_yield_us;
} tj_ctx_t;

static size_t tj_in_cb(JDEC *jd, uint8_t *buf, size_t nbyte)
{
    tj_ctx_t *c = (tj_ctx_t *)jd->device;
    if (!buf) {
        return (fseek(c->fp, (long)nbyte, SEEK_CUR) == 0) ? nbyte : 0;
    }
    return fread(buf, 1, nbyte, c->fp);
}

static int tj_out_cb(JDEC *jd, void *bitmap, JRECT *rect)
{
    tj_ctx_t *c = (tj_ctx_t *)jd->device;
    const uint16_t *pix = (const uint16_t *)bitmap; /* JD_FORMAT == 1 -> RGB565 */
    unsigned rw = (unsigned)(rect->right - rect->left + 1);

    /* Yield periodically so LVGL UI stays smooth during background cover caching */
    int64_t now = esp_timer_get_time();
    if (now - c->last_yield_us > 15000) {
        vTaskDelay(1);
        c->last_yield_us = now;
    }

    unsigned dst_sz = c->dst_size;
    unsigned sw = c->src_w;
    unsigned sh = c->src_h;

    unsigned y0 = (unsigned)(((uint64_t)rect->top * dst_sz) / sh);
    if (y0 > 0) y0--;
    unsigned y1 = (unsigned)(((uint64_t)(rect->bottom + 1) * dst_sz) / sh) + 1;
    if (y1 > dst_sz) y1 = dst_sz;

    unsigned x0 = (unsigned)(((uint64_t)rect->left * dst_sz) / sw);
    if (x0 > 0) x0--;
    unsigned x1 = (unsigned)(((uint64_t)(rect->right + 1) * dst_sz) / sw) + 1;
    if (x1 > dst_sz) x1 = dst_sz;

    for (unsigned dy = y0; dy < y1; dy++) {
        unsigned sy = (unsigned)(((uint64_t)(dy * 2 + 1) * sh) / (dst_sz * 2));
        if (sy < rect->top || sy > rect->bottom) continue;
        const uint16_t *row = pix + (size_t)(sy - rect->top) * rw;
        uint8_t *out_row = c->dst_rgb565 + (size_t)dy * dst_sz * 2;
        for (unsigned dx = x0; dx < x1; dx++) {
            unsigned sx = (unsigned)(((uint64_t)(dx * 2 + 1) * sw) / (dst_sz * 2));
            if (sx < rect->left || sx > rect->right) continue;
            uint16_t px = row[sx - rect->left];
            out_row[dx * 2]     = (uint8_t)(px & 0xFFu);
            out_row[dx * 2 + 1] = (uint8_t)(px >> 8);
        }
    }
    return 1;
}

static bool decode_with_tjpgd(const char *path, uint8_t *rgb565, unsigned size)
{
    FILE *fp = fopen(path, "rb");
    if (!fp) return false;

    void *work = heap_caps_malloc(8192, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!work) {
        fclose(fp);
        return false;
    }

    tj_ctx_t ctx = {
        .fp            = fp,
        .dst_rgb565    = rgb565,
        .dst_size      = size,
        .last_yield_us = esp_timer_get_time(),
    };

    JDEC jdec;
    bool ok = false;
    if (jd_prepare(&jdec, tj_in_cb, work, 8192, &ctx) == JDR_OK) {
        if (jdec.width > 0 && jdec.height > 0 &&
            jdec.width <= 8192 && jdec.height <= 8192) {
            uint8_t scale = 0;
            for (uint8_t s = 3; s > 0; s--) {
                if ((jdec.width >> s) >= size && (jdec.height >> s) >= size) {
                    scale = s;
                    break;
                }
            }
            ctx.src_w = jdec.width >> scale;
            ctx.src_h = jdec.height >> scale;
            if (ctx.src_w > 0 && ctx.src_h > 0) {
                memset(rgb565, 0, (size_t)size * size * 2);
                ok = (jd_decomp(&jdec, tj_out_cb, scale) == JDR_OK);
            }
        }
    }

    heap_caps_free(work);
    fclose(fp);
    return ok;
}

/* ==================== PROGRESSIVE JPEG & PNG FALLBACK (stb_image) ==================== */
static bool decode_with_stbi(const char *path, uint8_t *rgb565, unsigned size)
{
    FILE *fp = fopen(path, "rb");
    if (!fp) return false;
    fseek(fp, 0, SEEK_END);
    long fsz = ftell(fp);
    if (fsz <= 16 || fsz > 4 * 1024 * 1024) {
        fclose(fp);
        return false;
    }
    rewind(fp);

    uint8_t *raw = heap_caps_malloc((size_t)fsz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!raw) {
        fclose(fp);
        return false;
    }
    size_t rd = fread(raw, 1, (size_t)fsz, fp);
    fclose(fp);
    if (rd != (size_t)fsz) {
        heap_caps_free(raw);
        return false;
    }

    int w = 0, h = 0, comp = 0;
    if (!stbi_info_from_memory(raw, (int)fsz, &w, &h, &comp) ||
        w <= 0 || h <= 0 || w > 2400 || h > 2400 || (int64_t)w * h > 4000000) {
        heap_caps_free(raw);
        return false;
    }

    stbi_uc *pix = stbi_load_from_memory(raw, (int)fsz, &w, &h, &comp, 3);
    heap_caps_free(raw);
    if (!pix) return false;

    for (unsigned dy = 0; dy < size; dy++) {
        unsigned sy = (unsigned)(((uint64_t)(dy * 2 + 1) * (unsigned)h) / (size * 2));
        if (sy >= (unsigned)h) sy = (unsigned)h - 1;
        const uint8_t *row = pix + (size_t)sy * (size_t)w * 3;
        uint8_t *out_row = rgb565 + (size_t)dy * size * 2;
        for (unsigned dx = 0; dx < size; dx++) {
            unsigned sx = (unsigned)(((uint64_t)(dx * 2 + 1) * (unsigned)w) / (size * 2));
            if (sx >= (unsigned)w) sx = (unsigned)w - 1;
            const uint8_t *p = row + (size_t)sx * 3;
            uint16_t px = (uint16_t)(((p[0] & 0xF8u) << 8) | ((p[1] & 0xFCu) << 3) | (p[2] >> 3));
            out_row[dx * 2]     = (uint8_t)(px & 0xFFu);
            out_row[dx * 2 + 1] = (uint8_t)(px >> 8);
        }
    }

    stbi_image_free(pix);
    return true;
}

bool jpeg_thumbnail_decode(const char *path, uint8_t *rgb565, unsigned size)
{
    if (!path || !rgb565 || size == 0 || size > 360) return false;
    if (decode_with_tjpgd(path, rgb565, size)) return true;
    return decode_with_stbi(path, rgb565, size);
}

void jpeg_thumbnail_cleanup(void) {}
