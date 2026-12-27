#include "hal/tusb_uvc_host.h"
#include "core/sys_state.h"

#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"

static const char *TAG = "tusb_uvc";

/* UVC Class/Subclass & Descriptor Constants (USB Video Class 1.0/1.1) */
#define UVC_CLASS_VIDEO             0x0E
#define UVC_SUBCLASS_CONTROL        0x01
#define UVC_SUBCLASS_STREAMING      0x02

#define UVC_DESC_CS_INTERFACE       0x24
#define UVC_VC_HEADER               0x01
#define UVC_VS_INPUT_HEADER         0x01
#define UVC_VS_FORMAT_MJPEG         0x06
#define UVC_VS_FRAME_MJPEG          0x07

#define UVC_REQ_SET_CUR             0x01
#define UVC_REQ_GET_CUR             0x81
#define UVC_VS_PROBE_CONTROL        0x0100
#define UVC_VS_COMMIT_CONTROL       0x0200

#define UVC_HDR_FID                 (1U << 0)
#define UVC_HDR_EOF                 (1U << 1)
#define UVC_HDR_ERR                 (1U << 6)

#define UVC_MAX_FRAMES              24
#define UVC_MAX_ALTS                16
#define UVC_FRAME_BUF_SZ            (256 * 1024)
#define UVC_BULK_XFER_SZ            4096

typedef struct {
    uint8_t  frame_idx;
    uint16_t width;
    uint16_t height;
    uint32_t default_interval;
    uint32_t best_interval; /* Best interval for <=30fps (100ns units) */
    uint8_t  best_fps;
} uvc_frame_entry_t;

typedef struct {
    uint8_t               alt_setting;
    tusb_desc_endpoint_t  ep_desc;
    uint16_t              mps;       /* Base max packet size (bits 10..0) */
    uint8_t               mult;      /* Additional transactions per uframe (bits 12..11) */
    bool                  is_bulk;
} uvc_alt_entry_t;

typedef struct __attribute__((packed)) {
    uint16_t bmHint;
    uint8_t  bFormatIndex;
    uint8_t  bFrameIndex;
    uint32_t dwFrameInterval;
    uint16_t wKeyFrameRate;
    uint16_t wPFrameRate;
    uint16_t wCompQuality;
    uint16_t wCompWindowSize;
    uint16_t wDelay;
    uint32_t dwMaxVideoFrameSize;
    uint32_t dwMaxPayloadTransferSize;
    /* UVC 1.1 extension (bytes 26..33) */
    uint32_t dwClockFrequency;
    uint8_t  bmFramingInfo;
    uint8_t  bPreferedVersion;
    uint8_t  bMinVersion;
    uint8_t  bMaxVersion;
} uvc_probe_commit_t;

typedef struct {
    bool                 present;
    bool                 streaming;
    bool                 ep_opened;
    uint8_t              daddr;
    uint8_t              vc_itf;
    uint8_t              vs_itf;
    uint8_t              last_itf;
    uint16_t             bcd_uvc;

    uint8_t              mjpeg_fmt_idx;
    uvc_frame_entry_t    frames[UVC_MAX_FRAMES];
    size_t               frame_cnt;

    uvc_alt_entry_t      alts[UVC_MAX_ALTS];
    size_t               alt_cnt;

    /* Filtered & sorted modes exposed to hal_usb_uvc_get_modes() */
    hal_usb_uvc_mode_t   modes[HAL_USB_UVC_MAX_MODES];
    size_t               mode_cnt;
    uint32_t             generation;

    /* Active stream state */
    uvc_alt_entry_t      cur_alt;
    uint16_t             cur_w;
    uint16_t             cur_h;
    uint16_t             xfer_len;
    hal_usb_uvc_frame_cb_t frame_cb;
    void                *frame_ctx;

    /* Frame reassembly */
    uint8_t             *frame_buf;
    size_t               frame_len;
    int8_t               cur_fid;
    bool                 frame_err;
    bool                 expect_hdr; /* Bulk payload header tracking */
} tusb_uvc_state_t;

static tusb_uvc_state_t s_uvc;

/* 64-byte cache-line aligned internal SRAM buffers for DWC2 Buffer DMA */
typedef struct {
    TUH_EPBUF_DEF(xfer, UVC_BULK_XFER_SZ);
    TUH_EPBUF_DEF(ctrl, 64);
} uvc_epbuf_t;

CFG_TUH_MEM_SECTION static uvc_epbuf_t s_uvc_epbuf;
#define s_uvc_xfer_buf (s_uvc_epbuf.xfer)
#define s_uvc_ctrl_buf (s_uvc_epbuf.ctrl)

