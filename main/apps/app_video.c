#include "apps/app_video.h"
#include "ui/ui_shell.h"
#include "core/fonts.h"
#include "core/theme.h"
#include "core/sys_state.h"
#include "core/nextcloud.h"
#include "hal/hal_sdcard.h"
#include "hal/hal_input.h"
#include "hal/hal_audio.h"
#include "app_config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <errno.h>
#include <time.h>
#include <sys/socket.h>
#include <netinet/tcp.h>
#include <netdb.h>
#include <unistd.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "bsp/esp-bsp.h"
#include "driver/jpeg_decode.h"
#include "driver/ppa.h"
#include "jpeg_decoder.h"
#include "esp_h264_dec.h"
#include "esp_h264_dec_sw.h"
#include "esp_h264_dec_param.h"

static const char *TAG = "app_video";

#define VID_MAX_W       G3K_SCREEN_W
#define VID_MAX_H       G3K_SCREEN_H
#define VID_PAD_H       ((VID_MAX_H + 15) & ~15) /* 736: 16px MCU aligned for HW JPEG */
#define VID_DEC_BUF_SZ  (VID_MAX_W * VID_PAD_H * 2)
#define VID_JPG_MAX_SZ  (256 * 1024)
#define VID_H264_BUF_SZ (512 * 1024)
#define VID_RX_BUF_SZ   (32 * 1024)
#define VID_HDR_MAX_SZ  2048

/* Physical Tab5 MIPI-DSI panel dimensions (portrait 720x1280 rotated 90 deg to landscape 1280x720) */
#define VID_DPI_PHYS_W  720
#define VID_DPI_PHYS_H  1280

typedef enum {
    VID_CODEC_AUTO  = 0,
    VID_CODEC_MJPEG = 1,
    VID_CODEC_JPEG  = 2,
    VID_CODEC_H264  = 3,
} vid_codec_t;

typedef g3k_media_stream_t vid_stream_t;

static int          s_next_stream = -1;
static bool         s_has_stream  = false;
static vid_stream_t s_active_stream;

void app_video_set_next_launch(int stream_idx)
{
    s_next_stream = stream_idx;
}

/* UI widgets */
static lv_obj_t   *s_nosig_bg   = NULL;
static lv_obj_t   *s_hud_left   = NULL;
static lv_obj_t   *s_hud_right  = NULL;
static lv_timer_t *s_tmr        = NULL;
static bool        s_fullscreen = false;

/* Direct MIPI-DSI DPI framebuffer + pause flag (serialized via bsp_display_lock) */
static void         *s_dpi_fb     = NULL;
static size_t        s_dpi_fb_sz  = 0;
static volatile bool s_dpi_paused = false;

/* Viewport target in landscape coordinates */
static volatile uint16_t s_view_y   = G3K_STATUS_BAR_H;
static volatile uint16_t s_view_w   = G3K_SCREEN_W;
static volatile uint16_t s_view_h   = G3K_CONTENT_H;
static volatile bool     s_scale_up = false;

/* Hardware accelerators */
static jpeg_decoder_handle_t s_hw_jpeg = NULL;
static ppa_client_handle_t   s_ppa_srm = NULL;

/* Worker state & decode buffers (only 1 decode buf needed with direct-to-DPI!) */
static volatile bool     s_playing           = false;
static volatile bool     s_task_alive        = false;
static volatile bool     s_blit_alive        = false;
static volatile bool     s_worker_has_signal = false;
static volatile int      s_active_sock       = -1;
static volatile uint32_t s_last_frame_ms     = 0;
static bool              s_has_signal        = false;
static SemaphoreHandle_t s_meta_mtx          = NULL;
static SemaphoreHandle_t s_pipe_mtx          = NULL;
static SemaphoreHandle_t s_pipe_sem          = NULL;

/* Triple-buffered JPEG input (wr/rdy/busy) + double-buffered RGB output pipeline */
static uint8_t *s_dec_buf[2]   = { NULL, NULL };
static size_t   s_dec_buf_sz   = 0;
static uint8_t *s_jpg_dma[3]   = { NULL, NULL, NULL };
static size_t   s_jpg_dma_sz   = 0;
static uint8_t *s_last_jpg     = NULL;
static size_t   s_last_jpg_len = 0;

typedef enum {
    PIPE_KIND_NONE = 0,
    PIPE_KIND_JPEG = 1,
    PIPE_KIND_RGB  = 2,
} pipe_kind_t;

static volatile pipe_kind_t s_pipe_kind     = PIPE_KIND_NONE;
static int                  s_jpg_wr_idx    = 0;
static int                  s_jpg_rdy_idx   = 1;
static int                  s_jpg_busy_idx  = 2;
static size_t               s_jpg_rdy_len   = 0;
static bool                 s_jpg_rdy_valid = false;

static int                  s_rgb_rdy_idx   = -1;
static int                  s_rgb_busy_idx  = -1;
static uint16_t             s_rgb_rdy_w     = 0;
static uint16_t             s_rgb_rdy_h     = 0;

static volatile uint16_t s_src_w   = 0;
static volatile uint16_t s_src_h   = 0;
static volatile uint32_t s_fps     = 0;
static volatile uint32_t s_jpg_us  = 0;
static volatile uint32_t s_ppa_us  = 0;
static volatile uint32_t s_dropped = 0;
static volatile uint32_t s_max_gap_ms = 0;
static uint32_t          s_gap_cur_max = 0;
static uint32_t          s_fps_cnt = 0;
static uint32_t          s_fps_ts  = 0;

static char s_worker_status[48] = "";
static char s_last_hdr[96]      = "";
static char s_last_hud[64]      = "";

static const char *const s_cnames[4] = { "AUTO", "MJPEG", "JPEG", "H.264" };

uint32_t app_video_get_fps(void)        { return s_fps; }
bool     app_video_is_fullscreen(void)  { return s_fullscreen; }
bool     app_video_has_signal(void)     { return s_has_signal; }
void     app_video_get_timing(uint32_t *jpg_us, uint32_t *ppa_us)
{
    if (jpg_us) *jpg_us = s_jpg_us;
    if (ppa_us) *ppa_us = s_ppa_us;
}
uint32_t app_video_get_dropped(void)    { return s_dropped; }
uint32_t app_video_get_max_gap_ms(void) { return s_max_gap_ms; }

/* Zero-branch pre-shifted RGB565 clamp LUTs for YUV->RGB [-256 .. +511] */
static uint16_t s_r5_lut[768];
static uint16_t s_g6_lut[768];
static uint16_t s_b5_lut[768];
static bool     s_clamp_init = false;

static void init_clamp_lut(void)
{
    if (s_clamp_init) return;
    for (int i = 0; i < 768; i++) {
        int v = i - 256;
        if (v < 0) v = 0;
        else if (v > 255) v = 255;
        s_r5_lut[i] = (uint16_t)((v & 0xF8) << 8);
        s_g6_lut[i] = (uint16_t)((v & 0xFC) << 3);
        s_b5_lut[i] = (uint16_t)(v >> 3);
    }
    s_clamp_init = true;
}

static void vid_sleep_ms(int ms)
{
    int elapsed = 0;
    while (s_playing && elapsed < ms) {
        vTaskDelay(pdMS_TO_TICKS(20));
        elapsed += 20;
    }
}

/* ---------- Single-Pass Hardware PPA Scale + 90-deg Rotate Direct to MIPI-DSI Framebuffer ---------- */
/* Caller MUST already hold bsp_display_lock() so DMA2D/PPA never collides with LVGL on Core 0 */
static void blit_frame_direct_dpi_locked(const uint8_t *src, uint32_t src_pic_w, uint32_t src_pic_h,
                                         uint32_t src_w, uint32_t src_h)
{
    if (!s_ppa_srm || !s_dpi_fb || !src || src_w == 0 || src_h == 0 || !s_playing) return;
    if (s_dpi_paused || ui_shell_is_ctx_open()) return;

    uint16_t vy = s_view_y;
    uint16_t vw = s_view_w;
    uint16_t vh = s_view_h;
    bool scale_up = s_scale_up;

    uint32_t q = 16; /* 1.0x */
    if (scale_up || src_w > vw || src_h > vh) {
        float sx = (float)vw / (float)src_w;
        float sy = (float)vh / (float)src_h;
        float sc = (sx < sy) ? sx : sy;
        q = (uint32_t)(sc * 16.0f);
        if (q < 1) q = 1;
    }
    uint32_t dw = ((q >> 4) * src_w) + (((q & 15) * src_w) / 16);
    uint32_t dh = ((q >> 4) * src_h) + (((q & 15) * src_h) / 16);
    while ((dw > vw || dh > vh) && q > 1) {
        q--;
        dw = ((q >> 4) * src_w) + (((q & 15) * src_w) / 16);
        dh = ((q >> 4) * src_h) + (((q & 15) * src_h) / 16);
    }

    if (dw > 0 && dh > 0 && (vy + vh) <= VID_DPI_PHYS_W && dw <= VID_DPI_PHYS_H) {
        uint32_t lx = (vw - dw) / 2;
        uint32_t ly = vy + (vh - dh) / 2;
        uint32_t phys_x = ly;
        uint32_t phys_y = VID_DPI_PHYS_H - (lx + dw);
        float qsc = (float)q / 16.0f;

        ppa_srm_oper_config_t srm = {
            .in = {
                .buffer         = src,
                .pic_w          = src_pic_w,
                .pic_h          = src_pic_h,
                .block_w        = src_w,
                .block_h        = src_h,
                .block_offset_x = 0,
                .block_offset_y = 0,
                .srm_cm         = PPA_SRM_COLOR_MODE_RGB565,
            },
            .out = {
                .buffer         = s_dpi_fb,
                .buffer_size    = (uint32_t)s_dpi_fb_sz,
                .pic_w          = VID_DPI_PHYS_W,
                .pic_h          = VID_DPI_PHYS_H,
                .block_offset_x = phys_x,
                .block_offset_y = phys_y,
                .srm_cm         = PPA_SRM_COLOR_MODE_RGB565,
            },
            .rotation_angle    = PPA_SRM_ROTATION_ANGLE_90,
            .scale_x           = qsc,
            .scale_y           = qsc,
            .mirror_x          = false,
            .mirror_y          = false,
            .rgb_swap          = false,
            .byte_swap         = false,
            .alpha_update_mode = PPA_ALPHA_NO_CHANGE,
            .mode              = PPA_TRANS_MODE_BLOCKING,
        };
        int64_t t0 = esp_timer_get_time();
        if (ppa_do_scale_rotate_mirror(s_ppa_srm, &srm) == ESP_OK) {
            s_ppa_us = (uint32_t)(esp_timer_get_time() - t0);
            uint32_t now = lv_tick_get();
            if (s_last_frame_ms > 0) {
                uint32_t gap = now - s_last_frame_ms;
                if (gap > s_gap_cur_max) s_gap_cur_max = gap;
            }
            s_src_w = (uint16_t)src_w;
            s_src_h = (uint16_t)src_h;
            s_last_frame_ms = now;
            s_worker_has_signal = true;

            s_fps_cnt++;
            if (now - s_fps_ts >= 1000) {
                s_fps = s_fps_cnt;
                s_max_gap_ms = s_gap_cur_max;
                s_gap_cur_max = 0;
                s_fps_cnt = 0;
                s_fps_ts = now;
            }
        }
    }
}

