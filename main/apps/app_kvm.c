#include "apps/app_kvm.h"
#include "ui/ui_shell.h"
#include "core/ch9329.h"
#include "core/fonts.h"
#include "core/theme.h"
#include "core/nextcloud.h"
#include "hal/hal_usb.h"
#include "hal/hal_sdcard.h"
#include "hal/hal_input.h"
#include "hal/hal_audio.h"
#include "app_config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "bsp/esp-bsp.h"
#include "driver/jpeg_decode.h"
#include "driver/ppa.h"
#include "jpeg_decoder.h"

static const char *TAG = "app_kvm";

#define KVM_MAX_JPG_SZ  (256 * 1024)
#define KVM_MAX_W       G3K_SCREEN_W
#define KVM_MAX_H       G3K_SCREEN_H
#define KVM_PAD_H       ((KVM_MAX_H + 15) & ~15)
#define KVM_DEC_BUF_SZ  (KVM_MAX_W * KVM_PAD_H * 2)
#define KVM_DPI_PHYS_W  720
#define KVM_DPI_PHYS_H  1280

static const uint32_t s_kvm_bauds[] = { 57600, 9600, 115200 };

/* Persistent runtime preferences (shared with Launcher KVM menu) */
static bool     s_mouse_abs = false; /* false=Relative, true=Absolute */
static uint32_t s_kvm_baud  = CH9329_DEFAULT_BAUD;

/* Virtual cursor for USB/BLE mouse when in Absolute mode (0..4095) */
static int32_t  s_abs_x = 2048;
static int32_t  s_abs_y = 2048;

/* Active displayed video rect on screen (logical 1280x720) for touchscreen absolute mouse mapping */
static volatile int32_t s_disp_lx = 0;
static volatile int32_t s_disp_ly = G3K_STATUS_BAR_H;
static volatile int32_t s_disp_dw = G3K_SCREEN_W;
static volatile int32_t s_disp_dh = G3K_CONTENT_H;

/* UI widgets */
static lv_obj_t   *s_vf         = NULL;
static lv_obj_t   *s_nosig_bg   = NULL;
static lv_obj_t   *s_hud_left   = NULL;
static lv_obj_t   *s_hud_right  = NULL;
static lv_timer_t *s_tmr        = NULL;
static bool        s_fullscreen = false;

/* Direct DPI / HW JPEG / PPA pipeline */
static void         *s_dpi_fb     = NULL;
static size_t        s_dpi_fb_sz  = 0;
static volatile bool s_dpi_paused = false;

static volatile uint16_t s_view_y   = G3K_STATUS_BAR_H;
static volatile uint16_t s_view_w   = G3K_SCREEN_W;
static volatile uint16_t s_view_h   = G3K_CONTENT_H;
static volatile bool     s_scale_up = false;

static jpeg_decoder_handle_t s_hw_jpeg = NULL;
static ppa_client_handle_t   s_ppa_srm = NULL;

static SemaphoreHandle_t s_jpg_mtx = NULL;
static SemaphoreHandle_t s_uvc_sem = NULL;

static uint8_t *s_jpg_in     = NULL;
static size_t   s_jpg_in_len = 0;
static uint8_t *s_jpg_dma    = NULL;
static size_t   s_jpg_dma_sz = 0;
static uint8_t *s_dec_buf    = NULL;
static size_t   s_dec_buf_sz = 0;

static volatile uint16_t s_cur_w = 0, s_cur_h = 0;
static volatile bool     s_worker_run        = false;
static volatile bool     s_worker_alive      = false;
static volatile bool     s_worker_has_signal = false;
static volatile uint32_t s_last_frame_ms     = 0;
static volatile uint32_t s_fps               = 0;
static bool              s_has_signal        = false;
static uint32_t          s_frame_count       = 0;
static uint32_t          s_last_fps_ts       = 0;

static hal_usb_uvc_mode_t s_modes[HAL_USB_UVC_MAX_MODES];
static size_t             s_mode_cnt          = 0;
static size_t             s_mode_idx          = 0;
static uint32_t           s_seen_uvc_gen      = 0xFFFFFFFFU;
static uint32_t           s_uvc_retry_ms      = 0;
static uint32_t           s_seen_ser_gen      = 0xFFFFFFFFU;
static uint32_t           s_ser_retry_ms      = 0;
static uint32_t           s_info_poll_ms      = 0;

static char s_last_hud_l[64] = "";
static char s_last_hud_r[64] = "";
static char s_ctx_res_lbls[HAL_USB_UVC_MAX_MODES][28];
static char s_ctx_mouse_r[16];
static char s_ctx_baud_r[16];