/* Sync barrier for deferred start/stop operations on tuh_task */
static SemaphoreHandle_t s_defer_sem = NULL;
static volatile bool     s_defer_ok  = false;

static inline uint16_t rd_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t rd_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int cmp_uvc_mode_asc(const void *a, const void *b)
{
    const hal_usb_uvc_mode_t *ma = (const hal_usb_uvc_mode_t *)a;
    const hal_usb_uvc_mode_t *mb = (const hal_usb_uvc_mode_t *)b;
    uint32_t aa = (uint32_t)ma->width * ma->height;
    uint32_t ab = (uint32_t)mb->width * mb->height;
    if (aa != ab) return (aa < ab) ? -1 : 1;
    if (ma->width != mb->width) return (ma->width < mb->width) ? -1 : 1;
    return (int)mb->fps - (int)ma->fps;
}

static void uvc_update_periph_state(bool present)
{
    g3k_state_lock();
    g3k_state_get()->periph.uvc_count = present ? 1 : 0;
    g3k_state_update_periph_mask(&g3k_state_get()->periph);
    g3k_state_unlock();
}

static void uvc_build_mode_list(void)
{
    hal_usb_uvc_mode_t tmp[HAL_USB_UVC_MAX_MODES];
    size_t cnt = 0;

    /* Prefer MJPEG modes <= 1280x720; fall back to <= 1920x1080 if none */
    for (int pass = 0; pass < 2 && cnt == 0; pass++) {
        uint16_t max_w = (pass == 0) ? 1280 : 1920;
        uint16_t max_h = (pass == 0) ? 720  : 1080;
        for (size_t i = 0; i < s_uvc.frame_cnt; i++) {
            uint16_t w   = s_uvc.frames[i].width;
            uint16_t h   = s_uvc.frames[i].height;
            uint8_t  fps = s_uvc.frames[i].best_fps;
            if (w == 0 || h == 0 || w > max_w || h > max_h) continue;

            bool dup = false;
            for (size_t j = 0; j < cnt; j++) {
                if (tmp[j].width == w && tmp[j].height == h) {
                    if (fps > tmp[j].fps) tmp[j].fps = fps;
                    dup = true;
                    break;
                }
            }
            if (!dup && cnt < HAL_USB_UVC_MAX_MODES) {
                tmp[cnt].width  = w;
                tmp[cnt].height = h;
                tmp[cnt].fps    = fps;
                cnt++;
            }
        }
    }
    if (cnt > 1) qsort(tmp, cnt, sizeof(tmp[0]), cmp_uvc_mode_asc);

    g3k_state_lock();
    s_uvc.mode_cnt = cnt;
    if (cnt > 0) memcpy(s_uvc.modes, tmp, cnt * sizeof(tmp[0]));
    g3k_state_unlock();

    ESP_LOGI(TAG, "UVC MJPEG modes (%u discovered, %u alt settings, bcdUVC=0x%04X):",
             (unsigned)cnt, (unsigned)s_uvc.alt_cnt, (unsigned)s_uvc.bcd_uvc);
    for (size_t i = 0; i < cnt; i++) {
        ESP_LOGI(TAG, "  mode[%u]: %ux%u @ %ufps",
                 (unsigned)i, (unsigned)tmp[i].width, (unsigned)tmp[i].height, (unsigned)tmp[i].fps);
    }
    for (size_t i = 0; i < s_uvc.alt_cnt; i++) {
        ESP_LOGI(TAG, "  alt[%u]: alt=%u ep=0x%02X %s mps=%u mult=%u iv=%u",
                 (unsigned)i, (unsigned)s_uvc.alts[i].alt_setting,
                 (unsigned)s_uvc.alts[i].ep_desc.bEndpointAddress,
                 s_uvc.alts[i].is_bulk ? "BULK" : "ISO",
                 (unsigned)s_uvc.alts[i].mps,
                 (unsigned)s_uvc.alts[i].mult,
                 (unsigned)s_uvc.alts[i].ep_desc.bInterval);
    }
}

/* ==================== Frame Reassembly ==================== */
static void uvc_flush_frame(void)
{
    if (!s_uvc.frame_buf || s_uvc.frame_err) {
        s_uvc.frame_len = 0;
        return;
    }
    if (s_uvc.frame_len > 256 &&
        s_uvc.frame_buf[0] == 0xFF && s_uvc.frame_buf[1] == 0xD8) {
        hal_usb_uvc_frame_cb_t cb = s_uvc.frame_cb;
        if (cb) {
            cb(s_uvc.frame_buf, s_uvc.frame_len, s_uvc.cur_w, s_uvc.cur_h, s_uvc.frame_ctx);
        }
    }
    s_uvc.frame_len = 0;
}