static void blit_frame_direct_dpi(const uint8_t *src, uint32_t src_pic_w, uint32_t src_pic_h,
                                  uint32_t src_w, uint32_t src_h)
{
    if (s_dpi_paused || !s_playing || ui_shell_is_ctx_open()) return;
    if (!bsp_display_lock(40)) return;
    blit_frame_direct_dpi_locked(src, src_pic_w, src_pic_h, src_w, src_h);
    bsp_display_unlock();
}

/* ---------- Fast Zero-Branch 2x2-Block I420 -> RGB565 ---------- */
static void i420_to_rgb565_fast(const uint8_t *i420, uint16_t src_w, uint16_t src_h,
                                uint16_t *dst_rgb, uint16_t *out_w, uint16_t *out_h)
{
    init_clamp_lut();
    const uint16_t *r5 = s_r5_lut + 256;
    const uint16_t *g6 = s_g6_lut + 256;
    const uint16_t *b5 = s_b5_lut + 256;

    if (src_w <= VID_MAX_W && src_h <= VID_MAX_H) {
        const uint8_t *y_plane = i420;
        const uint8_t *u_plane = i420 + (size_t)src_w * src_h;
        const uint8_t *v_plane = u_plane + ((size_t)(src_w >> 1) * (src_h >> 1));
        const int uv_stride = src_w >> 1;
        const uint16_t w2 = src_w & ~1u;
        const uint16_t h2 = src_h & ~1u;

        for (uint16_t y = 0; y < h2; y += 2) {
            const uint8_t *y0 = y_plane + (size_t)y * src_w;
            const uint8_t *y1 = y0 + src_w;
            const uint8_t *ur = u_plane + (size_t)(y >> 1) * uv_stride;
            const uint8_t *vr = v_plane + (size_t)(y >> 1) * uv_stride;
            uint16_t *d0 = dst_rgb + (size_t)y * src_w;
            uint16_t *d1 = d0 + src_w;

            for (uint16_t x = 0; x < w2; x += 2) {
                int U = (int)ur[x >> 1] - 128;
                int V = (int)vr[x >> 1] - 128;
                int rv = (359 * V) >> 8;
                int guv = (88 * U + 183 * V) >> 8;
                int bu = (454 * U) >> 8;
                const uint16_t *rp = r5 + rv;
                const uint16_t *gp = g6 - guv;
                const uint16_t *bp = b5 + bu;

                int Y00 = y0[x];
                int Y01 = y0[x + 1];
                int Y10 = y1[x];
                int Y11 = y1[x + 1];
                d0[x]     = rp[Y00] | gp[Y00] | bp[Y00];
                d0[x + 1] = rp[Y01] | gp[Y01] | bp[Y01];
                d1[x]     = rp[Y10] | gp[Y10] | bp[Y10];
                d1[x + 1] = rp[Y11] | gp[Y11] | bp[Y11];
            }
        }
        *out_w = src_w;
        *out_h = src_h;
        return;
    }

    uint16_t dw = (uint16_t)(src_w >> 1);
    uint16_t dh = (uint16_t)(src_h >> 1);
    if (dw > VID_MAX_W) dw = VID_MAX_W;
    if (dh > VID_MAX_H) dh = VID_MAX_H;
    const uint8_t *y_plane = i420;
    const uint8_t *u_plane = i420 + (size_t)src_w * src_h;
    const uint8_t *v_plane = u_plane + ((size_t)(src_w >> 1) * (src_h >> 1));
    const int uv_stride = src_w >> 1;

    for (uint16_t y = 0; y < dh; y++) {
        const uint8_t *y_row = y_plane + (size_t)(y << 1) * src_w;
        const uint8_t *u_row = u_plane + (size_t)y * uv_stride;
        const uint8_t *v_row = v_plane + (size_t)y * uv_stride;
        uint16_t *d_row = dst_rgb + (size_t)y * dw;
        for (uint16_t x = 0; x < dw; x++) {
            int Y = y_row[x << 1];
            int U = (int)u_row[x] - 128;
            int V = (int)v_row[x] - 128;
            d_row[x] = r5[Y + ((359 * V) >> 8)] |
                       g6[Y - ((88 * U + 183 * V) >> 8)] |
                       b5[Y + ((454 * U) >> 8)];
        }
    }
    *out_w = dw;
    *out_h = dh;
}

/* Decode DMA-aligned JPEG -> s_dec_buf[0] (HW JPEG ~4ms, SW fallback) -> Direct PPA Scale+Rotate to DPI FB */
static void decode_and_blit_jpeg(const uint8_t *jpg_dma, size_t len, uint8_t *sw_workbuf, size_t sw_workbuf_sz)
{
    if (!jpg_dma || len < 4 || !s_playing || !s_dec_buf[0]) return;

    if (s_last_jpg && len <= VID_JPG_MAX_SZ && s_meta_mtx &&
        xSemaphoreTake(s_meta_mtx, 0) == pdTRUE) {
        memcpy(s_last_jpg, jpg_dma, len);
        s_last_jpg_len = len;
        xSemaphoreGive(s_meta_mtx);
    }

    /* 1. Fast path: ESP32-P4 Hardware JPEG Decoder (~4ms) */
    if (s_hw_jpeg) {
        jpeg_decode_picture_info_t jinfo = {0};
        if (jpeg_decoder_get_info(jpg_dma, (uint32_t)len, &jinfo) == ESP_OK &&
            jinfo.width > 0 && jinfo.height > 0) {
            uint32_t w_align = (jinfo.sample_method == JPEG_DOWN_SAMPLING_YUV420 ||
                                jinfo.sample_method == JPEG_DOWN_SAMPLING_YUV422) ? 16 : 8;
            uint32_t h_align = (jinfo.sample_method == JPEG_DOWN_SAMPLING_YUV420) ? 16 : 8;
            uint32_t pad_w   = (jinfo.width  + w_align - 1) & ~(w_align - 1);
            uint32_t pad_h   = (jinfo.height + h_align - 1) & ~(h_align - 1);
            uint64_t out_req = (uint64_t)pad_w * pad_h * 2;

            if (out_req <= s_dec_buf_sz && pad_w <= VID_MAX_W && pad_h <= VID_PAD_H) {
                if (s_dpi_paused || !s_playing || ui_shell_is_ctx_open()) return;
                if (!bsp_display_lock(40)) return;
                bool ok = false;
                if (!s_dpi_paused && s_playing && !ui_shell_is_ctx_open()) {
                    jpeg_decode_cfg_t jcfg = {
                        .output_format = JPEG_DECODE_OUT_FORMAT_RGB565,
                        .rgb_order     = JPEG_DEC_RGB_ELEMENT_ORDER_BGR,
                        .conv_std      = JPEG_YUV_RGB_CONV_STD_BT601,
                    };
                    uint32_t out_bytes = 0;
                    int64_t jt0 = esp_timer_get_time();
                    if (jpeg_decoder_process(s_hw_jpeg, &jcfg, jpg_dma, (uint32_t)len,
                                             s_dec_buf[0], (uint32_t)s_dec_buf_sz, &out_bytes) == ESP_OK) {
                        s_jpg_us = (uint32_t)(esp_timer_get_time() - jt0);
                        blit_frame_direct_dpi_locked(s_dec_buf[0], pad_w, pad_h, jinfo.width, jinfo.height);
                        ok = true;
                    }
                }
                bsp_display_unlock();
                if (ok || s_dpi_paused || !s_playing) return;
            }
        }
    }

    /* 2. Fallback path: Software JPEG */
    esp_jpeg_image_cfg_t cfg = {
        .indata = (uint8_t *)jpg_dma,
        .indata_size = (uint32_t)len,
        .out_format = JPEG_IMAGE_FORMAT_RGB565,
        .out_scale = JPEG_IMAGE_SCALE_0,
        .advanced = {
            .working_buffer = sw_workbuf,
            .working_buffer_size = sw_workbuf_sz,
        },
    };
    esp_jpeg_image_output_t info = {0};
    if (esp_jpeg_get_image_info(&cfg, &info) != ESP_OK || info.width == 0 || info.height == 0) {
        return;
    }
    if (info.width > VID_MAX_W || info.height > VID_MAX_H) {
        cfg.out_scale = JPEG_IMAGE_SCALE_1_2;
        if (info.width > VID_MAX_W * 2 || info.height > VID_MAX_H * 2) {
            cfg.out_scale = JPEG_IMAGE_SCALE_1_4;
        }
    }
    cfg.outbuf = s_dec_buf[0];
    cfg.outbuf_size = (uint32_t)s_dec_buf_sz;
    if (esp_jpeg_decode(&cfg, &info) == ESP_OK && info.width > 0 && info.height > 0) {
        blit_frame_direct_dpi(s_dec_buf[0], info.width, info.height, info.width, info.height);
    }
}

