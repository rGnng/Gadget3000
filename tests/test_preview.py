"""Host checks for File Manager preview ownership. The worker runs on demand."""
from pathlib import Path
import subprocess
import tempfile

source = (Path(__file__).resolve().parents[1] / "main/apps/app_files.c").read_text()


def section(start, end):
    i = source.index(start)
    return source[i:source.index(end, i)]


program = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define FM_PATH_MAX 512
""" + section("typedef struct {\n    char path[FM_PATH_MAX]", "/* Modal state") + r"""
static bool locked, fail_start;
static int starts, decodes, renders, errors, finished;
static char visible[FM_PATH_MAX];
static int s_preview = 1;
static void *fm_alloc(size_t n) { return calloc(1,n); }
static void bsp_display_lock(int ms) { assert(!locked); locked = true; }
static void bsp_display_unlock(void) { assert(locked); locked = false; }
#define lv_obj_clean(obj) assert(locked && (obj))
#define make_preview_msg(obj,msg,col) do { if (strcmp(msg,"Loading image...")) errors++; } while(0)
#define pdPASS 1
#define xTaskCreatePinnedToCoreWithCaps(...) (starts++, !fail_start)
#define vTaskDeleteWithCaps(x) finished++

/* Model padded P4 RGB565 output and exercise the real dispatch and packing. */
enum { ESP_OK, JPEG_DOWN_SAMPLING_YUV444, JPEG_DOWN_SAMPLING_YUV422,
       JPEG_DOWN_SAMPLING_YUV420, JPEG_DEC_ALLOC_OUTPUT_BUFFER, JPEG_DECODE_OUT_FORMAT_RGB565,
       JPEG_DEC_RGB_ELEMENT_ORDER_BGR, JPEG_YUV_RGB_CONV_STD_BT601, JPEG_IMAGE_FORMAT_RGB565 };
enum { JPEG_IMAGE_SCALE_0, JPEG_IMAGE_SCALE_1_2, JPEG_IMAGE_SCALE_1_4 };
typedef int esp_err_t;
typedef void *jpeg_decoder_handle_t;
typedef struct { unsigned width, height, sample_method; } jpeg_decode_picture_info_t;
typedef struct { int buffer_direction; } jpeg_decode_memory_alloc_cfg_t;
typedef struct { int timeout_ms; } jpeg_decode_engine_cfg_t;
typedef struct { int output_format, rgb_order, conv_std; } jpeg_decode_cfg_t;
typedef struct { uint8_t *indata, *outbuf; unsigned indata_size, out_format, out_scale, outbuf_size; } esp_jpeg_image_cfg_t;
typedef struct { unsigned width, height, output_len; } esp_jpeg_image_output_t;
static jpeg_decode_picture_info_t pic;
static int engines, sw_calls;
static unsigned stride, rows;
static bool fail_hw;
#define jpeg_decoder_get_info(data, size, info) (*(info) = pic, ESP_OK)
#define jpeg_alloc_decoder_mem(size, cfg, cap) (*(cap) = (size), malloc(size))
#define jpeg_new_decoder_engine(cfg, engine) (++engines, *(engine) = &engines, ESP_OK)
#define jpeg_del_decoder_engine(engine) (--engines)
static int jpeg_decoder_process(void *engine, jpeg_decode_cfg_t *cfg, const uint8_t *jpg,
                                unsigned n, uint8_t *out, unsigned cap, unsigned *written) {
    assert(engine == &engines && engines == 1 && cap == stride * rows * 2 && !locked);
    assert(cfg->rgb_order == JPEG_DEC_RGB_ELEMENT_ORDER_BGR);
    if (fail_hw) return -1;
    *written = cap;
    for (unsigned i = 0; i < cap / 2; i++) ((uint16_t *)out)[i] = i;
    return ESP_OK;
}
static int esp_jpeg_get_image_info(esp_jpeg_image_cfg_t *cfg, esp_jpeg_image_output_t *info) {
    info->width = pic.width;
    info->height = pic.height;
    info->output_len = (pic.width >> cfg->out_scale) * (pic.height >> cfg->out_scale) * 2;
    return ESP_OK;
}
static int esp_jpeg_decode(esp_jpeg_image_cfg_t *cfg, esp_jpeg_image_output_t *info) {
    sw_calls++;
    info->width >>= cfg->out_scale;
    info->height >>= cfg->out_scale;
    return ESP_OK;
}
""" + section("static bool decode_jpeg_hw(", "static uint32_t png_be32(") + r"""
static void check_jpeg(unsigned w, unsigned h, unsigned sampling, unsigned padded_w, unsigned padded_h,
                       unsigned scale, bool dma, bool expect_sw) {
    pic = (jpeg_decode_picture_info_t){w, h, sampling};
    stride = padded_w;
    rows = padded_h;
    fm_image_job_t job = {0};
    sw_calls = 0;
    uint8_t jpg[8] = {0};
    assert(!decode_jpeg(&job, jpg, dma));
    assert(job.pixels && job.orig_w == w && job.orig_h == h && !engines);
    assert(job.width == w / scale && job.height == h / scale && sw_calls == expect_sw);
    if (!expect_sw) {
        for (unsigned y = 0; y < job.height; y++) {
            for (unsigned x = 0; x < job.width; x++) {
                unsigned i = (y * scale + scale / 2) * stride + x * scale + scale / 2;
                assert(((uint16_t *)job.pixels)[y * job.width + x] == (uint16_t)i);
            }
        }
    }
    free(job.pixels);
}
static void test_jpeg(void) {
    check_jpeg(17, 9, JPEG_DOWN_SAMPLING_YUV444, 24, 16, 1, true, false);
    check_jpeg(751, 33, JPEG_DOWN_SAMPLING_YUV422, 752, 40, 2, true, false);
    check_jpeg(1919, 1079, JPEG_DOWN_SAMPLING_YUV420, 1920, 1088, 4, true, false);
    check_jpeg(3000, 2000, JPEG_DOWN_SAMPLING_YUV420, 0, 0, 4, true, true);
    check_jpeg(320, 240, JPEG_DOWN_SAMPLING_YUV420, 0, 0, 1, false, true);
    fail_hw = true;
    check_jpeg(320, 240, JPEG_DOWN_SAMPLING_YUV420, 320, 240, 1, true, true);
    puts("Mock P4 JPEG padding, scaling, engine cleanup and software fallback passed");
}