static void uvc_process_packet(const uint8_t *pkt, uint32_t len)
{
    if (!pkt || len == 0 || !s_uvc.frame_buf) return;

    if (!s_uvc.cur_alt.is_bulk || s_uvc.expect_hdr) {
        if (len < 2) return;
        uint8_t hdr_len = pkt[0];
        uint8_t bm      = pkt[1];
        if (hdr_len < 2 || hdr_len > len || hdr_len > 32) {
            /* Invalid UVC header — drop packet */
            return;
        }
        int8_t fid = (int8_t)(bm & UVC_HDR_FID);

        if (bm & UVC_HDR_ERR) {
            s_uvc.frame_err = true;
            s_uvc.frame_len = 0;
            return;
        }

        if (s_uvc.cur_fid >= 0 && fid != s_uvc.cur_fid) {
            /* New frame started (FID toggled): flush previous frame if any */
            if (s_uvc.frame_len > 0) {
                uvc_flush_frame();
            }
            s_uvc.frame_err = false;
        }
        s_uvc.cur_fid = fid;

        uint32_t pay_len = len - hdr_len;
        if (!s_uvc.frame_err && pay_len > 0) {
            if (s_uvc.frame_len + pay_len <= UVC_FRAME_BUF_SZ) {
                memcpy(s_uvc.frame_buf + s_uvc.frame_len, pkt + hdr_len, pay_len);
                s_uvc.frame_len += pay_len;
            } else {
                s_uvc.frame_err = true;
                s_uvc.frame_len = 0;
            }
        }

        if (bm & UVC_HDR_EOF) {
            uvc_flush_frame();
            s_uvc.frame_err  = false;
            s_uvc.expect_hdr = true;
        } else if (s_uvc.cur_alt.is_bulk) {
            s_uvc.expect_hdr = (len < s_uvc.xfer_len);
        }
    } else {
        /* Bulk continuation packet (no UVC header) */
        if (!s_uvc.frame_err) {
            if (s_uvc.frame_len + len <= UVC_FRAME_BUF_SZ) {
                memcpy(s_uvc.frame_buf + s_uvc.frame_len, pkt, len);
                s_uvc.frame_len += len;
            } else {
                s_uvc.frame_err = true;
                s_uvc.frame_len = 0;
            }
        }
        if (len < s_uvc.xfer_len) {
            /* Short bulk packet ends payload */
            s_uvc.expect_hdr = true;
        }
    }
}

/* ==================== TinyUSB Class Driver Callbacks ==================== */
static bool uvch_init(void)
{
    memset(&s_uvc, 0, sizeof(s_uvc));
    s_uvc.cur_fid = -1;
    if (!s_defer_sem) {
        s_defer_sem = xSemaphoreCreateBinary();
    }
    return true;
}

static bool uvch_deinit(void)
{
    s_uvc.streaming = false;
    s_uvc.present   = false;
    return true;
}