/* Triple-buffered JPEG handoff: swaps wr <-> rdy so consumer NEVER reads a slot being written */
static int pipe_submit_jpeg_and_swap(size_t len)
{
    int next_wr = s_jpg_wr_idx;
    if (s_pipe_mtx && s_pipe_sem && s_playing &&
        xSemaphoreTake(s_pipe_mtx, pdMS_TO_TICKS(20)) == pdTRUE) {
        int tmp        = s_jpg_rdy_idx;
        s_jpg_rdy_idx  = s_jpg_wr_idx;
        s_jpg_wr_idx   = tmp;
        s_jpg_rdy_len  = len;
        s_jpg_rdy_valid = true;
        s_pipe_kind    = PIPE_KIND_JPEG;
        next_wr        = s_jpg_wr_idx;
        xSemaphoreGive(s_pipe_mtx);
        xSemaphoreGive(s_pipe_sem);
    }
    return next_wr;
}

static int pipe_acquire_rgb_slot(int cur_slot)
{
    int slot = cur_slot ^ 1;
    while (s_playing) {
        bool busy = false;
        if (s_pipe_mtx && xSemaphoreTake(s_pipe_mtx, pdMS_TO_TICKS(20)) == pdTRUE) {
            busy = (s_rgb_busy_idx == slot || s_rgb_rdy_idx == slot);
            xSemaphoreGive(s_pipe_mtx);
        }
        if (!busy) break;
        vTaskDelay(1);
    }
    return slot;
}

static bool pipe_rgb_is_busy(void)
{
    bool busy = false;
    if (s_pipe_mtx && xSemaphoreTake(s_pipe_mtx, 0) == pdTRUE) {
        busy = (s_rgb_rdy_idx >= 0);
        xSemaphoreGive(s_pipe_mtx);
    }
    return busy;
}

static void pipe_submit_rgb(int slot, uint16_t w, uint16_t h)
{
    if (!s_pipe_mtx || !s_pipe_sem || !s_playing) return;
    if (xSemaphoreTake(s_pipe_mtx, pdMS_TO_TICKS(20)) == pdTRUE) {
        s_pipe_kind   = PIPE_KIND_RGB;
        s_rgb_rdy_idx = slot;
        s_rgb_rdy_w   = w;
        s_rgb_rdy_h   = h;
        xSemaphoreGive(s_pipe_mtx);
        xSemaphoreGive(s_pipe_sem);
    }
}

/* Hardware JPEG + PPA Direct-to-DPI consumer task (overlaps completely with TCP recv & H.264 SW decode!) */
static void video_blit_task(void *arg)
{
    (void)arg;
    s_blit_alive = true;
    uint8_t *sw_workbuf = heap_caps_malloc(4096, MALLOC_CAP_DEFAULT);

    while (s_playing) {
        if (xSemaphoreTake(s_pipe_sem, pdMS_TO_TICKS(50)) != pdTRUE) continue;
        if (!s_playing) break;

        pipe_kind_t kind = PIPE_KIND_NONE;
        int idx = -1;
        size_t len = 0;
        uint16_t w = 0, h = 0;

        if (s_pipe_mtx && xSemaphoreTake(s_pipe_mtx, pdMS_TO_TICKS(20)) == pdTRUE) {
            if (s_pipe_kind == PIPE_KIND_JPEG && s_jpg_rdy_valid) {
                int tmp         = s_jpg_busy_idx;
                s_jpg_busy_idx  = s_jpg_rdy_idx;
                s_jpg_rdy_idx   = tmp;
                idx             = s_jpg_busy_idx;
                len             = s_jpg_rdy_len;
                s_jpg_rdy_valid = false;
                kind            = PIPE_KIND_JPEG;
            } else if (s_pipe_kind == PIPE_KIND_RGB && s_rgb_rdy_idx >= 0) {
                idx            = s_rgb_rdy_idx;
                w              = s_rgb_rdy_w;
                h              = s_rgb_rdy_h;
                s_rgb_rdy_idx  = -1;
                s_rgb_busy_idx = idx;
                kind           = PIPE_KIND_RGB;
            }
            xSemaphoreGive(s_pipe_mtx);
        }

        if (kind == PIPE_KIND_JPEG && idx >= 0 && idx < 3 && s_jpg_dma[idx] && len > 4) {
            decode_and_blit_jpeg(s_jpg_dma[idx], len, sw_workbuf, sw_workbuf ? 4096 : 0);
        } else if (kind == PIPE_KIND_RGB && idx >= 0 && idx < 2 && s_dec_buf[idx] && w > 0 && h > 0) {
            blit_frame_direct_dpi(s_dec_buf[idx], w, h, w, h);
            if (s_pipe_mtx && xSemaphoreTake(s_pipe_mtx, pdMS_TO_TICKS(20)) == pdTRUE) {
                s_rgb_busy_idx = -1;
                xSemaphoreGive(s_pipe_mtx);
            }
        }
        vTaskDelay(1);
    }

    free(sw_workbuf);
    s_blit_alive = false;
    vTaskDeleteWithCaps(NULL);
}

static void set_worker_status(const char *msg)
{
    if (!s_meta_mtx) return;
    if (xSemaphoreTake(s_meta_mtx, pdMS_TO_TICKS(20)) == pdTRUE) {
        snprintf(s_worker_status, sizeof(s_worker_status), "%s", msg ? msg : "");
        xSemaphoreGive(s_meta_mtx);
    }
}

/* ---------- Raw BSD Socket HTTP/1.x Streaming Client ---------- */
typedef struct {
    int     sock;
    int     status;
    char    content_type[64];
    bool    is_chunked;
    int64_t content_length;
    int64_t body_read;
    uint8_t pre[VID_HDR_MAX_SZ];
    size_t  pre_pos;
    size_t  pre_len;
    size_t  chunk_rem;
    bool    chunk_eof;
} http_stream_t;

static int parse_url_host_port_path(const char *url, char *host, size_t hsz,
                                    char *port, size_t psz, char *path, size_t pathsz)
{
    const char *p = url;
    if (strncasecmp(p, "http://", 7) == 0)       p += 7;
    else if (strncasecmp(p, "https://", 8) == 0) return -1;
    else if (strncasecmp(p, "tcp://", 6) == 0)   p += 6;

    const char *slash = strchr(p, '/');
    const char *hend  = slash ? slash : (p + strlen(p));
    const char *colon = NULL;
    for (const char *q = p; q < hend; q++) {
        if (*q == ':') { colon = q; break; }
    }

    size_t hlen = colon ? (size_t)(colon - p) : (size_t)(hend - p);
    if (hlen == 0 || hlen >= hsz) return -1;
    memcpy(host, p, hlen);
    host[hlen] = '\0';

    if (colon) {
        size_t plen = (size_t)(hend - (colon + 1));
        if (plen == 0 || plen >= psz) return -1;
        memcpy(port, colon + 1, plen);
        port[plen] = '\0';
    } else {
        snprintf(port, psz, "%s", strncasecmp(url, "tcp://", 6) == 0 ? "5000" : "80");
    }

    if (slash) snprintf(path, pathsz, "%s", slash);
    else       snprintf(path, pathsz, "/");
    return 0;
}