bool     app_kvm_get_mouse_abs(void)      { return s_mouse_abs; }
void     app_kvm_set_mouse_abs(bool m)    { s_mouse_abs = m; }
uint32_t app_kvm_get_baud(void)           { return s_kvm_baud; }
void     app_kvm_set_baud(uint32_t baud)  { if (baud > 0) s_kvm_baud = baud; }

/* ==================== UVC Mode Selection & Direct DPI Blit ==================== */
static size_t pick_best_mode_idx(const hal_usb_uvc_mode_t *modes, size_t cnt)
{
    if (cnt == 0) return 0;
    size_t best = 0;
    for (size_t i = 0; i < cnt; i++) {
        if (modes[i].width <= KVM_MAX_W && modes[i].height <= KVM_MAX_H) {
            best = i;
        }
    }
    return best;
}

static void refresh_uvc_modes(void)
{
    s_seen_uvc_gen = hal_usb_uvc_generation();
    s_mode_cnt     = hal_usb_uvc_get_modes(s_modes, HAL_USB_UVC_MAX_MODES);
    s_mode_idx     = pick_best_mode_idx(s_modes, s_mode_cnt);
}

static void kvm_blit_direct_dpi_locked(const uint8_t *src, uint32_t src_pic_w, uint32_t src_pic_h,
                                       uint32_t src_w, uint32_t src_h)
{
    if (!s_ppa_srm || !s_dpi_fb || !src || src_w == 0 || src_h == 0 || !s_worker_run) return;
    if (s_dpi_paused || ui_shell_is_ctx_open()) return;

    uint16_t vy = s_view_y, vw = s_view_w, vh = s_view_h;
    bool scale_up = s_scale_up;

    uint32_t q = 16;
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

    if (dw > 0 && dh > 0 && (vy + vh) <= KVM_DPI_PHYS_W && dw <= KVM_DPI_PHYS_H) {
        uint32_t lx = (vw - dw) / 2;
        uint32_t ly = vy + (vh - dh) / 2;
        s_disp_lx = (int32_t)lx;
        s_disp_ly = (int32_t)ly;
        s_disp_dw = (int32_t)dw;
        s_disp_dh = (int32_t)dh;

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
                .pic_w          = KVM_DPI_PHYS_W,
                .pic_h          = KVM_DPI_PHYS_H,
                .block_offset_x = ly,
                .block_offset_y = KVM_DPI_PHYS_H - (lx + dw),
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
        if (ppa_do_scale_rotate_mirror(s_ppa_srm, &srm) == ESP_OK) {
            uint32_t now = lv_tick_get();
            s_last_frame_ms = now;
            s_worker_has_signal = true;
            s_frame_count++;
            if (now - s_last_fps_ts >= 1000) {
                s_fps = s_frame_count;
                s_frame_count = 0;
                s_last_fps_ts = now;
            }
        }
    }
}

static void kvm_blit_direct_dpi(const uint8_t *src, uint32_t src_pic_w, uint32_t src_pic_h,
                                uint32_t src_w, uint32_t src_h)
{
    if (s_dpi_paused || !s_worker_run || ui_shell_is_ctx_open()) return;
    if (!bsp_display_lock(40)) return;
    kvm_blit_direct_dpi_locked(src, src_pic_w, src_pic_h, src_w, src_h);
    bsp_display_unlock();
}

static void on_uvc_frame(const uint8_t *mjpeg, size_t len, uint16_t w, uint16_t h, void *ctx)
{
    (void)ctx;
    if (!s_jpg_mtx || !s_jpg_in || len == 0 || len > KVM_MAX_JPG_SZ) return;
    if (xSemaphoreTake(s_jpg_mtx, 0) == pdTRUE) {
        memcpy(s_jpg_in, mjpeg, len);
        s_jpg_in_len = len;
        s_cur_w = w;
        s_cur_h = h;
        xSemaphoreGive(s_jpg_mtx);
        if (s_uvc_sem) xSemaphoreGive(s_uvc_sem);
    }
}