static uint16_t uvch_open(uint8_t rhport, uint8_t dev_addr,
                          const tusb_desc_interface_t *itf_desc, uint16_t max_len)
{
    (void)rhport;
    if (!itf_desc || itf_desc->bInterfaceClass != UVC_CLASS_VIDEO ||
        itf_desc->bInterfaceSubClass != UVC_SUBCLASS_CONTROL) {
        return 0;
    }

    /* Support one active UVC device at a time */
    if (s_uvc.present && s_uvc.daddr != dev_addr) {
        ESP_LOGW(TAG, "Ignoring second UVC device (daddr=%u)", (unsigned)dev_addr);
        return 0;
    }

    uint32_t saved_gen = s_uvc.generation;
    uint8_t *saved_buf = s_uvc.frame_buf;
    memset(&s_uvc, 0, sizeof(s_uvc));
    s_uvc.generation = saved_gen;
    s_uvc.frame_buf  = saved_buf;
    s_uvc.cur_fid    = -1;
    s_uvc.daddr      = dev_addr;
    s_uvc.vc_itf     = itf_desc->bInterfaceNumber;
    s_uvc.vs_itf     = 0xFF;
    s_uvc.last_itf   = itf_desc->bInterfaceNumber;
    s_uvc.bcd_uvc    = 0x0100;

    const uint8_t *p_start = (const uint8_t *)itf_desc;
    const uint8_t *p_end   = p_start + max_len;
    const uint8_t *p       = p_start;

    bool in_vs        = false;
    bool in_mjpeg_fmt = false;
    uint8_t cur_alt   = 0;

    while (p < p_end) {
        uint8_t dlen  = p[0];
        uint8_t dtype = (p + 1 < p_end) ? p[1] : 0;
        if (dlen < 2 || p + dlen > p_end) break;

        if (dtype == TUSB_DESC_INTERFACE_ASSOCIATION) {
            /* Next IAD starts another function (e.g. Audio or CDC) */
            if (p != p_start) break;
        } else if (dtype == TUSB_DESC_INTERFACE) {
            const tusb_desc_interface_t *di = (const tusb_desc_interface_t *)p;
            if (di->bInterfaceClass != UVC_CLASS_VIDEO) {
                /* Reached a non-Video interface (e.g. UAC / HID / CDC) */
                break;
            }
            if (di->bInterfaceNumber > s_uvc.last_itf) {
                s_uvc.last_itf = di->bInterfaceNumber;
            }
            if (di->bInterfaceSubClass == UVC_SUBCLASS_STREAMING) {
                if (s_uvc.vs_itf == 0xFF) {
                    s_uvc.vs_itf = di->bInterfaceNumber;
                }
                in_vs   = (di->bInterfaceNumber == s_uvc.vs_itf);
                cur_alt = di->bAlternateSetting;
            } else {
                in_vs = false;
            }
        } else if (dtype == UVC_DESC_CS_INTERFACE && dlen >= 3) {
            uint8_t subtype = p[2];
            if (!in_vs) {
                if (subtype == UVC_VC_HEADER && dlen >= 5) {
                    s_uvc.bcd_uvc = rd_le16(&p[3]);
                }
            } else if (cur_alt == 0) {
                if (subtype == UVC_VS_FORMAT_MJPEG && dlen >= 6) {
                    s_uvc.mjpeg_fmt_idx = p[3];
                    in_mjpeg_fmt = true;
                } else if (subtype == UVC_VS_FRAME_MJPEG && in_mjpeg_fmt && dlen >= 26) {
                    if (s_uvc.frame_cnt < UVC_MAX_FRAMES) {
                        uvc_frame_entry_t *fe = &s_uvc.frames[s_uvc.frame_cnt];
                        fe->frame_idx        = p[3];
                        fe->width            = rd_le16(&p[5]);
                        fe->height           = rd_le16(&p[7]);
                        fe->default_interval = rd_le32(&p[21]);
                        uint8_t iv_type      = p[25];

                        uint32_t best_iv_le30 = 0;
                        uint32_t best_fps_le30 = 0;
                        uint32_t min_fps = 0, min_iv = 0;

                        if (iv_type > 0) {
                            for (uint8_t k = 0; k < iv_type && (size_t)(26 + (k + 1) * 4) <= dlen; k++) {
                                uint32_t iv = rd_le32(&p[26 + k * 4]);
                                if (iv == 0) continue;
                                uint32_t fps = (10000000U + iv / 2U) / iv;
                                if (fps == 0) fps = 1;
                                if (fps <= 30 && fps > best_fps_le30) {
                                    best_fps_le30 = fps;
                                    best_iv_le30  = iv;
                                }
                                if (min_fps == 0 || fps < min_fps) {
                                    min_fps = fps;
                                    min_iv  = iv;
                                }
                            }
                        } else if (dlen >= 38) {
                            uint32_t iv_min = rd_le32(&p[26]);
                            uint32_t iv_max = rd_le32(&p[30]);
                            if (iv_min > 0) {
                                uint32_t fmax = (10000000U + iv_min / 2U) / iv_min;
                                uint32_t fmin = iv_max ? (10000000U + iv_max / 2U) / iv_max : fmax;
                                if (fmax >= 30 && fmin <= 30) {
                                    best_fps_le30 = 30;
                                    best_iv_le30  = 333333U;
                                } else if (fmax < 30) {
                                    best_fps_le30 = fmax;
                                    best_iv_le30  = iv_min;
                                } else {
                                    min_fps = fmin;
                                    min_iv  = iv_max ? iv_max : iv_min;
                                }
                            }
                        }

                        if (best_fps_le30 > 0) {
                            fe->best_fps      = (uint8_t)(best_fps_le30 > 60 ? 60 : best_fps_le30);
                            fe->best_interval = best_iv_le30;
                        } else if (min_fps > 0) {
                            fe->best_fps      = (uint8_t)(min_fps > 60 ? 60 : min_fps);
                            fe->best_interval = min_iv;
                        } else if (fe->default_interval > 0) {
                            uint32_t dfps = (10000000U + fe->default_interval / 2U) / fe->default_interval;
                            fe->best_fps      = (uint8_t)(dfps > 60 ? 60 : dfps);
                            fe->best_interval = fe->default_interval;
                        } else {
                            fe->best_fps      = 30;
                            fe->best_interval = 333333U;
                        }
                        s_uvc.frame_cnt++;
                    }
                } else if (subtype == 0x04 || subtype == 0x10) {
                    /* VS_FORMAT_UNCOMPRESSED or VS_FORMAT_FRAME_BASED ends MJPEG group */
                    in_mjpeg_fmt = false;
                }
            }
        } else if (dtype == TUSB_DESC_ENDPOINT && in_vs && dlen >= sizeof(tusb_desc_endpoint_t)) {
            const tusb_desc_endpoint_t *ep = (const tusb_desc_endpoint_t *)p;
            uint8_t xfer = ep->bmAttributes.xfer;
            bool is_in   = (tu_edpt_dir(ep->bEndpointAddress) == TUSB_DIR_IN);
            if (is_in && (xfer == TUSB_XFER_ISOCHRONOUS || xfer == TUSB_XFER_BULK)) {
                if (s_uvc.alt_cnt < UVC_MAX_ALTS) {
                    uvc_alt_entry_t *ae = &s_uvc.alts[s_uvc.alt_cnt++];
                    ae->alt_setting = cur_alt;
                    ae->ep_desc     = *ep;
                    uint16_t raw_mps = ep->wMaxPacketSize;
                    ae->mps         = raw_mps & 0x07FFU;
                    ae->mult        = (uint8_t)((raw_mps >> 11) & 0x03U);
                    ae->is_bulk     = (xfer == TUSB_XFER_BULK);
                }
            }
        }

        p += dlen;
    }

    uint16_t consumed = (uint16_t)(p - p_start);
    ESP_LOGI(TAG, "uvch_open: daddr=%u VC=%u VS=%u last_itf=%u frames=%u alts=%u consumed=%u",
             (unsigned)dev_addr, (unsigned)s_uvc.vc_itf, (unsigned)s_uvc.vs_itf,
             (unsigned)s_uvc.last_itf, (unsigned)s_uvc.frame_cnt,
             (unsigned)s_uvc.alt_cnt, (unsigned)consumed);
    return consumed;
}