static int tcp_connect_url(const char *host, const char *port, int timeout_s)
{
    struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM };
    struct addrinfo *res = NULL;
    if (getaddrinfo(host, port, &hints, &res) != 0 || !res) {
        return -1;
    }
    int sock = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (sock < 0) {
        freeaddrinfo(res);
        return -1;
    }
    struct timeval tv = { .tv_sec = timeout_s, .tv_usec = 0 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    int rcvbuf = 65536;
    setsockopt(sock, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
    int nodelay = 1;
    setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
    s_active_sock = sock;

    if (connect(sock, res->ai_addr, res->ai_addrlen) != 0) {
        freeaddrinfo(res);
        s_active_sock = -1;
        close(sock);
        return -1;
    }
    freeaddrinfo(res);
    return sock;
}

static ssize_t raw_read_bytes(http_stream_t *hs, uint8_t *dst, size_t max_len)
{
    if (hs->pre_pos < hs->pre_len) {
        size_t avail = hs->pre_len - hs->pre_pos;
        if (avail > max_len) avail = max_len;
        memcpy(dst, hs->pre + hs->pre_pos, avail);
        hs->pre_pos += avail;
        return (ssize_t)avail;
    }
    if (!s_playing || hs->sock < 0) return -1;
    return recv(hs->sock, dst, max_len, 0);
}

static bool raw_read_line(http_stream_t *hs, char *line, size_t max_sz)
{
    size_t i = 0;
    while (i + 1 < max_sz && s_playing) {
        uint8_t c = 0;
        ssize_t r = raw_read_bytes(hs, &c, 1);
        if (r <= 0) return false;
        if (c == '\n') {
            if (i > 0 && line[i - 1] == '\r') i--;
            line[i] = '\0';
            return true;
        }
        line[i++] = (char)c;
    }
    line[i] = '\0';
    return i > 0;
}

static ssize_t http_stream_read(http_stream_t *hs, uint8_t *dst, size_t max_len)
{
    if (!hs || hs->sock < 0 || !s_playing) return -1;

    if (hs->is_chunked) {
        if (hs->chunk_eof) return 0;
        while (hs->chunk_rem == 0) {
            char line[64];
            if (!raw_read_line(hs, line, sizeof(line))) return -1;
            if (line[0] == '\0') continue;
            unsigned long sz = strtoul(line, NULL, 16);
            if (sz == 0) {
                hs->chunk_eof = true;
                return 0;
            }
            hs->chunk_rem = (size_t)sz;
        }
        size_t want = max_len < hs->chunk_rem ? max_len : hs->chunk_rem;
        ssize_t r = raw_read_bytes(hs, dst, want);
        if (r > 0) hs->chunk_rem -= (size_t)r;
        return r;
    }

    if (hs->content_length >= 0) {
        int64_t rem = hs->content_length - hs->body_read;
        if (rem <= 0) return 0;
        if ((int64_t)max_len > rem) max_len = (size_t)rem;
    }
    ssize_t r = raw_read_bytes(hs, dst, max_len);
    if (r > 0) hs->body_read += r;
    return r;
}

static ssize_t raw_read_bytes_nb(http_stream_t *hs, uint8_t *dst, size_t max_len)
{
    if (hs->pre_pos < hs->pre_len) {
        size_t avail = hs->pre_len - hs->pre_pos;
        if (avail > max_len) avail = max_len;
        memcpy(dst, hs->pre + hs->pre_pos, avail);
        hs->pre_pos += avail;
        return (ssize_t)avail;
    }
    if (!s_playing || hs->sock < 0) return -1;
    return recv(hs->sock, dst, max_len, MSG_DONTWAIT);
}

static ssize_t http_stream_read_nb(http_stream_t *hs, uint8_t *dst, size_t max_len)
{
    if (!hs || hs->sock < 0 || !s_playing) return -1;
    if (hs->is_chunked) return 0; /* Chunked reads use blocking framing */
    if (hs->content_length >= 0) {
        int64_t rem = hs->content_length - hs->body_read;
        if (rem <= 0) return 0;
        if ((int64_t)max_len > rem) max_len = (size_t)rem;
    }
    ssize_t r = raw_read_bytes_nb(hs, dst, max_len);
    if (r > 0) hs->body_read += r;
    return r;
}

static void http_stream_close(http_stream_t *hs)
{
    if (!hs) return;
    if (hs->sock >= 0) {
        if (s_active_sock == hs->sock) s_active_sock = -1;
        close(hs->sock);
        hs->sock = -1;
    }
}

static int http_stream_open(http_stream_t *hs, const char *url)
{
    memset(hs, 0, sizeof(*hs));
    hs->sock = -1;
    hs->content_length = -1;

    char host[96], port[12], path[160];
    if (parse_url_host_port_path(url, host, sizeof(host), port, sizeof(port), path, sizeof(path)) != 0) {
        set_worker_status("BAD URL");
        return -1;
    }

    int sock = tcp_connect_url(host, port, 3);
    if (sock < 0) {
        set_worker_status("CONNECT FAILED");
        return -1;
    }
    hs->sock = sock;

    char req[320];
    int req_len = snprintf(req, sizeof(req),
        "GET %s HTTP/1.1\r\n"
        "Host: %s:%s\r\n"
        "User-Agent: Gadget3000/1.0\r\n"
        "Connection: close\r\n\r\n",
        path, host, port);
    if (req_len <= 0 || send(sock, req, (size_t)req_len, 0) != req_len) {
        http_stream_close(hs);
        set_worker_status("SEND FAILED");
        return -1;
    }

    size_t hlen = 0;
    int hdr_end = -1;
    while (s_playing && hlen + 1 < VID_HDR_MAX_SZ) {
        ssize_t r = recv(sock, hs->pre + hlen, VID_HDR_MAX_SZ - 1 - hlen, 0);
        if (r <= 0) break;
        hlen += (size_t)r;
        hs->pre[hlen] = '\0';
        char *sep = strstr((char *)hs->pre, "\r\n\r\n");
        if (sep) {
            hdr_end = (int)(sep - (char *)hs->pre) + 4;
            break;
        }
    }
    if (hdr_end < 0) {
        http_stream_close(hs);
        set_worker_status("NO RESPONSE");
        return -1;
    }

    hs->pre[hdr_end - 2] = '\0';
    char *line = (char *)hs->pre;
    char *sp = strchr(line, ' ');
    if (sp) hs->status = atoi(sp + 1);

    char *nl = strstr(line, "\r\n");
    while (nl) {
        line = nl + 2;
        if (line[0] == '\0') break;
        nl = strstr(line, "\r\n");
        if (nl) *nl = '\0';

        if (strncasecmp(line, "Content-Type:", 13) == 0) {
            const char *v = line + 13;
            while (*v == ' ' || *v == '\t') v++;
            snprintf(hs->content_type, sizeof(hs->content_type), "%s", v);
        } else if (strncasecmp(line, "Content-Length:", 15) == 0) {
            const char *v = line + 15;
            while (*v == ' ' || *v == '\t') v++;
            hs->content_length = strtoll(v, NULL, 10);
        } else if (strncasecmp(line, "Transfer-Encoding:", 18) == 0) {
            if (strstr(line + 18, "chunked") || strstr(line + 18, "CHUNKED")) {
                hs->is_chunked = true;
            }
        }
    }

    hs->pre_pos = (size_t)hdr_end;
    hs->pre_len = hlen;

    ESP_LOGI(TAG, "HTTP %d ct='%s' cl=%lld chunked=%d",
             hs->status, hs->content_type, (long long)hs->content_length, (int)hs->is_chunked);

    if (hs->status < 200 || hs->status >= 300) {
        char msg[32];
        snprintf(msg, sizeof(msg), "HTTP %d", hs->status);
        set_worker_status(msg);
        http_stream_close(hs);
        return -1;
    }
    return 0;
}

/* ---------- Stream Runners ---------- */
static void run_mjpeg_stream(http_stream_t *hs)
{
    uint8_t *rx = heap_caps_malloc(VID_RX_BUF_SZ, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!rx || !s_jpg_dma[0] || !s_jpg_dma[1] || !s_jpg_dma[2]) {
        ESP_LOGE(TAG, "MJPEG alloc failed");
        free(rx);
        return;
    }

    bool in_frame = false;
    int wr_slot = s_jpg_wr_idx;
    uint8_t *dst_jpg = s_jpg_dma[wr_slot];
    size_t jlen = 0;
    uint8_t prev = 0;

    while (s_playing) {
        ssize_t rd = http_stream_read(hs, rx, VID_RX_BUF_SZ);
        if (rd <= 0) {
            if (rd < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) && s_playing) continue;
            break;
        }
        size_t pos = 0;
        size_t total = (size_t)rd;

        while (pos < total && s_playing) {
            if (!in_frame) {
                if (prev == 0xFF && rx[pos] == 0xD8) {
                    dst_jpg = s_jpg_dma[wr_slot];
                    in_frame = true;
                    dst_jpg[0] = 0xFF;
                    dst_jpg[1] = 0xD8;
                    jlen = 2;
                    prev = 0xD8;
                    pos++;
                    continue;
                }
                uint8_t *ff = memchr(rx + pos, 0xFF, total - pos);
                if (!ff) {
                    prev = rx[total - 1];
                    break;
                }
                size_t idx = (size_t)(ff - rx);
                if (idx + 1 < total) {
                    if (rx[idx + 1] == 0xD8) {
                        dst_jpg = s_jpg_dma[wr_slot];
                        in_frame = true;
                        dst_jpg[0] = 0xFF;
                        dst_jpg[1] = 0xD8;
                        jlen = 2;
                        prev = 0xD8;
                        pos = idx + 2;
                    } else {
                        prev = rx[idx + 1];
                        pos = idx + 2;
                    }
                } else {
                    prev = 0xFF;
                    pos = total;
                }
            } else {
                if (prev == 0xFF && rx[pos] == 0xD9) {
                    if (jlen < s_jpg_dma_sz) dst_jpg[jlen++] = 0xD9;
                    wr_slot = pipe_submit_jpeg_and_swap(jlen);
                    in_frame = false;
                    jlen = 0;
                    prev = 0xD9;
                    pos++;
                    continue;
                }
                uint8_t *ff = memchr(rx + pos, 0xFF, total - pos);
                if (!ff) {
                    size_t n = total - pos;
                    if (jlen + n <= s_jpg_dma_sz) {
                        memcpy(dst_jpg + jlen, rx + pos, n);
                        jlen += n;
                    } else {
                        in_frame = false;
                        jlen = 0;
                    }
                    prev = rx[total - 1];
                    break;
                }
                size_t idx = (size_t)(ff - rx);
                size_t n = (idx - pos) + 1;
                if (jlen + n <= s_jpg_dma_sz) {
                    memcpy(dst_jpg + jlen, rx + pos, n);
                    jlen += n;
                } else {
                    in_frame = false;
                    jlen = 0;
                    prev = 0xFF;
                    pos = idx + 1;
                    continue;
                }
                if (idx + 1 < total) {
                    uint8_t nxt = rx[idx + 1];
                    if (jlen < s_jpg_dma_sz) dst_jpg[jlen++] = nxt;
                    if (nxt == 0xD9) {
                        wr_slot = pipe_submit_jpeg_and_swap(jlen);
                        in_frame = false;
                        jlen = 0;
                    }
                    prev = nxt;
                    pos = idx + 2;
                } else {
                    prev = 0xFF;
                    pos = total;
                }
            }
        }
    }
    free(rx);
}

