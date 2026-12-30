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