static bool uvch_set_config(uint8_t dev_addr, uint8_t itf_num)
{
    (void)itf_num;
    if (s_uvc.daddr == dev_addr && s_uvc.vs_itf != 0xFF && s_uvc.mjpeg_fmt_idx != 0) {
        uvc_build_mode_list();
        s_uvc.generation++;
        s_uvc.present = true;
        uvc_update_periph_state(true);
        ESP_LOGI(TAG, "UVC device ready (daddr=%u, modes=%u)",
                 (unsigned)dev_addr, (unsigned)s_uvc.mode_cnt);
    } else if (s_uvc.daddr == dev_addr) {
        ESP_LOGW(TAG, "UVC device daddr=%u has no MJPEG format", (unsigned)dev_addr);
    }
    usbh_driver_set_config_complete(dev_addr, s_uvc.last_itf);
    return true;
}

static bool uvch_xfer_cb(uint8_t dev_addr, uint8_t ep_addr, xfer_result_t result, uint32_t xferred_bytes)
{
    if (!s_uvc.streaming || s_uvc.daddr != dev_addr ||
        ep_addr != s_uvc.cur_alt.ep_desc.bEndpointAddress) {
        return true;
    }

    if (result == XFER_RESULT_ABORTED || result == XFER_RESULT_STALLED) {
        ESP_LOGW(TAG, "UVC xfer stopped (result=%d)", (int)result);
        return true;
    }

    if (result == XFER_RESULT_SUCCESS && xferred_bytes > 0) {
        uvc_process_packet(s_uvc_xfer_buf, xferred_bytes);
    } else if (result != XFER_RESULT_SUCCESS) {
        s_uvc.frame_err = true;
        s_uvc.frame_len = 0;
    }

    /* Immediately re-arm next ISO/Bulk IN transfer while streaming */
    if (s_uvc.streaming && s_uvc.ep_opened) {
        if (usbh_edpt_claim(s_uvc.daddr, ep_addr)) {
            if (!usbh_edpt_xfer(s_uvc.daddr, ep_addr, s_uvc_xfer_buf, s_uvc.xfer_len)) {
                usbh_edpt_release(s_uvc.daddr, ep_addr);
                ESP_LOGW(TAG, "uvc re-arm xfer failed");
            }
        }
    }
    return true;
}

static void uvch_close(uint8_t dev_addr)
{
    if (s_uvc.daddr != dev_addr) return;
    ESP_LOGI(TAG, "UVC disconnected (daddr=%u)", (unsigned)dev_addr);
    s_uvc.streaming = false;
    s_uvc.ep_opened = false;
    s_uvc.present   = false;
    s_uvc.daddr     = 0;
    s_uvc.frame_cb  = NULL;
    s_uvc.frame_len = 0;
    s_uvc.cur_fid   = -1;
    s_uvc.generation++;

    g3k_state_lock();
    s_uvc.mode_cnt = 0;
    g3k_state_unlock();
    uvc_update_periph_state(false);
}