static void run_single_jpeg(http_stream_t *hs)
{
    if (!s_jpg_dma[0] || !s_jpg_dma[1] || !s_jpg_dma[2]) return;
    uint8_t *dst_jpg = s_jpg_dma[s_jpg_wr_idx];

    size_t tot = 0;
    while (s_playing && tot < s_jpg_dma_sz) {
        ssize_t rd = http_stream_read(hs, dst_jpg + tot, s_jpg_dma_sz - tot);
        if (rd <= 0) break;
        tot += (size_t)rd;
    }
    if (tot > 4) {
        pipe_submit_jpeg_and_swap(tot);
    }
}

static ssize_t find_nal_start(const uint8_t *buf, size_t len, size_t from)
{
    if (from + 3 >= len) return -1;
    const uint8_t *p   = buf + from;
    const uint8_t *end = buf + len - 3;
    while (p < end) {
        const uint8_t *z = memchr(p, 0x00, (size_t)(end - p));
        if (!z) return -1;
        if (z[1] == 0x00) {
            if (z[2] == 0x01) return (ssize_t)(z - buf);
            if (z[2] == 0x00 && z[3] == 0x01) return (ssize_t)(z - buf);
        }
        p = z + 1;
    }
    return -1;
}

static uint8_t nal_header_byte(const uint8_t *buf, size_t len, size_t start)
{
    if (start + 3 >= len) return 0;
    if (buf[start + 2] == 0x01) return buf[start + 3];
    if (start + 4 < len && buf[start + 2] == 0x00 && buf[start + 3] == 0x01) return buf[start + 4];
    return 0;
}

typedef struct {
    ssize_t latest_idr_jump; /* offset of latest IDR (or its SPS/PPS) after >= 1 slice, or -1 */
    size_t  queued_slices;   /* total VCL slices (P/B/IDR) currently queued ahead */
    size_t  queued_nonref;   /* disposable non-reference slices (nref == 0) queued ahead */
} h264_ahead_t;

/* Single fast memchr-accelerated scan over buf[from..len] to inspect queued backlog & latest IDR. */
static h264_ahead_t h264_scan_ahead(const uint8_t *buf, size_t len, size_t from)
{
    h264_ahead_t res = { .latest_idr_jump = -1, .queued_slices = 0, .queued_nonref = 0 };
    ssize_t cur = find_nal_start(buf, len, from);
    if (cur < 0) return res;

    ssize_t param_start   = -1;
    size_t  slices_before = 0;

    while (cur >= 0 && (size_t)cur + 4 < len) {
        uint8_t hdr   = nal_header_byte(buf, len, (size_t)cur);
        uint8_t ntype = hdr & 0x1F;
        uint8_t nref  = (hdr >> 5) & 0x03;

        if (ntype == 7 || ntype == 8) {
            if (param_start < 0) param_start = cur;
        } else if (ntype == 5) {
            if (slices_before > 0) {
                res.latest_idr_jump = (param_start >= (ssize_t)from) ? param_start : cur;
            }
            slices_before++;
            res.queued_slices++;
            param_start = -1;
        } else if (ntype == 1) {
            slices_before++;
            res.queued_slices++;
            if (nref == 0) res.queued_nonref++;
            param_start = -1;
        }
        cur = find_nal_start(buf, len, (size_t)cur + 4);
    }
    return res;
}

/* Drain all immediately available bytes from socket without blocking */
static size_t h264_drain_nb(http_stream_t *hs, int raw_sock, uint8_t *buf, size_t filled, size_t cap)
{
    while (s_playing && filled + 1024 < cap) {
        size_t chunk = cap - filled;
        if (chunk > 32768) chunk = 32768;
        ssize_t rd = hs ? http_stream_read_nb(hs, buf + filled, chunk)
                        : recv(raw_sock, buf + filled, chunk, MSG_DONTWAIT);
        if (rd <= 0) break;
        filled += (size_t)rd;
    }
    return filled;
}