static void kvm_decode_worker(void *arg)
{
    (void)arg;
    s_worker_alive = true;
    uint8_t *sw_workbuf = heap_caps_malloc(4096, MALLOC_CAP_DEFAULT);

    while (s_worker_run) {
        if (xSemaphoreTake(s_uvc_sem, pdMS_TO_TICKS(50)) != pdTRUE) continue;
        if (!s_worker_run) break;

        size_t len = 0;
        if (s_jpg_mtx && xSemaphoreTake(s_jpg_mtx, pdMS_TO_TICKS(20)) == pdTRUE) {
            len = s_jpg_in_len;
            if (len > 0 && len <= s_jpg_dma_sz && s_jpg_dma) {
                memcpy(s_jpg_dma, s_jpg_in, len);
            } else {
                len = 0;
            }
            xSemaphoreGive(s_jpg_mtx);
        }
        if (len < 4 || !s_dec_buf) continue;

        bool decoded = false;
        if (s_hw_jpeg) {
            jpeg_decode_picture_info_t jinfo = {0};
            if (jpeg_decoder_get_info(s_jpg_dma, (uint32_t)len, &jinfo) == ESP_OK &&
                jinfo.width > 0 && jinfo.height > 0) {
                uint32_t w_align = (jinfo.sample_method == JPEG_DOWN_SAMPLING_YUV420 ||
                                    jinfo.sample_method == JPEG_DOWN_SAMPLING_YUV422) ? 16 : 8;
                uint32_t h_align = (jinfo.sample_method == JPEG_DOWN_SAMPLING_YUV420) ? 16 : 8;
                uint32_t pad_w   = (jinfo.width  + w_align - 1) & ~(w_align - 1);
                uint32_t pad_h   = (jinfo.height + h_align - 1) & ~(h_align - 1);
                if ((uint64_t)pad_w * pad_h * 2 <= s_dec_buf_sz && pad_w <= KVM_MAX_W && pad_h <= KVM_PAD_H) {
                    if (!s_dpi_paused && s_worker_run && !ui_shell_is_ctx_open() && bsp_display_lock(40)) {
                        if (!s_dpi_paused && s_worker_run && !ui_shell_is_ctx_open()) {
                            jpeg_decode_cfg_t jcfg = {
                                .output_format = JPEG_DECODE_OUT_FORMAT_RGB565,
                                .rgb_order     = JPEG_DEC_RGB_ELEMENT_ORDER_BGR,
                                .conv_std      = JPEG_YUV_RGB_CONV_STD_BT601,
                            };
                            uint32_t out_bytes = 0;
                            if (jpeg_decoder_process(s_hw_jpeg, &jcfg, s_jpg_dma, (uint32_t)len,
                                                     s_dec_buf, (uint32_t)s_dec_buf_sz, &out_bytes) == ESP_OK) {
                                kvm_blit_direct_dpi_locked(s_dec_buf, pad_w, pad_h, jinfo.width, jinfo.height);
                                decoded = true;
                            }
                        }
                        bsp_display_unlock();
                    }
                }
            }
        }

        if (!decoded) {
            esp_jpeg_image_cfg_t cfg = {
                .indata      = s_jpg_dma,
                .indata_size = (uint32_t)len,
                .outbuf      = s_dec_buf,
                .outbuf_size = (uint32_t)s_dec_buf_sz,
                .out_format  = JPEG_IMAGE_FORMAT_RGB565,
                .out_scale   = (s_cur_w > KVM_MAX_W) ? JPEG_IMAGE_SCALE_1_2 : JPEG_IMAGE_SCALE_0,
                .advanced    = { .working_buffer = sw_workbuf, .working_buffer_size = sw_workbuf ? 4096 : 0 },
            };
            esp_jpeg_image_output_t jout = {0};
            if (esp_jpeg_decode(&cfg, &jout) == ESP_OK && jout.width > 0 && jout.height > 0) {
                kvm_blit_direct_dpi(s_dec_buf, jout.width, jout.height, jout.width, jout.height);
            }
        }
        vTaskDelay(1);
    }

    free(sw_workbuf);
    s_worker_alive = false;
    vTaskDeleteWithCaps(NULL);
}

static bool try_open_mode(const hal_usb_uvc_mode_t *m)
{
    if (!m || m->width == 0 || m->height == 0) return false;
    if (m->fps > 0 && hal_usb_uvc_start(m->width, m->height, m->fps, on_uvc_frame, NULL) == ESP_OK) {
        return true;
    }
    if (hal_usb_uvc_start(m->width, m->height, 0, on_uvc_frame, NULL) == ESP_OK) {
        return true;
    }
    return false;
}

static void start_uvc_hw_stream(void)
{
    if (s_seen_uvc_gen != hal_usb_uvc_generation()) {
        refresh_uvc_modes();
    }
    if (s_mode_cnt > 0) {
        if (s_mode_idx >= s_mode_cnt) s_mode_idx = pick_best_mode_idx(s_modes, s_mode_cnt);
        if (try_open_mode(&s_modes[s_mode_idx])) return;
        for (size_t step = s_mode_cnt; step > 0; step--) {
            size_t idx = step - 1;
            if (idx == s_mode_idx) continue;
            if (try_open_mode(&s_modes[idx])) {
                s_mode_idx = idx;
                return;
            }
        }
    } else {
        static const hal_usb_uvc_mode_t k_fb[] = {
            { 1280, 720, 0 }, { 800, 600, 0 }, { 640, 480, 0 },
        };
        for (size_t i = 0; i < sizeof(k_fb) / sizeof(k_fb[0]); i++) {
            if (try_open_mode(&k_fb[i])) return;
        }
    }
    s_uvc_retry_ms = lv_tick_get() + 1500;
}