static const usbh_class_driver_t s_uvc_driver = {
    .name       = "UVC",
    .init       = uvch_init,
    .deinit     = uvch_deinit,
    .open       = uvch_open,
    .set_config = uvch_set_config,
    .xfer_cb    = uvch_xfer_cb,
    .close      = uvch_close,
};

const usbh_class_driver_t *tusb_uvc_host_get_driver(void)
{
    return &s_uvc_driver;
}

/* ==================== Deferred Endpoint Start/Stop on tuh_task ==================== */
static void uvc_defer_open_and_arm(void *param)
{
    (void)param;
    s_defer_ok = false;
    if (s_uvc.present && s_uvc.daddr != 0) {
        if (tuh_edpt_open(s_uvc.daddr, &s_uvc.cur_alt.ep_desc)) {
            s_uvc.ep_opened  = true;
            s_uvc.streaming  = true;
            s_uvc.frame_len  = 0;
            s_uvc.cur_fid    = -1;
            s_uvc.frame_err  = false;
            s_uvc.expect_hdr = true;
            if (usbh_edpt_claim(s_uvc.daddr, s_uvc.cur_alt.ep_desc.bEndpointAddress) &&
                usbh_edpt_xfer(s_uvc.daddr, s_uvc.cur_alt.ep_desc.bEndpointAddress,
                               s_uvc_xfer_buf, s_uvc.xfer_len)) {
                s_defer_ok = true;
            } else {
                usbh_edpt_release(s_uvc.daddr, s_uvc.cur_alt.ep_desc.bEndpointAddress);
                s_uvc.streaming = false;
                tuh_edpt_close(s_uvc.daddr, s_uvc.cur_alt.ep_desc.bEndpointAddress);
                s_uvc.ep_opened = false;
            }
        }
    }
    if (s_defer_sem) xSemaphoreGive(s_defer_sem);
}

static void uvc_defer_close_ep(void *param)
{
    (void)param;
    s_uvc.streaming = false;
    if (s_uvc.ep_opened && s_uvc.daddr != 0) {
        tuh_edpt_close(s_uvc.daddr, s_uvc.cur_alt.ep_desc.bEndpointAddress);
        s_uvc.ep_opened = false;
    }
    s_defer_ok = true;
    if (s_defer_sem) xSemaphoreGive(s_defer_sem);
}

/* ==================== UVC Control Helpers (Probe / Commit) ==================== */
static xfer_result_t uvc_vs_ctrl_xfer(uint8_t daddr, uint8_t req, uint16_t wval,
                                      uint8_t vs_itf, uint8_t *buf, uint16_t len)
{
    tusb_control_request_t setup = {
        .bmRequestType_bit = {
            .recipient = TUSB_REQ_RCPT_INTERFACE,
            .type      = TUSB_REQ_TYPE_CLASS,
            .direction = (req == UVC_REQ_GET_CUR) ? TUSB_DIR_IN : TUSB_DIR_OUT,
        },
        .bRequest = req,
        .wValue   = wval,
        .wIndex   = vs_itf,
        .wLength  = len,
    };
    xfer_result_t res = XFER_RESULT_INVALID;
    tuh_xfer_t xfer = {
        .daddr       = daddr,
        .ep_addr     = 0,
        .setup       = &setup,
        .buffer      = buf,
        .complete_cb = NULL,
        .user_data   = (uintptr_t)&res,
    };
    if (!tuh_control_xfer(&xfer)) return XFER_RESULT_FAILED;
    return res;
}

/* ==================== Public API ==================== */
bool tusb_uvc_is_present(void)   { return s_uvc.present; }
bool tusb_uvc_is_streaming(void) { return s_uvc.streaming; }
uint32_t tusb_uvc_generation(void) { return s_uvc.generation; }

size_t tusb_uvc_get_modes(hal_usb_uvc_mode_t *out, size_t max_count)
{
    g3k_state_lock();
    size_t n = s_uvc.mode_cnt < max_count ? s_uvc.mode_cnt : max_count;
    if (out && n > 0) memcpy(out, s_uvc.modes, n * sizeof(hal_usb_uvc_mode_t));
    g3k_state_unlock();
    return n;
}