static void run_h264_stream(http_stream_t *hs, int raw_sock)
{
    esp_h264_dec_cfg_sw_t cfg = { .pic_type = ESP_H264_RAW_FMT_I420 };
    esp_h264_dec_handle_t dec = NULL;
    esp_h264_dec_param_sw_handle_t param = NULL;
    if (esp_h264_dec_sw_new(&cfg, &dec) != ESP_H264_ERR_OK || !dec) {
        set_worker_status("H.264 ERROR");
        return;
    }
    if (esp_h264_dec_open(dec) != ESP_H264_ERR_OK) {
        esp_h264_dec_del(dec);
        set_worker_status("H.264 ERROR");
        return;
    }
    esp_h264_dec_sw_get_param_hd(dec, &param);

    uint8_t *buf = heap_caps_malloc(VID_H264_BUF_SZ, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) {
        esp_h264_dec_close(dec);
        esp_h264_dec_del(dec);
        return;
    }

    size_t   filled      = 0;
    int      rgb_slot    = 1;
    uint32_t last_idr_ms = lv_tick_get();
    uint32_t dec_ema_ms  = 50;
    uint32_t drop_acc    = 0; /* Bresenham fractional accumulator (0..1000) for even nref==0 drops */
    bool     skip_to_idr = false;

    while (s_playing) {
        /* 1. Drain any already-arrived bytes first so TCP never backpressures the sender */
        filled = h264_drain_nb(hs, raw_sock, buf, filled, VID_H264_BUF_SZ);

        /* If we still don't have a complete NAL boundary, do one blocking read */
        ssize_t first = find_nal_start(buf, filled, 0);
        ssize_t second = (first >= 0) ? find_nal_start(buf, filled, (size_t)first + 4) : -1;
        if (second < 0) {
            if (VID_H264_BUF_SZ - filled < 4096) {
                filled = 0;
            }
            size_t space = VID_H264_BUF_SZ - filled;
            size_t chunk = space > 32768 ? 32768 : space;
            uint32_t rt0 = lv_tick_get();
            ssize_t rd = hs ? http_stream_read(hs, buf + filled, chunk)
                            : recv(raw_sock, buf + filled, chunk, 0);
            uint32_t wait_ms = lv_tick_get() - rt0;
            if (rd <= 0) {
                if (rd < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) && s_playing) continue;
                break;
            }
            /* If we actually waited for the network, we are caught up to the live edge */
            if (wait_ms >= 8) drop_acc = 0;
            filled += (size_t)rd;
            filled = h264_drain_nb(hs, raw_sock, buf, filled, VID_H264_BUF_SZ);
        }

        /* Align to first NAL start code */
        first = find_nal_start(buf, filled, 0);
        if (first < 0) {
            if (filled > 4) { memmove(buf, buf + filled - 4, 4); filled = 4; }
            continue;
        }
        if (first > 0) {
            memmove(buf, buf + first, filled - (size_t)first);
            filled -= (size_t)first;
        }

        /* 2. Smooth adaptive real-time pacing:
         *    - Keep decoding continuously across the GOP (zero mid-GOP freeze!).
         *    - As soon as the next IDR lands in our 512KB buffer, snap straight to it (<0.1ms gap).
         *    - On streams with disposable non-ref slices (nref==0), drop them evenly via Bresenham accumulator.
         *    - Safety valve only triggers skip_to_idr on multi-second long-GOP streams under heavy backlog. */
        size_t pos = 0;
        while (s_playing && pos + 4 < filled) {
            if (filled < VID_H264_BUF_SZ - 16384) {
                filled = h264_drain_nb(hs, raw_sock, buf, filled, VID_H264_BUF_SZ);
            }

            h264_ahead_t ahead = h264_scan_ahead(buf, filled, pos);

            /* Instant zero-freeze IDR catch-up: drop stale tail P-frames and start the new GOP immediately */
            if (ahead.latest_idr_jump > (ssize_t)pos) {
                ssize_t scan = (ssize_t)pos;
                while (scan >= 0 && scan < ahead.latest_idr_jump) {
                    uint8_t nt = nal_header_byte(buf, filled, (size_t)scan) & 0x1F;
                    if (nt == 1 || nt == 5) s_dropped++;
                    scan = find_nal_start(buf, filled, (size_t)scan + 4);
                }
                pos         = (size_t)ahead.latest_idr_jump;
                skip_to_idr = false;
                drop_acc    = 0;
            }

            ssize_t next = find_nal_start(buf, filled, pos + 4);
            if (next < 0) break;

            uint8_t  hdr     = nal_header_byte(buf, filled, pos);
            uint8_t  ntype   = hdr & 0x1F;
            uint8_t  nref    = (hdr >> 5) & 0x03;
            size_t   backlog = filled - (size_t)next;
            uint32_t now_ms  = lv_tick_get();

            /* Long-GOP safety valve: only drop reference P-frames if no IDR is buffered AND lag is severe
             * (never fires on normal 1s-2s GOP streams where the next IDR arrives cleanly in the 512KB buffer). */
            if (!skip_to_idr && ntype == 1 && ahead.latest_idr_jump < 0 &&
                (backlog > (VID_H264_BUF_SZ * 2) / 3 ||
                 (ahead.queued_slices >= 45 && (now_ms - last_idr_ms) >= 2200))) {
                skip_to_idr = true;
            }

            if (skip_to_idr) {
                if (ntype == 5) {
                    skip_to_idr = false;
                    drop_acc    = 0;
                    last_idr_ms = now_ms;
                } else if (ntype == 7 || ntype == 8) {
                    /* Always feed SPS/PPS to keep decoder parameters fresh for the upcoming IDR */
                } else {
                    if (ntype == 1) s_dropped++;
                    pos = (size_t)next;
                    continue;
                }
            } else {
                if (ntype == 5) last_idr_ms = now_ms;

                /* Even Bresenham dropping for disposable non-reference slices (B-frames / temporal SVC) */
                if (ntype == 1 && nref == 0) {
                    uint32_t rate = 0;
                    if (ahead.queued_slices >= 12)      rate = 1000;
                    else if (ahead.queued_slices >= 3)  rate = (uint32_t)((ahead.queued_slices - 2) * 90);
                    if (rate > 1000) rate = 1000;

                    drop_acc += rate;
                    if (drop_acc >= 1000) {
                        drop_acc -= 1000;
                        s_dropped++;
                        pos = (size_t)next;
                        continue;
                    }
                }
            }

            esp_h264_dec_in_frame_t in = {
                .raw_data = { .buffer = buf + pos, .len = (uint32_t)(next - (ssize_t)pos) }
            };
            int64_t dt0 = esp_timer_get_time();
            bool got_frame = false;
            while (s_playing && in.raw_data.len > 0) {
                esp_h264_dec_out_frame_t out = {0};
                in.consume = 0;
                esp_h264_err_t er = esp_h264_dec_process(dec, &in, &out);
                if (er == ESP_H264_ERR_OK && out.out_size > 0 && out.outbuf && param && s_dec_buf[0] && s_dec_buf[1]) {
                    got_frame = true;
                    /* Only skip YUV->RGB conversion if consumer still has an unblitted frame waiting */
                    if (pipe_rgb_is_busy()) {
                        s_dropped++;
                    } else {
                        esp_h264_resolution_t r = {0};
                        if (esp_h264_dec_get_resolution(param, &r) == ESP_H264_ERR_OK &&
                            r.width > 0 && r.height > 0) {
                            rgb_slot = pipe_acquire_rgb_slot(rgb_slot);
                            uint16_t dw = 0, dh = 0;
                            i420_to_rgb565_fast(out.outbuf, r.width, r.height, (uint16_t *)s_dec_buf[rgb_slot], &dw, &dh);
                            pipe_submit_rgb(rgb_slot, dw, dh);
                            vTaskDelay(1);
                        }
                    }
                }
                if (in.consume == 0 || in.consume > in.raw_data.len) break;
                in.raw_data.buffer += in.consume;
                in.raw_data.len    -= in.consume;
            }
            if (got_frame) {
                uint32_t dur_us = (uint32_t)(esp_timer_get_time() - dt0);
                s_jpg_us = dur_us;
                uint32_t dur_ms = (dur_us + 500) / 1000;
                dec_ema_ms = (dec_ema_ms * 3 + dur_ms) >> 2;
                (void)dec_ema_ms;
                /* Drain socket right after decode so lwIP TCP window stays wide open */
                if (filled < VID_H264_BUF_SZ - 16384) {
                    filled = h264_drain_nb(hs, raw_sock, buf, filled, VID_H264_BUF_SZ);
                }
            }
            pos = (size_t)next;
        }
        if (pos > 0) {
            memmove(buf, buf + pos, filled - pos);
            filled -= pos;
        }
    }

    free(buf);
    esp_h264_dec_close(dec);
    esp_h264_dec_del(dec);
}

static bool url_ends_h264(const char *url)
{
    size_t n = strlen(url);
    return (n >= 5 && strcasecmp(url + n - 5, ".h264") == 0) ||
           (n >= 4 && strcasecmp(url + n - 4, ".264") == 0) ||
           (n >= 5 && strcasecmp(url + n - 5, "/h264") == 0);
}