/* ==================== Raw HID Passthrough & Touchscreen Mapping ==================== */
static bool kvm_raw_kbd_cb(uint8_t mod, const uint8_t keys[6], bool is_tap, void *ctx)
{
    (void)ctx;
    if (ui_shell_is_ctx_open()) return false;
    if (!ch9329_is_open()) return true; /* Swallow keys while in KVM even if HID bridge not yet attached */

    if (is_tap) {
        ch9329_send_key_tap(mod, keys ? keys[0] : 0);
    } else {
        ch9329_send_kbd_report(mod, keys);
    }
    return true;
}

static bool kvm_raw_mouse_cb(uint8_t buttons, int8_t dx, int8_t dy, int8_t wheel, void *ctx)
{
    (void)ctx;
    if (ui_shell_is_ctx_open()) return false;
    if (!ch9329_is_open()) return true;

    if (s_mouse_abs) {
        s_abs_x += (int32_t)dx * 4;
        s_abs_y += (int32_t)dy * 6;
        if (s_abs_x < 0) s_abs_x = 0;
        if (s_abs_x > 4095) s_abs_x = 4095;
        if (s_abs_y < 0) s_abs_y = 0;
        if (s_abs_y > 4095) s_abs_y = 4095;
        ch9329_send_mouse_abs(buttons, (uint16_t)s_abs_x, (uint16_t)s_abs_y, wheel);
    } else {
        ch9329_send_mouse_rel(buttons, dx, dy, wheel);
    }
    return true;
}

static void on_vf_touch_event(lv_event_t *e)
{
    if (ui_shell_is_ctx_open() || !ch9329_is_open()) return;
    lv_indev_t *ind = lv_indev_active();
    if (!ind) return;

    lv_point_t pt;
    lv_indev_get_point(ind, &pt);

    int32_t lx = s_disp_lx, ly = s_disp_ly;
    int32_t dw = s_disp_dw > 0 ? s_disp_dw : G3K_SCREEN_W;
    int32_t dh = s_disp_dh > 0 ? s_disp_dh : G3K_CONTENT_H;

    int32_t rx = pt.x - lx;
    int32_t ry = pt.y - ly;
    if (rx < 0) rx = 0;
    if (rx >= dw) rx = dw - 1;
    if (ry < 0) ry = 0;
    if (ry >= dh) ry = dh - 1;

    uint16_t ax = (uint16_t)((rx * 4095) / (dw > 1 ? dw - 1 : 1));
    uint16_t ay = (uint16_t)((ry * 4095) / (dh > 1 ? dh - 1 : 1));
    s_abs_x = ax;
    s_abs_y = ay;

    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_PRESSED || code == LV_EVENT_PRESSING) {
        ch9329_send_mouse_abs(CH9329_BTN_LEFT, ax, ay, 0);
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        ch9329_send_mouse_abs(0, ax, ay, 0);
    }
}

/* ==================== HUD & No-Signal Reticle ==================== */
static void update_hud(bool force)
{
    if (s_fullscreen) return;

    if (s_hud_left) {
        char buf[64];
        if (s_has_signal) {
            uint16_t w = s_cur_w ? s_cur_w : (s_mode_cnt > 0 ? s_modes[s_mode_idx].width : 0);
            uint16_t h = s_cur_h ? s_cur_h : (s_mode_cnt > 0 ? s_modes[s_mode_idx].height : 0);
            snprintf(buf, sizeof(buf), "KVM %ux%u %lu FPS",
                     (unsigned)w, (unsigned)h, (unsigned long)s_fps);
        } else if (hal_usb_uvc_is_present() && s_mode_cnt > 0 && s_mode_idx < s_mode_cnt) {
            snprintf(buf, sizeof(buf), "KVM %ux%u",
                     (unsigned)s_modes[s_mode_idx].width, (unsigned)s_modes[s_mode_idx].height);
        } else {
            snprintf(buf, sizeof(buf), "KVM");
        }
        if (force || strcmp(buf, s_last_hud_l) != 0) {
            snprintf(s_last_hud_l, sizeof(s_last_hud_l), "%s", buf);
            lv_label_set_text(s_hud_left, buf);
        }
    }

    if (s_hud_right) {
        char buf[64];
        ch9329_info_t info = {0};
        bool has_info = ch9329_get_info(&info);
        const char *mm = s_mouse_abs ? "ABS" : "REL";
        if (ch9329_is_open()) {
            if (has_info && info.caps_lock) {
                snprintf(buf, sizeof(buf), "HID OK  CAPS  %s", mm);
            } else {
                snprintf(buf, sizeof(buf), "HID OK  %s", mm);
            }
        } else {
            snprintf(buf, sizeof(buf), "HID --  %s", mm);
        }
        if (force || strcmp(buf, s_last_hud_r) != 0) {
            snprintf(s_last_hud_r, sizeof(s_last_hud_r), "%s", buf);
            lv_label_set_text(s_hud_right, buf);
        }
    }
}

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