esp_err_t tusb_uvc_start(uint16_t width, uint16_t height, uint8_t fps,
                         hal_usb_uvc_frame_cb_t cb, void *ctx)
{
    if (!s_uvc.present || s_uvc.daddr == 0 || s_uvc.alt_cnt == 0) {
        return ESP_ERR_NOT_FOUND;
    }
    if (s_uvc.streaming) {
        tusb_uvc_stop();
    }

    /* Allocate 256 KB MJPEG assembly buffer in PSRAM once */
    if (!s_uvc.frame_buf) {
        s_uvc.frame_buf = heap_caps_malloc(UVC_FRAME_BUF_SZ, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_uvc.frame_buf) return ESP_ERR_NO_MEM;
    }

    /* Find matching MJPEG frame entry */
    const uvc_frame_entry_t *fe = NULL;
    for (size_t i = 0; i < s_uvc.frame_cnt; i++) {
        if (s_uvc.frames[i].width == width && s_uvc.frames[i].height == height) {
            fe = &s_uvc.frames[i];
            break;
        }
    }
    if (!fe && s_uvc.frame_cnt > 0) {
        fe = &s_uvc.frames[0];
    }
    if (!fe) return ESP_ERR_NOT_SUPPORTED;

    uint32_t want_iv = (fps > 0) ? (10000000U / (uint32_t)fps) : fe->best_interval;
    if (want_iv == 0) want_iv = 333333U;

    uint16_t ctrl_len = (s_uvc.bcd_uvc >= 0x0110) ? 34 : 26;
    uvc_probe_commit_t *pc = (uvc_probe_commit_t *)s_uvc_ctrl_buf;
    memset(s_uvc_ctrl_buf, 0, sizeof(s_uvc_ctrl_buf));
    pc->bmHint          = 1; /* dwFrameInterval */
    pc->bFormatIndex    = s_uvc.mjpeg_fmt_idx;
    pc->bFrameIndex     = fe->frame_idx;
    pc->dwFrameInterval = want_iv;

    /* Probe SET_CUR (fallback to 26B if 34B stalls on UVC 1.0 devices) */
    xfer_result_t res = uvc_vs_ctrl_xfer(s_uvc.daddr, UVC_REQ_SET_CUR,
                                         UVC_VS_PROBE_CONTROL, s_uvc.vs_itf,
                                         s_uvc_ctrl_buf, ctrl_len);
    if (res != XFER_RESULT_SUCCESS && ctrl_len == 34) {
        ctrl_len = 26;
        res = uvc_vs_ctrl_xfer(s_uvc.daddr, UVC_REQ_SET_CUR,
                               UVC_VS_PROBE_CONTROL, s_uvc.vs_itf,
                               s_uvc_ctrl_buf, ctrl_len);
    }
    if (res != XFER_RESULT_SUCCESS) {
        ESP_LOGW(TAG, "UVC PROBE SET_CUR failed (res=%d)", (int)res);
        return ESP_FAIL;
    }

    /* Probe GET_CUR */
    memset(s_uvc_ctrl_buf, 0, sizeof(s_uvc_ctrl_buf));
    res = uvc_vs_ctrl_xfer(s_uvc.daddr, UVC_REQ_GET_CUR,
                           UVC_VS_PROBE_CONTROL, s_uvc.vs_itf,
                           s_uvc_ctrl_buf, ctrl_len);
    if (res != XFER_RESULT_SUCCESS) {
        ESP_LOGW(TAG, "UVC PROBE GET_CUR failed (res=%d)", (int)res);
        return ESP_FAIL;
    }

    uint32_t max_payload = pc->dwMaxPayloadTransferSize;
    uint32_t max_frame   = pc->dwMaxVideoFrameSize;
    ESP_LOGI(TAG, "UVC Probe OK: fmt=%u frame=%u (%ux%u) iv=%lu maxFrame=%lu maxPayload=%lu",
             (unsigned)pc->bFormatIndex, (unsigned)pc->bFrameIndex,
             (unsigned)fe->width, (unsigned)fe->height,
             (unsigned long)pc->dwFrameInterval,
             (unsigned long)max_frame, (unsigned long)max_payload);

    /* Commit SET_CUR */
    res = uvc_vs_ctrl_xfer(s_uvc.daddr, UVC_REQ_SET_CUR,
                           UVC_VS_COMMIT_CONTROL, s_uvc.vs_itf,
                           s_uvc_ctrl_buf, ctrl_len);
    if (res != XFER_RESULT_SUCCESS) {
        ESP_LOGW(TAG, "UVC COMMIT SET_CUR failed (res=%d)", (int)res);
        return ESP_FAIL;
    }

    /* Choose best streaming endpoint/alternate setting:
     * 1) Bulk IN if present (full speed & HS bulk, zero microframe overhead)
     * 2) Isochronous IN with single transaction per microframe (mult == 0, mps <= 1024),
     *    because TinyUSB DWC2 sets HCCHAR.EC_MC = 1 (single tx/uframe). */
    const uvc_alt_entry_t *chosen = NULL;
    for (size_t i = 0; i < s_uvc.alt_cnt; i++) {
        if (s_uvc.alts[i].is_bulk) {
            chosen = &s_uvc.alts[i];
            break;
        }
    }
    if (!chosen) {
        /* First try smallest single-tx ISO alt with mps >= max_payload */
        for (size_t i = 0; i < s_uvc.alt_cnt; i++) {
            const uvc_alt_entry_t *a = &s_uvc.alts[i];
            if (a->is_bulk || a->mult != 0 || a->mps == 0 || a->mps > 1024) continue;
            if (max_payload > 0 && a->mps >= max_payload) {
                if (!chosen || a->mps < chosen->mps) chosen = a;
            }
        }
        /* Otherwise pick the largest single-tx ISO alt (e.g. 1x1024 = 8 MB/s) */
        if (!chosen) {
            for (size_t i = 0; i < s_uvc.alt_cnt; i++) {
                const uvc_alt_entry_t *a = &s_uvc.alts[i];
                if (a->is_bulk || a->mult != 0 || a->mps == 0 || a->mps > 1024) continue;
                if (!chosen || a->mps > chosen->mps) chosen = a;
            }
        }
        /* Last resort: pick smallest mult>0 alt and clamp transfer to base mps */
        if (!chosen) {
            for (size_t i = 0; i < s_uvc.alt_cnt; i++) {
                const uvc_alt_entry_t *a = &s_uvc.alts[i];
                if (a->mps > 0 && a->mps <= 1024) {
                    if (!chosen || a->mps < chosen->mps) chosen = a;
                }
            }
        }
    }
    if (!chosen) {
        ESP_LOGE(TAG, "No compatible UVC streaming endpoint found");
        return ESP_ERR_NOT_SUPPORTED;
    }

    /* Select alternate setting (if Isochronous) */
    if (!chosen->is_bulk) {
        xfer_result_t sres = XFER_RESULT_INVALID;
        if (!tuh_interface_set(s_uvc.daddr, s_uvc.vs_itf, chosen->alt_setting,
                               NULL, (uintptr_t)&sres) || sres != XFER_RESULT_SUCCESS) {
            ESP_LOGW(TAG, "SET_INTERFACE(itf=%u alt=%u) failed (res=%d)",
                     (unsigned)s_uvc.vs_itf, (unsigned)chosen->alt_setting, (int)sres);
            return ESP_FAIL;
        }
    }

    s_uvc.cur_alt   = *chosen;
    /* Ensure wMaxPacketSize bits 12..11 are 0 for single-tx DWC2 open */
    s_uvc.cur_alt.ep_desc.wMaxPacketSize = chosen->mps;
    s_uvc.cur_w     = fe->width;
    s_uvc.cur_h     = fe->height;
    s_uvc.frame_cb  = cb;
    s_uvc.frame_ctx = ctx;
    s_uvc.xfer_len  = chosen->is_bulk ? UVC_BULK_XFER_SZ : chosen->mps;

    /* Open endpoint and arm initial transfer on tuh_task */
    xSemaphoreTake(s_defer_sem, 0);
    usbh_defer_func(uvc_defer_open_and_arm, NULL, false);
    if (xSemaphoreTake(s_defer_sem, pdMS_TO_TICKS(1500)) != pdTRUE || !s_defer_ok) {
        ESP_LOGE(TAG, "UVC endpoint open/arm failed");
        if (!chosen->is_bulk && s_uvc.present) {
            xfer_result_t sres = XFER_RESULT_INVALID;
            tuh_interface_set(s_uvc.daddr, s_uvc.vs_itf, 0, NULL, (uintptr_t)&sres);
        }
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "UVC streaming %ux%u via alt=%u ep=0x%02X (%s mps=%u xfer=%u)",
             (unsigned)fe->width, (unsigned)fe->height,
             (unsigned)chosen->alt_setting,
             (unsigned)chosen->ep_desc.bEndpointAddress,
             chosen->is_bulk ? "BULK" : "ISO",
             (unsigned)chosen->mps, (unsigned)s_uvc.xfer_len);
    return ESP_OK;
}

void tusb_uvc_stop(void)
{
    s_uvc.frame_cb = NULL;
    if (s_uvc.ep_opened || s_uvc.streaming) {
        xSemaphoreTake(s_defer_sem, 0);
        usbh_defer_func(uvc_defer_close_ep, NULL, false);
        xSemaphoreTake(s_defer_sem, pdMS_TO_TICKS(1000));
    }
    if (s_uvc.present && s_uvc.daddr != 0 && !s_uvc.cur_alt.is_bulk) {
        xfer_result_t sres = XFER_RESULT_INVALID;
        tuh_interface_set(s_uvc.daddr, s_uvc.vs_itf, 0, NULL, (uintptr_t)&sres);
    }
    s_uvc.frame_len = 0;
    s_uvc.cur_fid   = -1;
}