static void cancel_image_preview(void);
static void request_image_preview(const char *path, size_t size, bool png);
static const char *decode_image(fm_image_job_t *job) {
    assert(!locked);
    decodes++;
    job->pixels = malloc(16);
    if (!strcmp(job->path, "first.jpg")) {
        /* Two selection changes while the first result is being computed. */
        bsp_display_lock(0);
        cancel_image_preview();
        request_image_preview("skipped.jpg", 20, false);
        cancel_image_preview();
        request_image_preview("last.png", 30, true);
        bsp_display_unlock();
    }
    if (!strcmp(job->path,"bad.jpg")) return "JPEG decode failed";
    return NULL;
}
static void show_image(fm_image_job_t *job) {
    assert(locked && job->pixels && job->png && job->size==30);
    strcpy(visible,job->path);
    renders++;
}
""" + section("static void cancel_image_preview(void)\n{", "static void render_file_preview(") + r"""
int main(void) {
    test_jpeg();
    request_image_preview("first.jpg",10,false);
    assert(starts==1 && !decodes);
    image_worker(s_active_image);
    assert(!s_active_image && !s_pending_image && !locked);
    assert(starts==1 && finished==1 && decodes==2 && renders==1 && !strcmp(visible,"last.png"));

    request_image_preview("old.png",30,true);
    cancel_image_preview();
    request_image_preview("queued.png",30,true);
    cancel_image_preview();  /* File Manager closes and reopens before the worker finishes. */
    assert(!s_pending_image);
    image_worker(s_active_image);
    assert(!s_active_image && renders==1 && decodes==3 && !errors);

    request_image_preview("bad.jpg",10,false);
    image_worker(s_active_image);
    assert(errors==1 && renders==1 && !s_active_image);
    fail_start = true;
    request_image_preview("fail.png",30,true);
    assert(errors==2 && !s_active_image && !s_pending_image && !locked);
    puts("Image preview replacement, teardown, decode and task failure checks passed");
}
"""
with tempfile.TemporaryDirectory() as folder:
    subprocess.run(["cc", "-std=gnu11", "-Werror=implicit-function-declaration",
                    "-x", "c", "-", "-o", "check"], input=program, cwd=folder, text=True, check=True)
    subprocess.run(["./check"], cwd=folder, check=True)