static void video_worker_task(void *arg)
{
    (void)arg;
    s_task_alive = true;
    ESP_LOGI(TAG, "Stream worker started (Core %d, HW-JPEG=%d, PPA=%d, DPI-FB=%p): %s",
             xPortGetCoreID(), s_hw_jpeg != NULL, s_ppa_srm != NULL, s_dpi_fb, s_active_stream.url);
    set_worker_status("CONNECTING");

    if (strncasecmp(s_active_stream.url, "tcp://", 6) == 0) {
        char host[96], port[12], path[32];
        if (parse_url_host_port_path(s_active_stream.url, host, sizeof(host),
                                     port, sizeof(port), path, sizeof(path)) == 0) {
            int sock = tcp_connect_url(host, port, 3);
            if (sock >= 0) {
                set_worker_status("H.264");
                run_h264_stream(NULL, sock);
                if (s_active_sock == sock) s_active_sock = -1;
                close(sock);
            } else {
                set_worker_status("CONNECT FAILED");
            }
        } else {
            set_worker_status("BAD URL");
        }
        goto done;
    }

    http_stream_t *hs = heap_caps_calloc(1, sizeof(http_stream_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!hs) {
        set_worker_status("OOM");
        goto done;
    }

    while (s_playing) {
        if (http_stream_open(hs, s_active_stream.url) != 0) {
            vid_sleep_ms(1200);
            continue;
        }

        vid_codec_t mode = (vid_codec_t)s_active_stream.codec;
        if (mode == VID_CODEC_AUTO) {
            if (strstr(hs->content_type, "h264") || strstr(hs->content_type, "H264") ||
                url_ends_h264(s_active_stream.url)) {
                mode = VID_CODEC_H264;
            } else if (strstr(hs->content_type, "multipart")) {
                mode = VID_CODEC_MJPEG;
            } else if (strstr(hs->content_type, "jpeg") || strstr(hs->content_type, "jpg")) {
                mode = VID_CODEC_JPEG;
            } else {
                mode = VID_CODEC_MJPEG;
            }
        }

        if (mode == VID_CODEC_H264) {
            set_worker_status("H.264");
            run_h264_stream(hs, -1);
            http_stream_close(hs);
            if (s_playing) vid_sleep_ms(500);
        } else if (mode == VID_CODEC_JPEG) {
            set_worker_status("JPEG");
            run_single_jpeg(hs);
            http_stream_close(hs);
            if (s_playing) vid_sleep_ms(50);
        } else {
            set_worker_status("MJPEG");
            run_mjpeg_stream(hs);
            http_stream_close(hs);
            if (s_playing) vid_sleep_ms(500);
        }
    }

    http_stream_close(hs);
    free(hs);

done:
    ESP_LOGI(TAG, "Stream worker exited");
    s_playing = false;
    s_task_alive = false;
    vTaskDeleteWithCaps(NULL);
}

/* ---------- No-Signal Architectural Grid Viewfinder ---------- */
static void on_nosig_draw(lv_event_t *e)
{
    lv_obj_t *obj = lv_event_get_target(e);
    lv_layer_t *layer = lv_event_get_layer(e);
    if (!obj || !layer) return;

    lv_area_t c;
    lv_obj_get_coords(obj, &c);
    int32_t w = lv_area_get_width(&c);
    int32_t h = lv_area_get_height(&c);
    if (w <= 0 || h <= 0) return;

    lv_draw_rect_dsc_t line_dsc;
    lv_draw_rect_dsc_init(&line_dsc);
    line_dsc.bg_color     = lv_color_hex(0x181818);
    line_dsc.bg_opa       = LV_OPA_COVER;
    line_dsc.border_width = 0;
    line_dsc.radius       = 0;

    for (int32_t x = c.x1; x <= c.x2; x += 64) {
        lv_area_t a = { x, c.y1, x, c.y2 };
        lv_draw_rect(layer, &line_dsc, &a);
    }
    for (int32_t y = c.y1; y <= c.y2; y += 64) {
        lv_area_t a = { c.x1, y, c.x2, y };
        lv_draw_rect(layer, &line_dsc, &a);
    }

    int32_t cx = c.x1 + w / 2;
    int32_t cy = c.y1 + h / 2;

    lv_draw_rect_dsc_t ret_dsc;
    lv_draw_rect_dsc_init(&ret_dsc);
    ret_dsc.bg_opa       = LV_OPA_TRANSP;
    ret_dsc.border_color = lv_color_hex(0x2E2E2E);
    ret_dsc.border_opa   = LV_OPA_COVER;
    ret_dsc.border_width = 1;
    ret_dsc.radius       = 0;
    lv_area_t ret_a = { cx - 110, cy - 70, cx + 110, cy + 70 };
    lv_draw_rect(layer, &ret_dsc, &ret_a);

    lv_draw_rect_dsc_t cr_dsc;
    lv_draw_rect_dsc_init(&cr_dsc);
    cr_dsc.bg_color     = lv_color_hex(0x383838);
    cr_dsc.bg_opa       = LV_OPA_COVER;
    cr_dsc.border_width = 0;
    cr_dsc.radius       = 0;
    lv_area_t ch = { cx - 28, cy, cx + 28, cy };
    lv_area_t cv = { cx, cy - 28, cx, cy + 28 };
    lv_draw_rect(layer, &cr_dsc, &ch);
    lv_draw_rect(layer, &cr_dsc, &cv);
}

static lv_obj_t *make_hud_badge(lv_obj_t *parent, lv_align_t align, int32_t dx, int32_t dy, const char *text)
{
    const g3k_fonts_t *f = g3k_fonts_get();
    lv_obj_t *box = lv_obj_create(parent);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(box, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(box, lv_color_hex(0x080808), 0);
    lv_obj_set_style_bg_opa(box, LV_OPA_80, 0);
    lv_obj_set_style_border_color(box, lv_color_hex(0x333333), 0);
    lv_obj_set_style_border_width(box, 1, 0);
    lv_obj_set_style_radius(box, 0, 0);
    lv_obj_set_style_pad_hor(box, 10, 0);
    lv_obj_set_style_pad_ver(box, 4, 0);
    lv_obj_align(box, align, dx, dy);

    lv_obj_t *lbl = lv_label_create(box);
    lv_label_set_text(lbl, text ? text : "");
    lv_obj_set_style_text_font(lbl, f->mono_sm, 0);
    lv_obj_set_style_text_color(lbl, G3K_COL_TEXT, 0);
    return lbl;
}

static void update_chrome(bool force)
{
    char wstat[48] = {0};
    if (s_meta_mtx && xSemaphoreTake(s_meta_mtx, 0) == pdTRUE) {
        snprintf(wstat, sizeof(wstat), "%s", s_worker_status);
        xSemaphoreGive(s_meta_mtx);
    }

    const char *nm = s_active_stream.name[0] ? s_active_stream.name : "Stream";
    const char *st_s = s_has_signal ? "PLAYING" : (s_playing ? (wstat[0] ? wstat : "CONNECTING") : "STOPPED");
    char sub[96];
    if (s_has_stream) {
        snprintf(sub, sizeof(sub), "%.36s  %.24s", nm, st_s);
    } else {
        snprintf(sub, sizeof(sub), "NO STREAM");
    }
    if (force || strcmp(sub, s_last_hdr) != 0) {
        snprintf(s_last_hdr, sizeof(s_last_hdr), "%s", sub);
        ui_shell_set_top_title("Stream", sub);
    }

    if (s_hud_left && !s_fullscreen) {
        const char *cn = s_cnames[s_active_stream.codec < 4 ? s_active_stream.codec : 0];
        uint16_t sw = s_src_w, sh = s_src_h;
        char hud[64];
        if (s_has_signal && sw > 0 && sh > 0) {
            snprintf(hud, sizeof(hud), "%s %ux%u %lu FPS",
                     wstat[0] ? wstat : cn, (unsigned)sw, (unsigned)sh, (unsigned long)s_fps);
        } else {
            snprintf(hud, sizeof(hud), "%s", cn);
        }
        if (force || strcmp(hud, s_last_hud) != 0) {
            snprintf(s_last_hud, sizeof(s_last_hud), "%s", hud);
            lv_label_set_text(s_hud_left, hud);
        }
    }
}

static void start_stream(void)
{
    if (!s_has_stream || !s_active_stream.url[0] || !s_dec_buf[0] || !s_dec_buf[1]) {
        hal_audio_play(HAL_SFX_ERROR);
        ui_shell_toast("No stream");
        return;
    }
    s_playing           = false;
    int sock            = s_active_sock;
    if (sock >= 0) shutdown(sock, SHUT_RDWR);
    if (s_pipe_sem) xSemaphoreGive(s_pipe_sem);
    int wait = 0;
    while ((s_task_alive || s_blit_alive) && wait++ < 100) vTaskDelay(pdMS_TO_TICKS(25));

    s_pipe_kind         = PIPE_KIND_NONE;
    s_jpg_wr_idx        = 0;
    s_jpg_rdy_idx       = 1;
    s_jpg_busy_idx      = 2;
    s_jpg_rdy_valid     = false;
    s_rgb_rdy_idx       = -1;
    s_rgb_busy_idx      = -1;
    s_worker_has_signal = false;
    s_has_signal        = false;
    s_last_jpg_len      = 0;
    s_fps               = 0;
    s_dropped           = 0;
    s_max_gap_ms        = 0;
    s_gap_cur_max       = 0;
    s_fps_cnt           = 0;
    s_fps_ts            = lv_tick_get();
    s_last_frame_ms     = 0;
    s_playing           = true;
    set_worker_status("CONNECTING");
    update_chrome(true);

    /* Consumer task (Prio 4, Core 1): fires HW JPEG + PPA immediately when producer submits a frame */
    if (xTaskCreatePinnedToCoreWithCaps(video_blit_task, "g3k_vblit", 16384, NULL, 4, NULL, 1,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdTRUE) {
        s_playing = false;
        set_worker_status("TASK ERROR");
        ui_shell_toast("Task error");
        update_chrome(true);
        return;
    }
    /* Producer task (Prio 3, Core 1): TCP recv + MJPEG framing / H.264 SW decode */
    if (xTaskCreatePinnedToCoreWithCaps(video_worker_task, "g3k_vid", 32768, NULL, 3, NULL, 1,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdTRUE) {
        s_playing = false;
        if (s_pipe_sem) xSemaphoreGive(s_pipe_sem);
        set_worker_status("TASK ERROR");
        ui_shell_toast("Task error");
        update_chrome(true);
    }
}

static void do_snapshot(void)
{
    if (!hal_sdcard_is_mounted()) { hal_audio_play(HAL_SFX_ERROR); ui_shell_toast("No SD card"); return; }
    if (!s_last_jpg || s_last_jpg_len == 0) { hal_audio_play(HAL_SFX_ERROR); ui_shell_toast("No JPEG frame"); return; }

    hal_sdcard_ensure_default_dirs();
    time_t now = 0; struct tm tm_now = {0};
    time(&now); localtime_r(&now, &tm_now);
    char fname[64], full[128];
    snprintf(fname, sizeof(fname), "CAM_%04d%02d%02d_%02d%02d%02d.jpg",
             tm_now.tm_year + 1900, tm_now.tm_mon + 1, tm_now.tm_mday,
             tm_now.tm_hour, tm_now.tm_min, tm_now.tm_sec);
    snprintf(full, sizeof(full), "%s/%s", G3K_DIR_DCIM, fname);

    if (s_meta_mtx && xSemaphoreTake(s_meta_mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
        FILE *f = fopen(full, "wb");
        if (f) { fwrite(s_last_jpg, 1, s_last_jpg_len, f); fclose(f); g3k_nextcloud_notify_dirty(); hal_audio_play(HAL_SFX_SHUTTER); ui_shell_toast(fname); }
        else   { hal_audio_play(HAL_SFX_ERROR); ui_shell_toast("Write error"); }
        xSemaphoreGive(s_meta_mtx);
    }
}

static void apply_fullscreen(bool fs)
{
    /* Called on LVGL thread (already holds bsp_display_lock -> worker cannot touch DMA2D/PPA) */
    s_dpi_paused = true;

    s_fullscreen = fs;
    s_view_y     = fs ? 0 : G3K_STATUS_BAR_H;
    s_view_w     = G3K_SCREEN_W;
    s_view_h     = fs ? G3K_SCREEN_H : G3K_CONTENT_H;
    s_scale_up   = fs;

    ui_shell_set_fullscreen(fs);
    if (s_hud_left) {
        lv_obj_t *p = lv_obj_get_parent(s_hud_left);
        if (p) { if (fs) lv_obj_add_flag(p, LV_OBJ_FLAG_HIDDEN); else lv_obj_remove_flag(p, LV_OBJ_FLAG_HIDDEN); }
    }
    if (s_hud_right) {
        lv_obj_t *p = lv_obj_get_parent(s_hud_right);
        if (p) { if (fs) lv_obj_add_flag(p, LV_OBJ_FLAG_HIDDEN); else lv_obj_remove_flag(p, LV_OBJ_FLAG_HIDDEN); }
    }
    if (!fs) update_chrome(true);

    lv_obj_invalidate(lv_screen_active());
    lv_refr_now(NULL);

    s_dpi_paused = false;
}

static void toggle_fullscreen(void)
{
    hal_audio_play(HAL_SFX_NAV);
    apply_fullscreen(!s_fullscreen);
}

static void ctx_snap(void *ud) { (void)ud; do_snapshot(); }
static void ctx_fs(void *ud)   { (void)ud; toggle_fullscreen(); }

static void open_vid_ctx(void)
{
    s_dpi_paused = true;
    const g3k_ctx_item_t items[] = {
        { s_fullscreen ? "Exit Fullscreen" : "Fullscreen", "Enter", ctx_fs,   NULL, NULL },
        { "Snapshot to SD",                                "Space", ctx_snap, NULL, NULL },
    };
    ui_shell_open_ctx("MEDIA STREAMING", items, sizeof(items) / sizeof(items[0]));
}

static bool vid_key_cb(uint32_t lv_key, uint8_t mod, uint8_t hid, void *ctx)
{
    (void)mod; (void)hid; (void)ctx;
    if (HAL_IS_MENU_KEY(lv_key, mod, hid)) { open_vid_ctx(); return true; }
    if (lv_key == 'f' || lv_key == 'F' || lv_key == LV_KEY_ENTER) { toggle_fullscreen(); return true; }
    if (lv_key == LV_KEY_ESC && s_fullscreen) { toggle_fullscreen(); return true; }
    if (lv_key == ' ')          { do_snapshot(); return true; }
    return false;
}

static void video_poll_cb(lv_timer_t *t)
{
    (void)t;

    /* Resume direct DPI blits cleanly after context menu closes */
    if (s_dpi_paused && !ui_shell_is_ctx_open()) {
        lv_obj_invalidate(lv_screen_active());
        lv_refr_now(NULL);
        s_dpi_paused = false;
    }

    uint32_t now = lv_tick_get();
    bool live = s_worker_has_signal && s_playing && ((now - s_last_frame_ms) <= 3500);
    if (live != s_has_signal) {
        s_dpi_paused = true;
        s_has_signal = live;
        if (!live) {
            s_worker_has_signal = false;
            s_fps = 0;
            s_max_gap_ms = 0;
            s_gap_cur_max = 0;
            s_fps_cnt = 0;
        }
        if (s_nosig_bg) {
            if (live) lv_obj_add_flag(s_nosig_bg, LV_OBJ_FLAG_HIDDEN);
            else      lv_obj_remove_flag(s_nosig_bg, LV_OBJ_FLAG_HIDDEN);
        }
        update_chrome(true);
        lv_obj_invalidate(lv_screen_active());
        lv_refr_now(NULL);
        s_dpi_paused = ui_shell_is_ctx_open();
    } else if (!s_dpi_paused) {
        update_chrome(false);
    }
}

void app_video_create(lv_obj_t *parent)
{
    if (!s_meta_mtx) s_meta_mtx = xSemaphoreCreateMutex();
    if (!s_pipe_mtx) s_pipe_mtx = xSemaphoreCreateMutex();
    if (!s_pipe_sem) s_pipe_sem = xSemaphoreCreateBinary();

    s_dpi_fb = g3k_display_get_dpi_fb(&s_dpi_fb_sz);

    jpeg_decode_memory_alloc_cfg_t out_cfg = { .buffer_direction = JPEG_DEC_ALLOC_OUTPUT_BUFFER };
    jpeg_decode_memory_alloc_cfg_t in_cfg  = { .buffer_direction = JPEG_DEC_ALLOC_INPUT_BUFFER };
    for (int i = 0; i < 2; i++) {
        if (!s_dec_buf[i]) s_dec_buf[i] = jpeg_alloc_decoder_mem(VID_DEC_BUF_SZ, &out_cfg, &s_dec_buf_sz);
    }
    for (int i = 0; i < 3; i++) {
        if (!s_jpg_dma[i]) s_jpg_dma[i] = jpeg_alloc_decoder_mem(VID_JPG_MAX_SZ, &in_cfg,  &s_jpg_dma_sz);
    }
    if (!s_last_jpg) s_last_jpg = heap_caps_malloc(VID_JPG_MAX_SZ, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);

    if (!s_hw_jpeg) {
        jpeg_decode_engine_cfg_t jeng = { .intr_priority = 0, .timeout_ms = 80 };
        if (jpeg_new_decoder_engine(&jeng, &s_hw_jpeg) != ESP_OK) s_hw_jpeg = NULL;
    }
    if (!s_ppa_srm) {
        ppa_client_config_t pcfg = {
            .oper_type = PPA_OPERATION_SRM,
            .max_pending_trans_num = 1,
            .data_burst_length = PPA_DATA_BURST_LENGTH_128,
        };
        if (ppa_register_client(&pcfg, &s_ppa_srm) != ESP_OK) s_ppa_srm = NULL;
    }

    s_dpi_paused        = false;
    s_has_stream        = false;
    s_has_signal        = false;
    s_worker_has_signal = false;
    s_fullscreen        = false;
    s_view_y            = G3K_STATUS_BAR_H;
    s_view_w            = G3K_SCREEN_W;
    s_view_h            = G3K_CONTENT_H;
    s_scale_up          = false;
    s_src_w             = 0;
    s_src_h             = 0;
    s_last_frame_ms     = 0;
    s_fps               = 0;
    s_fps_cnt           = 0;
    s_fps_ts            = lv_tick_get();
    s_last_hdr[0]       = '\0';
    s_last_hud[0]       = '\0';
    memset(&s_active_stream, 0, sizeof(s_active_stream));

    int launch_idx = s_next_stream;
    s_next_stream = -1;

    g3k_state_lock();
    g3k_state_t *st = g3k_state_get();
    if (launch_idx >= 0 && (size_t)launch_idx < st->stream_count) {
        s_active_stream = st->streams[launch_idx];
        s_has_stream = true;
    } else if (st->stream_count > 0) {
        s_active_stream = st->streams[0];
        s_has_stream = true;
    }
    g3k_state_unlock();

    const g3k_hint_t hints[] = {
        { "Enter", "Fullscreen" },
        { "Space", "Snapshot" },
        { "Alt+Z", "Menu" },
        { "Esc",   "Exit" },
    };
    ui_shell_set_hints(hints, sizeof(hints) / sizeof(hints[0]));

    if (s_has_stream) {
        char rstat[64];
        snprintf(rstat, sizeof(rstat), "%.56s", s_active_stream.url);
        ui_shell_set_status_right(rstat);
    } else {
        ui_shell_set_status_right("");
    }

    lv_obj_t *vf = g3k_ui_pane(parent, lv_color_hex(0x050505));
    lv_obj_set_size(vf, LV_PCT(100), LV_PCT(100));
    lv_obj_remove_flag(vf, LV_OBJ_FLAG_SCROLLABLE);

    s_nosig_bg = lv_obj_create(vf);
    lv_obj_set_size(s_nosig_bg, LV_PCT(100), LV_PCT(100));
    lv_obj_align(s_nosig_bg, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_remove_flag(s_nosig_bg, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(s_nosig_bg, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_bg_color(s_nosig_bg, lv_color_hex(0x060606), 0);
    lv_obj_set_style_bg_opa(s_nosig_bg, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_nosig_bg, 0, 0);
    lv_obj_set_style_radius(s_nosig_bg, 0, 0);
    lv_obj_set_style_pad_all(s_nosig_bg, 0, 0);
    lv_obj_add_event_cb(s_nosig_bg, on_nosig_draw, LV_EVENT_DRAW_MAIN, NULL);

    s_hud_left  = make_hud_badge(vf, LV_ALIGN_TOP_LEFT,  16, 14, "");
    s_hud_right = make_hud_badge(vf, LV_ALIGN_TOP_RIGHT, -16, 14, "SD /Gadget3000/dcim");
    update_chrome(true);

    if (s_has_stream) {
        start_stream();
    }

    ui_shell_set_app_key_cb(vid_key_cb, NULL);
    s_tmr = lv_timer_create(video_poll_cb, 50, NULL);
}

void app_video_destroy(void)
{
    if (s_tmr) { lv_timer_delete(s_tmr); s_tmr = NULL; }
    s_dpi_paused = true;
    s_playing    = false;
    int sock = s_active_sock;
    if (sock >= 0) shutdown(sock, SHUT_RDWR);
    if (s_pipe_sem) xSemaphoreGive(s_pipe_sem);
    int wait = 0;
    while ((s_task_alive || s_blit_alive) && wait++ < 120) vTaskDelay(pdMS_TO_TICKS(25));

    s_nosig_bg = s_hud_left = s_hud_right = NULL;

    if (!s_task_alive && !s_blit_alive) {
        /* Keep s_hw_jpeg and s_ppa_srm persistent to avoid DMA2D/ISR teardown churn */
        if (s_meta_mtx && xSemaphoreTake(s_meta_mtx, pdMS_TO_TICKS(150)) == pdTRUE) {
            for (int i = 0; i < 2; i++) { free(s_dec_buf[i]); s_dec_buf[i] = NULL; }
            for (int i = 0; i < 3; i++) { free(s_jpg_dma[i]); s_jpg_dma[i] = NULL; }
            free(s_last_jpg); s_last_jpg = NULL;
            s_last_jpg_len = 0;
            s_worker_status[0] = '\0';
            xSemaphoreGive(s_meta_mtx);
        } else {
            for (int i = 0; i < 2; i++) { free(s_dec_buf[i]); s_dec_buf[i] = NULL; }
            for (int i = 0; i < 3; i++) { free(s_jpg_dma[i]); s_jpg_dma[i] = NULL; }
            free(s_last_jpg); s_last_jpg = NULL;
        }
    }
    s_has_stream        = false;
    s_has_signal        = false;
    s_worker_has_signal = false;
    s_fullscreen        = false;
    s_src_w             = 0;
    s_src_h             = 0;
    s_last_frame_ms     = 0;
    s_fps               = 0;
    s_fps_cnt           = 0;
    s_fps_ts            = 0;
    s_last_hdr[0]       = '\0';
    s_last_hud[0]       = '\0';
    ui_shell_set_top_title(NULL, NULL);
}