/* ==================== Actions & Alt+Z Context Menu ==================== */
static void capture_photo(void)
{
    if (!hal_sdcard_is_mounted()) { hal_audio_play(HAL_SFX_ERROR); ui_shell_toast("No SD card"); return; }
    if (!s_has_signal || !s_jpg_mtx || !s_jpg_in || s_jpg_in_len == 0) {
        hal_audio_play(HAL_SFX_ERROR);
        ui_shell_toast("No signal");
        return;
    }

    uint8_t *copy = NULL;
    size_t len = 0;
    if (xSemaphoreTake(s_jpg_mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
        if (s_jpg_in_len > 0) {
            copy = heap_caps_malloc(s_jpg_in_len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (copy) { memcpy(copy, s_jpg_in, s_jpg_in_len); len = s_jpg_in_len; }
        }
        xSemaphoreGive(s_jpg_mtx);
    }
    if (!copy || len == 0) { ui_shell_toast("Capture failed"); return; }

    hal_sdcard_ensure_default_dirs();
    time_t now = 0; struct tm tm_now = {0};
    time(&now); localtime_r(&now, &tm_now);

    char fname[64], full[128];
    snprintf(fname, sizeof(fname), "KVM_%04d%02d%02d_%02d%02d%02d.jpg",
             tm_now.tm_year + 1900, tm_now.tm_mon + 1, tm_now.tm_mday,
             tm_now.tm_hour, tm_now.tm_min, tm_now.tm_sec);
    snprintf(full, sizeof(full), "%s/%s", G3K_DIR_DCIM, fname);

    FILE *f = fopen(full, "wb");
    if (f) {
        fwrite(copy, 1, len, f);
        fclose(f);
        g3k_nextcloud_notify_dirty();
        hal_audio_play(HAL_SFX_SHUTTER);
        ui_shell_toast(fname);
    } else {
        hal_audio_play(HAL_SFX_ERROR);
        ui_shell_toast("Write error");
    }
    free(copy);
}

static void apply_fullscreen(bool fs)
{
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
    if (!fs) update_hud(true);

    lv_obj_invalidate(lv_screen_active());
    lv_refr_now(NULL);
    s_dpi_paused = false;
}

static void select_res(size_t idx)
{
    if (idx >= s_mode_cnt) return;
    s_mode_idx = idx;
    update_hud(true);
    if (hal_usb_uvc_is_streaming()) {
        hal_usb_uvc_stop();
        s_worker_has_signal = false;
        s_uvc_retry_ms = 0;
        start_uvc_hw_stream();
    }
}

static void ctx_fs(void *ud)      { (void)ud; hal_audio_play(HAL_SFX_NAV); apply_fullscreen(!s_fullscreen); }
static void ctx_capture(void *ud) { (void)ud; capture_photo(); }
static void ctx_res(void *ud)     { select_res((size_t)(uintptr_t)ud); }

static void ctx_mouse_toggle(void *ud)
{
    (void)ud;
    s_mouse_abs = !s_mouse_abs;
    update_hud(true);
    ui_shell_toast(s_mouse_abs ? "Mouse: Absolute" : "Mouse: Relative");
}

static void ctx_mouse_adj(int delta, char *out, size_t sz, void *ud)
{
    (void)delta; (void)ud;
    s_mouse_abs = !s_mouse_abs;
    snprintf(out, sz, "%s", s_mouse_abs ? "Absolute" : "Relative");
    update_hud(true);
}

static void reopen_ch9329_with_baud(uint32_t baud)
{
    s_kvm_baud = baud;
    if (ch9329_is_open()) {
        ch9329_stop();
    }
    if (hal_usb_serial_is_present()) {
        ch9329_start(s_kvm_baud);
    }
    update_hud(true);
}

static void ctx_baud_cycle(void *ud)
{
    (void)ud;
    size_t cnt = sizeof(s_kvm_bauds) / sizeof(s_kvm_bauds[0]);
    size_t cur = 0;
    for (size_t i = 0; i < cnt; i++) {
        if (s_kvm_bauds[i] == s_kvm_baud) { cur = i; break; }
    }
    uint32_t nxt = s_kvm_bauds[(cur + 1) % cnt];
    reopen_ch9329_with_baud(nxt);
    char msg[24];
    snprintf(msg, sizeof(msg), "Baud %lu", (unsigned long)nxt);
    ui_shell_toast(msg);
}

static void ctx_baud_adj(int delta, char *out, size_t sz, void *ud)
{
    (void)ud;
    size_t cnt = sizeof(s_kvm_bauds) / sizeof(s_kvm_bauds[0]);
    int cur = 0;
    for (size_t i = 0; i < cnt; i++) {
        if (s_kvm_bauds[i] == s_kvm_baud) { cur = (int)i; break; }
    }
    int nxt = (cur + (delta > 0 ? 1 : -1) + (int)cnt) % (int)cnt;
    reopen_ch9329_with_baud(s_kvm_bauds[nxt]);
    snprintf(out, sz, "%lu", (unsigned long)s_kvm_baud);
}

static void ctx_cad(void *ud)    { (void)ud; ch9329_send_key_tap(HAL_MOD_LCTRL | HAL_MOD_LALT, 0x4C); ui_shell_toast("Sent Ctrl+Alt+Del"); }
static void ctx_alttab(void *ud) { (void)ud; ch9329_send_key_tap(HAL_MOD_LALT, 0x2B); }
static void ctx_altf4(void *ud)  { (void)ud; ch9329_send_key_tap(HAL_MOD_LALT, 0x3D); }
static void ctx_win(void *ud)    { (void)ud; ch9329_send_key_tap(HAL_MOD_LGUI, 0x00); }
static void ctx_reset(void *ud)  { (void)ud; ch9329_release_all(); ch9329_reset(); ui_shell_toast("HID reset"); }

static void open_kvm_ctx(void)
{
    s_dpi_paused = true;
    /* Release all keys/buttons on target PC immediately so Alt never sticks */
    ch9329_release_all();

    if (s_seen_uvc_gen != hal_usb_uvc_generation()) {
        refresh_uvc_modes();
    }

    snprintf(s_ctx_mouse_r, sizeof(s_ctx_mouse_r), "%s", s_mouse_abs ? "Absolute" : "Relative");
    snprintf(s_ctx_baud_r,  sizeof(s_ctx_baud_r),  "%lu", (unsigned long)s_kvm_baud);

    g3k_ctx_item_t items[14];
    size_t n = 0;
    items[n++] = (g3k_ctx_item_t){ s_fullscreen ? "Exit Fullscreen" : "Fullscreen", "", ctx_fs, NULL, NULL };
    items[n++] = (g3k_ctx_item_t){ "Mouse Mode",        s_ctx_mouse_r, ctx_mouse_toggle, NULL, ctx_mouse_adj };
    items[n++] = (g3k_ctx_item_t){ "Baud Rate",         s_ctx_baud_r,  ctx_baud_cycle,   NULL, ctx_baud_adj };
    items[n++] = (g3k_ctx_item_t){ "Ctrl+Alt+Del",      "Send",        ctx_cad,          NULL, NULL };
    items[n++] = (g3k_ctx_item_t){ "Alt+Tab",           "Send",        ctx_alttab,       NULL, NULL };
    items[n++] = (g3k_ctx_item_t){ "Alt+F4",            "Send",        ctx_altf4,        NULL, NULL };
    items[n++] = (g3k_ctx_item_t){ "Win / Super",       "Send",        ctx_win,          NULL, NULL };
    items[n++] = (g3k_ctx_item_t){ "Capture Screenshot","DCIM",        ctx_capture,      NULL, NULL };
    items[n++] = (g3k_ctx_item_t){ "Reset HID",         "CH9329",      ctx_reset,        NULL, NULL };

    size_t max_res = (14 - n);
    if (s_mode_cnt < max_res) max_res = s_mode_cnt;
    for (size_t i = 0; i < max_res; i++) {
        if (s_modes[i].fps > 0) {
            snprintf(s_ctx_res_lbls[i], sizeof(s_ctx_res_lbls[i]), "%ux%u @ %ufps",
                     (unsigned)s_modes[i].width, (unsigned)s_modes[i].height, (unsigned)s_modes[i].fps);
        } else {
            snprintf(s_ctx_res_lbls[i], sizeof(s_ctx_res_lbls[i]), "%ux%u",
                     (unsigned)s_modes[i].width, (unsigned)s_modes[i].height);
        }
        items[n++] = (g3k_ctx_item_t){ s_ctx_res_lbls[i], (i == s_mode_idx) ? "*" : "",
                                       ctx_res, (void *)(uintptr_t)i, NULL };
    }
    ui_shell_open_ctx("KVM", items, n);
}

/* ==================== Periodic Poll Timer ==================== */
static void kvm_poll_cb(lv_timer_t *t)
{
    (void)t;
    uint32_t now_ms = lv_tick_get();

    /* 1. UVC hot-plug & auto-start */
    if (s_seen_uvc_gen != hal_usb_uvc_generation()) {
        refresh_uvc_modes();
        s_uvc_retry_ms = 0;
        update_hud(true);
    }
    if (hal_usb_uvc_is_present() && !hal_usb_uvc_is_streaming() &&
        (int32_t)(now_ms - s_uvc_retry_ms) >= 0) {
        start_uvc_hw_stream();
        update_hud(true);
    }

    /* 2. CH340/CH9329 serial HID hot-plug & auto-open */
    if (s_seen_ser_gen != hal_usb_serial_generation()) {
        s_seen_ser_gen = hal_usb_serial_generation();
        s_ser_retry_ms = 0;
        if (!hal_usb_serial_is_present() && ch9329_is_open()) {
            ch9329_stop();
        }
        update_hud(true);
    }
    if (hal_usb_serial_is_present() && !ch9329_is_open() &&
        (int32_t)(now_ms - s_ser_retry_ms) >= 0) {
        if (ch9329_start(s_kvm_baud) != ESP_OK) {
            s_ser_retry_ms = now_ms + 1500;
        }
        s_info_poll_ms = now_ms + 2500;
        update_hud(true);
    }
    if (ch9329_is_open() && (int32_t)(now_ms - s_info_poll_ms) >= 0) {
        s_info_poll_ms = now_ms + 3000;
        ch9329_request_info();
    }

    /* 3. Resume direct DPI blit once Alt+Z closes */
    if (s_dpi_paused && !ui_shell_is_ctx_open()) {
        lv_obj_invalidate(lv_screen_active());
        lv_refr_now(NULL);
        s_dpi_paused = false;
    }

    /* 4. Live signal state transition */
    bool live = s_worker_has_signal && hal_usb_uvc_is_streaming() && ((now_ms - s_last_frame_ms) <= 1500);
    if (live != s_has_signal) {
        s_dpi_paused = true;
        s_has_signal = live;
        if (!live) {
            s_worker_has_signal = false;
            s_fps = 0;
            s_frame_count = 0;
        }
        if (s_nosig_bg) {
            if (live) lv_obj_add_flag(s_nosig_bg, LV_OBJ_FLAG_HIDDEN);
            else      lv_obj_remove_flag(s_nosig_bg, LV_OBJ_FLAG_HIDDEN);
        }
        update_hud(true);
        lv_obj_invalidate(lv_screen_active());
        lv_refr_now(NULL);
        s_dpi_paused = ui_shell_is_ctx_open();
    } else if (!s_dpi_paused) {
        update_hud(false);
    }
}

static bool kvm_key_cb(uint32_t lv_key, uint8_t mod, uint8_t hid, void *ctx)
{
    (void)ctx;
    if (HAL_IS_MENU_KEY(lv_key, mod, hid)) {
        open_kvm_ctx();
        return true;
    }
    /* All other keys (including ESC) are consumed by raw HID passthrough or ignored here */
    return true;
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

void app_kvm_create(lv_obj_t *parent)
{
    if (!s_jpg_mtx) s_jpg_mtx = xSemaphoreCreateMutex();
    if (!s_uvc_sem) s_uvc_sem = xSemaphoreCreateBinary();

    s_dpi_fb = g3k_display_get_dpi_fb(&s_dpi_fb_sz);

    jpeg_decode_memory_alloc_cfg_t out_cfg = { .buffer_direction = JPEG_DEC_ALLOC_OUTPUT_BUFFER };
    jpeg_decode_memory_alloc_cfg_t in_cfg  = { .buffer_direction = JPEG_DEC_ALLOC_INPUT_BUFFER };
    if (!s_jpg_in)  s_jpg_in  = heap_caps_malloc(KVM_MAX_JPG_SZ, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_jpg_dma) s_jpg_dma = jpeg_alloc_decoder_mem(KVM_MAX_JPG_SZ, &in_cfg,  &s_jpg_dma_sz);
    if (!s_dec_buf) s_dec_buf = jpeg_alloc_decoder_mem(KVM_DEC_BUF_SZ, &out_cfg, &s_dec_buf_sz);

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
    s_jpg_in_len        = 0;
    s_has_signal        = false;
    s_worker_has_signal = false;
    s_fullscreen        = false;
    s_view_y            = G3K_STATUS_BAR_H;
    s_view_w            = G3K_SCREEN_W;
    s_view_h            = G3K_CONTENT_H;
    s_scale_up          = false;
    s_disp_lx           = 0;
    s_disp_ly           = G3K_STATUS_BAR_H;
    s_disp_dw           = G3K_SCREEN_W;
    s_disp_dh           = G3K_CONTENT_H;
    s_last_frame_ms     = 0;
    s_frame_count       = 0;
    s_fps               = 0;
    s_last_fps_ts       = lv_tick_get();
    s_last_hud_l[0]     = '\0';
    s_last_hud_r[0]     = '\0';
    s_uvc_retry_ms      = 0;
    s_ser_retry_ms      = 0;
    s_info_poll_ms      = lv_tick_get() + 2500;
    s_seen_ser_gen      = hal_usb_serial_generation();
    refresh_uvc_modes();

    const g3k_hint_t hints[] = {
        { "Alt+Z", "Menu" },
        { "Alt+Q", "Exit" },
    };
    ui_shell_set_hints(hints, sizeof(hints) / sizeof(hints[0]));

    s_vf = g3k_ui_pane(parent, lv_color_hex(0x050505));
    lv_obj_set_size(s_vf, LV_PCT(100), LV_PCT(100));
    lv_obj_remove_flag(s_vf, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_vf, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_vf, on_vf_touch_event, LV_EVENT_PRESSED,    NULL);
    lv_obj_add_event_cb(s_vf, on_vf_touch_event, LV_EVENT_PRESSING,   NULL);
    lv_obj_add_event_cb(s_vf, on_vf_touch_event, LV_EVENT_RELEASED,   NULL);
    lv_obj_add_event_cb(s_vf, on_vf_touch_event, LV_EVENT_PRESS_LOST, NULL);

    s_nosig_bg = lv_obj_create(s_vf);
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

    s_hud_left  = make_hud_badge(s_vf, LV_ALIGN_TOP_LEFT,   16, 14, "");
    s_hud_right = make_hud_badge(s_vf, LV_ALIGN_TOP_RIGHT, -16, 14, "");

    /* Start CH9329 HID bridge if serial adapter is already connected */
    if (hal_usb_serial_is_present()) {
        ch9329_start(s_kvm_baud);
    }
    update_hud(true);

    /* Start UVC hardware decode worker + stream */
    s_worker_run = true;
    xTaskCreatePinnedToCoreWithCaps(kvm_decode_worker, "g3k_kvm", 16384, NULL, 3, NULL, 1,
                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (hal_usb_uvc_is_present()) {
        start_uvc_hw_stream();
    }

    /* Register raw HID passthrough + app key handler */
    hal_input_set_raw_hid(kvm_raw_kbd_cb, kvm_raw_mouse_cb, NULL);
    ui_shell_set_app_key_cb(kvm_key_cb, NULL);
    s_tmr = lv_timer_create(kvm_poll_cb, 50, NULL);
    ESP_LOGI(TAG, "KVM ready (baud=%lu, mouse=%s)",
             (unsigned long)s_kvm_baud, s_mouse_abs ? "ABS" : "REL");
}

void app_kvm_destroy(void)
{
    hal_input_set_raw_hid(NULL, NULL, NULL);
    if (s_tmr) { lv_timer_delete(s_tmr); s_tmr = NULL; }
    s_dpi_paused = true;

    ch9329_stop();
    hal_usb_uvc_stop();

    s_worker_run = false;
    if (s_uvc_sem) xSemaphoreGive(s_uvc_sem);
    int wait = 0;
    while (s_worker_alive && wait++ < 80) vTaskDelay(pdMS_TO_TICKS(20));

    s_vf = s_nosig_bg = s_hud_left = s_hud_right = NULL;

    if (!s_worker_alive) {
        free(s_dec_buf); s_dec_buf = NULL;
        free(s_jpg_dma); s_jpg_dma = NULL;
        free(s_jpg_in);  s_jpg_in  = NULL;
    }

    s_jpg_in_len        = 0;
    s_has_signal        = false;
    s_worker_has_signal = false;
    s_fullscreen        = false;
    s_last_frame_ms     = 0;
    s_frame_count       = 0;
    s_fps               = 0;
    s_last_hud_l[0]     = '\0';
    s_last_hud_r[0]     = '\0';
}
