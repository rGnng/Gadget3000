#include "apps/app_elf.h"
#include "core/g3k_elf_sdk.h"
#include "core/httpd_cfg.h"
#include "core/nc_push.h"
#include "core/fonts.h"
#include "core/theme.h"
#include "core/sys_state.h"
#include "hal/hal_audio.h"
#include "hal/hal_input.h"
#include "hal/hal_power.h"
#include "hal/hal_usb.h"
#include "hal/hal_sdcard.h"
#include "ui/ui_shell.h"
#include "ui/ui_elf_config.h"
#include "app_config.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "bsp/esp-bsp.h"
#include "esp_cache.h"
#include "esp_elf.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"

static const char *TAG = "app_elf";

/* ==================== HOST SYMBOL EXPORTS FOR ELF APPS ==================== */
/* Compiler-rt / libgcc soft-float & 64-bit integer helpers (RISC-V ilp32f) */
extern double   __adddf3(double, double);
extern double   __subdf3(double, double);
extern double   __muldf3(double, double);
extern double   __divdf3(double, double);
extern int      __fixdfsi(double);
extern double   __floatsidf(int);
extern double   __extendsfdf2(float);
extern float    __truncdfsf2(double);
extern int      __eqdf2(double, double);
extern int      __nedf2(double, double);
extern int      __ledf2(double, double);
extern int      __gedf2(double, double);
extern int64_t  __divdi3(int64_t, int64_t);
extern int64_t  __moddi3(int64_t, int64_t);
extern uint64_t __udivdi3(uint64_t, uint64_t);
extern uint64_t __umoddi3(uint64_t, uint64_t);
extern double   __floatdidf(int64_t);
extern double   __floatundidf(uint64_t);
extern float    __floatdisf(int64_t);
extern float    __floatundisf(uint64_t);
extern int64_t  __fixdfdi(double);
extern uint64_t __fixunsdfdi(double);
extern int64_t  __fixsfdi(float);
extern uint64_t __fixunssfdi(float);

extern int      __clzsi2(int);
extern int      __ctzsi2(int);
extern void     __assert_func(const char *, int, const char *, const char *);
extern const struct esp_elfsym *g3k_elf_get_cxx_syms(void);
extern const struct esp_elfsym *g3k_elf_get_lvgl_syms(void);

/* Per-ELF isolated atexit() queue so unloaded ELF destructors never leak into host */
#define ELF_MAX_ATEXIT 64
static void (*s_elf_atexit_fns[ELF_MAX_ATEXIT])(void);
static int   s_elf_atexit_cnt = 0;

static int elf_atexit_shim(void (*fn)(void))
{
    if (!fn || s_elf_atexit_cnt >= ELF_MAX_ATEXIT) return -1;
    s_elf_atexit_fns[s_elf_atexit_cnt++] = fn;
    return 0;
}

static void elf_atexit_run_all(void)
{
    while (s_elf_atexit_cnt > 0) {
        void (*fn)(void) = s_elf_atexit_fns[--s_elf_atexit_cnt];
        if (fn) fn();
    }
}

#undef feof
#undef ferror
#undef fgetc
#undef toupper
#undef tolower
#undef isspace
#undef isdigit
#undef isalpha
#undef isalnum

static const struct esp_elfsym g_g3k_elf_syms[] = {
    /* Gadget3000 Host API entry */
    ESP_ELFSYM_EXPORT(g3k_elf_get_api),

    /* File I/O & POSIX */
    ESP_ELFSYM_EXPORT(fopen),
    ESP_ELFSYM_EXPORT(fread),
    ESP_ELFSYM_EXPORT(fwrite),
    ESP_ELFSYM_EXPORT(fclose),
    ESP_ELFSYM_EXPORT(fseek),
    ESP_ELFSYM_EXPORT(ftell),
    ESP_ELFSYM_EXPORT(rewind),
    ESP_ELFSYM_EXPORT(feof),
    ESP_ELFSYM_EXPORT(ferror),
    ESP_ELFSYM_EXPORT(fgetc),
    ESP_ELFSYM_EXPORT(ungetc),
    ESP_ELFSYM_EXPORT(fflush),
    ESP_ELFSYM_EXPORT(fsync),
    ESP_ELFSYM_EXPORT(fileno),
    ESP_ELFSYM_EXPORT(rename),
    ESP_ELFSYM_EXPORT(unlink),
    ESP_ELFSYM_EXPORT(access),
    ESP_ELFSYM_EXPORT(mkdir),
    ESP_ELFSYM_EXPORT(stat),
    ESP_ELFSYM_EXPORT(opendir),
    ESP_ELFSYM_EXPORT(readdir),
    ESP_ELFSYM_EXPORT(closedir),

    /* Formatting & string / memory */
    ESP_ELFSYM_EXPORT(snprintf),
    ESP_ELFSYM_EXPORT(vsnprintf),
    ESP_ELFSYM_EXPORT(sprintf),
    ESP_ELFSYM_EXPORT(vsprintf),
    ESP_ELFSYM_EXPORT(sscanf),
    ESP_ELFSYM_EXPORT(memmove),
    ESP_ELFSYM_EXPORT(memcmp),
    ESP_ELFSYM_EXPORT(memchr),
    ESP_ELFSYM_EXPORT(strncpy),
    ESP_ELFSYM_EXPORT(strcpy),
    ESP_ELFSYM_EXPORT(strcat),
    ESP_ELFSYM_EXPORT(strncmp),
    ESP_ELFSYM_EXPORT(strcasecmp),
    ESP_ELFSYM_EXPORT(strncasecmp),
    ESP_ELFSYM_EXPORT(strstr),
    ESP_ELFSYM_EXPORT(qsort),
    ESP_ELFSYM_EXPORT(abs),
    ESP_ELFSYM_EXPORT(atoi),
    ESP_ELFSYM_EXPORT(strtoul),
    ESP_ELFSYM_EXPORT(toupper),
    ESP_ELFSYM_EXPORT(tolower),
    ESP_ELFSYM_EXPORT(isspace),
    ESP_ELFSYM_EXPORT(isdigit),
    ESP_ELFSYM_EXPORT(isalpha),
    ESP_ELFSYM_EXPORT(isalnum),
    ESP_ELFSYM_EXPORT(abort),
    ESP_ELFSYM_EXPORT(__assert_func),
    { "atexit", (void *)&elf_atexit_shim },

    /* Math (float & double) */
    ESP_ELFSYM_EXPORT(sinf),
    ESP_ELFSYM_EXPORT(cosf),
    ESP_ELFSYM_EXPORT(tanf),
    ESP_ELFSYM_EXPORT(sqrtf),
    ESP_ELFSYM_EXPORT(floorf),
    ESP_ELFSYM_EXPORT(ceilf),
    ESP_ELFSYM_EXPORT(fmodf),
    ESP_ELFSYM_EXPORT(powf),
    ESP_ELFSYM_EXPORT(roundf),
    ESP_ELFSYM_EXPORT(fabsf),
    ESP_ELFSYM_EXPORT(atan2f),
    ESP_ELFSYM_EXPORT(expf),
    ESP_ELFSYM_EXPORT(logf),
    ESP_ELFSYM_EXPORT(ldexpf),
    ESP_ELFSYM_EXPORT(sin),
    ESP_ELFSYM_EXPORT(cos),
    ESP_ELFSYM_EXPORT(sqrt),
    ESP_ELFSYM_EXPORT(pow),
    ESP_ELFSYM_EXPORT(floor),
    ESP_ELFSYM_EXPORT(ceil),
    ESP_ELFSYM_EXPORT(fmod),
    ESP_ELFSYM_EXPORT(atan2),
    ESP_ELFSYM_EXPORT(exp),
    ESP_ELFSYM_EXPORT(log),
    ESP_ELFSYM_EXPORT(ldexp),
    ESP_ELFSYM_EXPORT(frexp),
    ESP_ELFSYM_EXPORT(modf),

    /* FreeRTOS & ESP-IDF core */
    ESP_ELFSYM_EXPORT(vTaskDelay),
    { "xTaskCreatePinnedToCore", (void *)&g3k_elf_wrap_xTaskCreatePinnedToCore },
    { "vTaskDelete", (void *)&g3k_elf_wrap_vTaskDelete },
    ESP_ELFSYM_EXPORT(xTaskGetCurrentTaskHandle),
    ESP_ELFSYM_EXPORT(xTaskGenericNotify),
    ESP_ELFSYM_EXPORT(ulTaskGenericNotifyTake),
    ESP_ELFSYM_EXPORT(xQueueGenericCreate),
    ESP_ELFSYM_EXPORT(xQueueCreateMutex),
    ESP_ELFSYM_EXPORT(xQueueSemaphoreTake),
    ESP_ELFSYM_EXPORT(xQueueGenericSend),
    ESP_ELFSYM_EXPORT(vQueueDelete),
    ESP_ELFSYM_EXPORT(esp_timer_get_time),
    ESP_ELFSYM_EXPORT(esp_log_write),
    ESP_ELFSYM_EXPORT(esp_cache_msync),
    ESP_ELFSYM_EXPORT(heap_caps_malloc),
    ESP_ELFSYM_EXPORT(heap_caps_calloc),
    ESP_ELFSYM_EXPORT(heap_caps_aligned_alloc),
    ESP_ELFSYM_EXPORT(heap_caps_free),

    /* RISC-V soft-float & 64-bit math helpers */
    ESP_ELFSYM_EXPORT(__adddf3),
    ESP_ELFSYM_EXPORT(__subdf3),
    ESP_ELFSYM_EXPORT(__muldf3),
    ESP_ELFSYM_EXPORT(__divdf3),
    ESP_ELFSYM_EXPORT(__fixdfsi),
    ESP_ELFSYM_EXPORT(__floatsidf),
    ESP_ELFSYM_EXPORT(__extendsfdf2),
    ESP_ELFSYM_EXPORT(__truncdfsf2),
    ESP_ELFSYM_EXPORT(__eqdf2),
    ESP_ELFSYM_EXPORT(__nedf2),
    ESP_ELFSYM_EXPORT(__ledf2),
    ESP_ELFSYM_EXPORT(__gedf2),
    ESP_ELFSYM_EXPORT(__divdi3),
    ESP_ELFSYM_EXPORT(__moddi3),
    ESP_ELFSYM_EXPORT(__udivdi3),
    ESP_ELFSYM_EXPORT(__umoddi3),
    ESP_ELFSYM_EXPORT(__floatdidf),
    ESP_ELFSYM_EXPORT(__floatundidf),
    ESP_ELFSYM_EXPORT(__floatdisf),
    ESP_ELFSYM_EXPORT(__floatundisf),
    ESP_ELFSYM_EXPORT(__fixdfdi),
    ESP_ELFSYM_EXPORT(__fixunsdfdi),
    ESP_ELFSYM_EXPORT(__fixsfdi),
    ESP_ELFSYM_EXPORT(__fixunssfdi),
    ESP_ELFSYM_EXPORT(__clzsi2),
    ESP_ELFSYM_EXPORT(__ctzsi2),

    ESP_ELFSYM_END
};

static bool s_syms_registered = false;

/* ==================== RUNTIME HOST STATE ==================== */
static lv_obj_t         *s_status_lbl    = NULL;
static TaskHandle_t      s_elf_task      = NULL;
/* Only the shell acknowledges completion and releases this launch slot. */
static uint32_t s_launch_id;
static uint32_t s_completed_id;
static bool     s_exit_normal;
static SemaphoreHandle_t s_paused_sem    = NULL;
static SemaphoreHandle_t s_resume_sem    = NULL;
static volatile bool     s_exit_req      = false;
static volatile bool     s_lvgl_paused   = false;
static volatile bool     s_lvgl_hosted   = false;
static lv_obj_t         *s_host_screen   = NULL;
static lv_obj_t         *s_elf_screen    = NULL;
static volatile bool     s_pause_req     = false;
static volatile bool     s_app_paused    = false;
static bool              s_in_sys_menu   = false;
static bool              s_active        = false;
static uint16_t         *s_freeze_buf    = NULL;
static lv_image_dsc_t    s_freeze_dsc;
static lv_obj_t         *s_freeze_img    = NULL;
static g3k_elf_pcm_cb_t  s_saved_pcm_cb  = NULL;
static void             *s_saved_pcm_ctx = NULL;
static char              s_elf_path[256];
static char              s_elf_disp_name[48];

/* ==================== ELF RESOURCE TRACKER (#41) ==================== */
#define ELF_MAX_TIMERS     48
#define ELF_MAX_ANIMS      32
#define ELF_MAX_DISP_CBS   16
#define ELF_MAX_INDEV_CBS  16
#define ELF_MAX_TOP_OBJS   16
#define ELF_MAX_TASKS      24

typedef struct {
    void               *var;
    lv_anim_exec_xcb_t  exec_cb;
} elf_anim_rec_t;

typedef struct {
    lv_display_t  *disp;
    lv_event_cb_t  cb;
    void          *ud;
} elf_disp_cb_rec_t;

typedef struct {
    lv_indev_t    *indev;
    lv_event_cb_t  cb;
    void          *ud;
} elf_indev_cb_rec_t;

typedef struct {
    TaskHandle_t handle;
    bool         with_caps;
} elf_task_rec_t;

typedef struct {
    lv_async_cb_t cb;
    void         *user_data;
    uint32_t      gen;
} elf_async_wrap_t;

static SemaphoreHandle_t  s_res_mtx = NULL;
static volatile uint32_t  s_elf_gen = 1;
static lv_timer_t        *s_elf_timers[ELF_MAX_TIMERS];
static int                s_elf_timer_cnt = 0;
static elf_anim_rec_t     s_elf_anims[ELF_MAX_ANIMS];
static int                s_elf_anim_cnt = 0;
static elf_disp_cb_rec_t  s_elf_disp_cbs[ELF_MAX_DISP_CBS];
static int                s_elf_disp_cb_cnt = 0;
static elf_indev_cb_rec_t s_elf_indev_cbs[ELF_MAX_INDEV_CBS];
static int                s_elf_indev_cb_cnt = 0;
static lv_obj_t          *s_elf_top_objs[ELF_MAX_TOP_OBJS];
static int                s_elf_top_obj_cnt = 0;
static elf_task_rec_t     s_elf_tasks[ELF_MAX_TASKS];
static int                s_elf_task_cnt = 0;

static void elf_res_ensure_mtx(void)
{
    if (!s_res_mtx) s_res_mtx = xSemaphoreCreateMutex();
}

static void elf_res_reset(void)
{
    elf_res_ensure_mtx();
    if (s_res_mtx) xSemaphoreTake(s_res_mtx, portMAX_DELAY);
    s_elf_gen++;
    s_elf_timer_cnt    = 0;
    s_elf_anim_cnt     = 0;
    s_elf_disp_cb_cnt  = 0;
    s_elf_indev_cb_cnt = 0;
    s_elf_top_obj_cnt  = 0;
    s_elf_task_cnt     = 0;
    if (s_res_mtx) xSemaphoreGive(s_res_mtx);
}

lv_timer_t *g3k_elf_wrap_lv_timer_create(lv_timer_cb_t timer_xcb, uint32_t period, void *user_data)
{
    if (!s_res_mtx) return NULL;
    xSemaphoreTake(s_res_mtx, portMAX_DELAY);
    lv_timer_t *t = NULL;
    if (s_elf_timer_cnt < ELF_MAX_TIMERS) {
        t = lv_timer_create(timer_xcb, period, user_data);
        if (t) s_elf_timers[s_elf_timer_cnt++] = t;
    }
    xSemaphoreGive(s_res_mtx);
    return t;
}

void g3k_elf_wrap_lv_timer_delete(lv_timer_t *timer)
{
    if (timer) {
        elf_res_ensure_mtx();
        if (s_res_mtx) xSemaphoreTake(s_res_mtx, portMAX_DELAY);
        for (int i = 0; i < s_elf_timer_cnt; i++) {
            if (s_elf_timers[i] == timer) {
                s_elf_timers[i] = s_elf_timers[--s_elf_timer_cnt];
                break;
            }
        }
        if (s_res_mtx) xSemaphoreGive(s_res_mtx);
    }
    lv_timer_delete(timer);
}

static void elf_lv_async_trampoline(void *arg)
{
    elf_async_wrap_t *w = (elf_async_wrap_t *)arg;
    if (!w) return;
    lv_async_cb_t cb = w->cb;
    void         *ud = w->user_data;
    uint32_t     gen = w->gen;
    free(w);
    if (gen == s_elf_gen && cb) {
        cb(ud);
    }
}

lv_result_t g3k_elf_wrap_lv_async_call(lv_async_cb_t async_xcb, void *user_data)
{
    if (!async_xcb) return LV_RESULT_INVALID;
    elf_async_wrap_t *w = (elf_async_wrap_t *)malloc(sizeof(elf_async_wrap_t));
    if (!w) return LV_RESULT_INVALID;
    w->cb        = async_xcb;
    w->user_data = user_data;
    w->gen       = s_elf_gen;
    lv_result_t r = lv_async_call(elf_lv_async_trampoline, w);
    if (r != LV_RESULT_OK) free(w);
    return r;
}

lv_anim_t *g3k_elf_wrap_lv_anim_start(const lv_anim_t *a)
{
    if (!s_res_mtx || !a || !a->exec_cb) return NULL;
    xSemaphoreTake(s_res_mtx, portMAX_DELAY);
    /* LVGL can retire animations on completion or widget deletion. */
    if (s_elf_anim_cnt == ELF_MAX_ANIMS) {
        for (int i = s_elf_anim_cnt - 1; i >= 0; --i) {
            if (!lv_anim_get(s_elf_anims[i].var, s_elf_anims[i].exec_cb)) {
                s_elf_anims[i] = s_elf_anims[--s_elf_anim_cnt];
            }
        }
    }
    bool exists = false;
    for (int i = 0; i < s_elf_anim_cnt; i++) {
        if (s_elf_anims[i].var == a->var && s_elf_anims[i].exec_cb == a->exec_cb) {
            exists = true;
            break;
        }
    }
    if (!exists && s_elf_anim_cnt >= ELF_MAX_ANIMS) {
        xSemaphoreGive(s_res_mtx);
        return NULL;
    }
    if (!exists) s_elf_anims[s_elf_anim_cnt++] = (elf_anim_rec_t){a->var, a->exec_cb};
    xSemaphoreGive(s_res_mtx);
    /* Start can invoke callbacks synchronously. Do not hold the registry lock. */
    lv_anim_t *res = lv_anim_start(a);
    if (!res && !exists) g3k_elf_wrap_lv_anim_delete(a->var, a->exec_cb);
    return res;
}

bool g3k_elf_wrap_lv_anim_delete(void *var, lv_anim_exec_xcb_t exec_cb)
{
    elf_res_ensure_mtx();
    if (s_res_mtx) xSemaphoreTake(s_res_mtx, portMAX_DELAY);
    for (int i = 0; i < s_elf_anim_cnt; ) {
        bool match_var = (var == NULL || s_elf_anims[i].var == var);
        bool match_cb  = (exec_cb == NULL || s_elf_anims[i].exec_cb == exec_cb);
        if (match_var && match_cb) {
            s_elf_anims[i] = s_elf_anims[--s_elf_anim_cnt];
        } else {
            i++;
        }
    }
    if (s_res_mtx) xSemaphoreGive(s_res_mtx);
    return lv_anim_delete(var, exec_cb);
}

lv_event_dsc_t *g3k_elf_wrap_lv_display_add_event_cb(lv_display_t *disp, lv_event_cb_t event_cb,
                                          lv_event_code_t filter, void *user_data)
{
    if (!disp || !event_cb || !s_res_mtx) return NULL;
    xSemaphoreTake(s_res_mtx, portMAX_DELAY);
    lv_event_dsc_t *dsc = NULL;
    if (s_elf_disp_cb_cnt < ELF_MAX_DISP_CBS) {
        dsc = lv_display_add_event_cb(disp, event_cb, filter, user_data);
        if (dsc) s_elf_disp_cbs[s_elf_disp_cb_cnt++] =
            (elf_disp_cb_rec_t){disp, event_cb, user_data};
    }
    xSemaphoreGive(s_res_mtx);
    return dsc;
}

uint32_t g3k_elf_wrap_lv_display_remove_event_cb_with_user_data(lv_display_t *disp,
                                                                lv_event_cb_t event_cb,
                                                                void *user_data)
{
    elf_res_ensure_mtx();
    if (s_res_mtx) xSemaphoreTake(s_res_mtx, portMAX_DELAY);
    for (int i = 0; i < s_elf_disp_cb_cnt; ) {
        if (s_elf_disp_cbs[i].disp == disp &&
            s_elf_disp_cbs[i].cb == event_cb &&
            s_elf_disp_cbs[i].ud == user_data) {
            s_elf_disp_cbs[i] = s_elf_disp_cbs[--s_elf_disp_cb_cnt];
        } else {
            i++;
        }
    }
    if (s_res_mtx) xSemaphoreGive(s_res_mtx);
    return lv_display_remove_event_cb_with_user_data(disp, event_cb, user_data);
}

lv_event_dsc_t *g3k_elf_wrap_lv_indev_add_event_cb(lv_indev_t *indev, lv_event_cb_t event_cb,
                                        lv_event_code_t filter, void *user_data)
{
    if (!indev || !event_cb || !s_res_mtx) return NULL;
    xSemaphoreTake(s_res_mtx, portMAX_DELAY);
    lv_event_dsc_t *dsc = NULL;
    if (s_elf_indev_cb_cnt < ELF_MAX_INDEV_CBS) {
        dsc = lv_indev_add_event_cb(indev, event_cb, filter, user_data);
        if (dsc) s_elf_indev_cbs[s_elf_indev_cb_cnt++] =
            (elf_indev_cb_rec_t){indev, event_cb, user_data};
    }
    xSemaphoreGive(s_res_mtx);
    return dsc;
}

uint32_t g3k_elf_wrap_lv_indev_remove_event_cb_with_user_data(lv_indev_t *indev,
                                                              lv_event_cb_t event_cb,
                                                              void *user_data)
{
    elf_res_ensure_mtx();
    if (s_res_mtx) xSemaphoreTake(s_res_mtx, portMAX_DELAY);
    for (int i = 0; i < s_elf_indev_cb_cnt; ) {
        if (s_elf_indev_cbs[i].indev == indev &&
            s_elf_indev_cbs[i].cb == event_cb &&
            s_elf_indev_cbs[i].ud == user_data) {
            s_elf_indev_cbs[i] = s_elf_indev_cbs[--s_elf_indev_cb_cnt];
        } else {
            i++;
        }
    }
    if (s_res_mtx) xSemaphoreGive(s_res_mtx);
    return lv_indev_remove_event_cb_with_user_data(indev, event_cb, user_data);
}

lv_obj_t *g3k_elf_wrap_lv_obj_create(lv_obj_t *parent)
{
    if (parent != lv_layer_top()) return lv_obj_create(parent);
    /* LVGL serializes object creation. Reserve capacity across reentrant callbacks. */
    static int creating;
    if (!s_res_mtx || s_elf_top_obj_cnt + creating >= ELF_MAX_TOP_OBJS) return NULL;
    creating++;
    lv_obj_t *obj = lv_obj_create(parent);
    creating--;
    if (obj) s_elf_top_objs[s_elf_top_obj_cnt++] = obj;
    return obj;
}

void g3k_elf_wrap_lv_obj_delete(lv_obj_t *obj)
{
    if (obj) {
        elf_res_ensure_mtx();
        if (s_res_mtx) xSemaphoreTake(s_res_mtx, portMAX_DELAY);
        for (int i = 0; i < s_elf_top_obj_cnt; i++) {
            if (s_elf_top_objs[i] == obj) {
                s_elf_top_objs[i] = s_elf_top_objs[--s_elf_top_obj_cnt];
                break;
            }
        }
        if (s_res_mtx) xSemaphoreGive(s_res_mtx);
    }
    lv_obj_delete(obj);
}

BaseType_t g3k_elf_wrap_xTaskCreatePinnedToCore(TaskFunction_t pvTaskCode,
                                                const char *const pcName,
                                                const configSTACK_DEPTH_TYPE usStackDepth,
                                                void *const pvParameters,
                                                UBaseType_t uxPriority,
                                                TaskHandle_t *const pvCreatedTask,
                                                const BaseType_t xCoreID)
{
    if (!s_res_mtx) return errCOULD_NOT_ALLOCATE_REQUIRED_MEMORY;
    TaskHandle_t hdl = NULL;
    xSemaphoreTake(s_res_mtx, portMAX_DELAY);
    if (s_elf_task_cnt >= ELF_MAX_TASKS) {
        xSemaphoreGive(s_res_mtx);
        return errCOULD_NOT_ALLOCATE_REQUIRED_MEMORY;
    }
    BaseType_t rc = xTaskCreatePinnedToCore(pvTaskCode, pcName, usStackDepth, pvParameters,
                                            uxPriority, &hdl, xCoreID);
    if (rc == pdPASS && hdl) {
        if (pvCreatedTask) *pvCreatedTask = hdl;
        s_elf_tasks[s_elf_task_cnt++] = (elf_task_rec_t){hdl, false};
    }
    if (s_res_mtx) xSemaphoreGive(s_res_mtx);
    return rc;
}

BaseType_t g3k_elf_wrap_xTaskCreatePinnedToCoreWithCaps(TaskFunction_t pvTaskCode,
                                                        const char *const pcName,
                                                        const configSTACK_DEPTH_TYPE usStackDepth,
                                                        void *const pvParameters,
                                                        UBaseType_t uxPriority,
                                                        TaskHandle_t *const pvCreatedTask,
                                                        const BaseType_t xCoreID,
                                                        UBaseType_t uxMemoryCaps)
{
    if (!s_res_mtx) return errCOULD_NOT_ALLOCATE_REQUIRED_MEMORY;
    TaskHandle_t hdl = NULL;
    xSemaphoreTake(s_res_mtx, portMAX_DELAY);
    if (s_elf_task_cnt >= ELF_MAX_TASKS) {
        xSemaphoreGive(s_res_mtx);
        return errCOULD_NOT_ALLOCATE_REQUIRED_MEMORY;
    }
    BaseType_t rc = xTaskCreatePinnedToCoreWithCaps(pvTaskCode, pcName, usStackDepth, pvParameters,
                                                    uxPriority, &hdl, xCoreID, uxMemoryCaps);
    if (rc == pdPASS && hdl) {
        if (pvCreatedTask) *pvCreatedTask = hdl;
        s_elf_tasks[s_elf_task_cnt++] = (elf_task_rec_t){hdl, true};
    }
    if (s_res_mtx) xSemaphoreGive(s_res_mtx);
    return rc;
}

void g3k_elf_wrap_vTaskDelete(TaskHandle_t xTaskToDelete)
{
    TaskHandle_t target = xTaskToDelete ? xTaskToDelete : xTaskGetCurrentTaskHandle();
    bool with_caps = false;
    elf_res_ensure_mtx();
    if (s_res_mtx) xSemaphoreTake(s_res_mtx, portMAX_DELAY);
    for (int i = 0; i < s_elf_task_cnt; i++) {
        if (s_elf_tasks[i].handle == target) {
            with_caps = s_elf_tasks[i].with_caps;
            s_elf_tasks[i] = s_elf_tasks[--s_elf_task_cnt];
            break;
        }
    }
    if (s_res_mtx) xSemaphoreGive(s_res_mtx);
    if (with_caps) vTaskDeleteWithCaps(xTaskToDelete);
    else           vTaskDelete(xTaskToDelete);
}

static void elf_reap_tracked_tasks(void)
{
    elf_res_ensure_mtx();
    /* Give cooperative ELF worker tasks up to 500ms to finish exiting naturally */
    for (int waited = 0; waited < 50; waited++) {
        if (s_res_mtx) xSemaphoreTake(s_res_mtx, portMAX_DELAY);
        int rem = s_elf_task_cnt;
        if (s_res_mtx) xSemaphoreGive(s_res_mtx);
        if (rem == 0) return;
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    /* Force-delete any surviving worker task BEFORE esp_elf_deinit() unmaps ELF code */
    bool deleted_any = false;
    while (1) {
        elf_task_rec_t rec = {0};
        if (s_res_mtx) xSemaphoreTake(s_res_mtx, portMAX_DELAY);
        if (s_elf_task_cnt > 0) rec = s_elf_tasks[--s_elf_task_cnt];
        if (s_res_mtx) xSemaphoreGive(s_res_mtx);
        if (!rec.handle) break;
        if (rec.handle == xTaskGetCurrentTaskHandle()) continue;
        ESP_LOGW(TAG, "Force-deleting leaked ELF worker task %p (caps=%d)",
                 rec.handle, (int)rec.with_caps);
        if (rec.with_caps) vTaskDeleteWithCaps(rec.handle);
        else               vTaskDelete(rec.handle);
        deleted_any = true;
    }
    if (deleted_any) {
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

static void elf_cleanup_lvgl_resources(void)
{
    /* Acquire LVGL lock unconditionally (no deadlock because ui_shell defers ELF destroy).
     * Guarantees no ELF LVGL timer, animation, async call, or display/indev callback can
     * execute after esp_elf_deinit() unmaps ELF .text! */
    bsp_display_lock(0);

    /* 1. Invalidate all queued elf_lv_async_call callbacks */
    elf_res_ensure_mtx();
    if (s_res_mtx) xSemaphoreTake(s_res_mtx, portMAX_DELAY);
    s_elf_gen++;
    if (s_res_mtx) xSemaphoreGive(s_res_mtx);

    /* 2. Delete surviving ELF LVGL timers */
    while (1) {
        lv_timer_t *t = NULL;
        if (s_res_mtx) xSemaphoreTake(s_res_mtx, portMAX_DELAY);
        if (s_elf_timer_cnt > 0) t = s_elf_timers[--s_elf_timer_cnt];
        if (s_res_mtx) xSemaphoreGive(s_res_mtx);
        if (!t) break;
        ESP_LOGW(TAG, "Deleting leaked ELF lv_timer %p", t);
        lv_timer_delete(t);
    }

    /* 3. Delete surviving ELF LVGL animations */
    while (1) {
        elf_anim_rec_t rec = {0};
        if (s_res_mtx) xSemaphoreTake(s_res_mtx, portMAX_DELAY);
        if (s_elf_anim_cnt > 0) rec = s_elf_anims[--s_elf_anim_cnt];
        if (s_res_mtx) xSemaphoreGive(s_res_mtx);
        if (!rec.exec_cb) break;
        lv_anim_delete(rec.var, rec.exec_cb);
    }

    /* 4. Remove surviving ELF display & indev event callbacks */
    while (1) {
        elf_disp_cb_rec_t rec = {0};
        if (s_res_mtx) xSemaphoreTake(s_res_mtx, portMAX_DELAY);
        if (s_elf_disp_cb_cnt > 0) rec = s_elf_disp_cbs[--s_elf_disp_cb_cnt];
        if (s_res_mtx) xSemaphoreGive(s_res_mtx);
        if (!rec.disp) break;
        ESP_LOGW(TAG, "Removing leaked ELF display event cb %p", rec.cb);
        lv_display_remove_event_cb_with_user_data(rec.disp, rec.cb, rec.ud);
    }
    while (1) {
        elf_indev_cb_rec_t rec = {0};
        if (s_res_mtx) xSemaphoreTake(s_res_mtx, portMAX_DELAY);
        if (s_elf_indev_cb_cnt > 0) rec = s_elf_indev_cbs[--s_elf_indev_cb_cnt];
        if (s_res_mtx) xSemaphoreGive(s_res_mtx);
        if (!rec.indev) break;
        ESP_LOGW(TAG, "Removing leaked ELF indev event cb %p", rec.cb);
        lv_indev_remove_event_cb_with_user_data(rec.indev, rec.cb, rec.ud);
    }

    /* 5. Delete surviving ELF objects attached to lv_layer_top() */
    while (1) {
        lv_obj_t *obj = NULL;
        if (s_res_mtx) xSemaphoreTake(s_res_mtx, portMAX_DELAY);
        if (s_elf_top_obj_cnt > 0) obj = s_elf_top_objs[--s_elf_top_obj_cnt];
        if (s_res_mtx) xSemaphoreGive(s_res_mtx);
        if (!obj) break;
        if (lv_obj_is_valid(obj)) {
            ESP_LOGW(TAG, "Deleting leaked ELF top-layer obj %p", obj);
            lv_obj_delete(obj);
        }
    }

    /* 6. Leave LVGL-hosted ELF screen if app forgot or failed mid-init */
    if (s_lvgl_hosted) {
        if (s_host_screen && lv_obj_is_valid(s_host_screen)) {
            lv_screen_load(s_host_screen);
        }
        if (s_elf_screen && lv_obj_is_valid(s_elf_screen)) {
            lv_obj_delete(s_elf_screen);
        }
        s_elf_screen  = NULL;
        s_host_screen = NULL;
        s_lvgl_hosted = false;
        g3k_state_lock();
        bool te = g3k_state_get()->settings.touch_enabled;
        g3k_state_unlock();
        ui_shell_apply_touch_enabled(te);
    }

    /* 7. Restore LVGL exclusive pause if still set */
    if (s_lvgl_paused) {
        s_lvgl_paused = false;
        ui_shell_set_elf_exclusive(false);
    }

    bsp_display_unlock();
}

/* Live keyboard state captured via hal_input_set_raw_hid */
static portMUX_TYPE  s_kbd_mux = portMUX_INITIALIZER_UNLOCKED;
static g3k_elf_kbd_t s_kbd_state;
static uint8_t       s_kbd_prev[6];

static bool elf_raw_kbd_cb(uint8_t mod, const uint8_t keys[6], bool is_tap, void *ctx);
static bool elf_raw_mouse_cb(uint8_t buttons, int8_t dx, int8_t dy, int8_t wheel, void *ctx);

static void elf_clear_freeze_bg(void)
{
    if (s_freeze_img && lv_obj_is_valid(s_freeze_img)) {
        lv_obj_delete(s_freeze_img);
    }
    s_freeze_img = NULL;
    if (s_freeze_buf) {
        lv_image_cache_drop(&s_freeze_dsc);
        heap_caps_free(s_freeze_buf);
        s_freeze_buf = NULL;
    }
}

static void elf_capture_freeze_bg(void)
{
    elf_clear_freeze_bg();
    size_t fb_bytes = 0;
    uint16_t *dpi = (uint16_t *)g3k_display_get_dpi_fb(&fb_bytes);
    if (!dpi || fb_bytes < (size_t)G3K_SCREEN_W * G3K_SCREEN_H * sizeof(uint16_t)) return;

    /* Only LVGL-hosted apps (which may use hardware PPA DMA) need M2C cache sync */
    if (s_lvgl_hosted) {
        esp_cache_msync(dpi, (size_t)G3K_SCREEN_W * G3K_SCREEN_H * sizeof(uint16_t),
                        ESP_CACHE_MSYNC_FLAG_DIR_M2C | ESP_CACHE_MSYNC_FLAG_UNALIGNED);
    }

    const size_t out_bytes = (size_t)G3K_SCREEN_W * G3K_SCREEN_H * sizeof(uint16_t);
    s_freeze_buf = heap_caps_aligned_alloc(128, out_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_freeze_buf) return;

    /* 64x64 internal-SRAM tile buffer: each output row is 64*2 = 128 bytes (1 exact P4 L2 cache line),
     * eliminating ~118 MB of cache-thrashing strided PSRAM writes (~30x faster!).
     * Dimming (~57% brightness) is baked directly into grayscale so s_ctx_scrim needs ZERO SW alpha blend. */
    uint16_t *tile = heap_caps_malloc(64 * 64 * sizeof(uint16_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!tile) tile = heap_caps_malloc(64 * 64 * sizeof(uint16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!tile) {
        heap_caps_free(s_freeze_buf);
        s_freeze_buf = NULL;
        return;
    }

    for (int ly0 = 0; ly0 < G3K_SCREEN_H; ly0 += 64) {
        int th = G3K_SCREEN_H - ly0;
        if (th > 64) th = 64;
        for (int lx0 = 0; lx0 < G3K_SCREEN_W; lx0 += 64) {
            for (int dy = 0; dy < 64; dy++) {
                const int py = (G3K_SCREEN_W - 1) - (lx0 + dy);
                const uint16_t *src = dpi + (size_t)py * G3K_SCREEN_H + ly0;
                for (int dx = 0; dx < th; dx++) {
                    uint16_t p  = src[dx];
                    uint32_t r  = (p >> 11) & 0x1Fu;
                    uint32_t g  = (p >> 5)  & 0x3Fu;
                    uint32_t b  =  p        & 0x1Fu;
                    uint32_t y6 = (r * 90u + g * 88u + b * 34u) >> 8;
                    uint32_t y5 = y6 >> 1;
                    tile[dx * 64 + dy] = (uint16_t)((y5 << 11) | (y6 << 5) | y5);
                }
            }
            for (int dx = 0; dx < th; dx++) {
                memcpy(s_freeze_buf + (size_t)(ly0 + dx) * G3K_SCREEN_W + lx0,
                       tile + dx * 64, 64 * sizeof(uint16_t));
            }
        }
    }
    heap_caps_free(tile);

    memset(&s_freeze_dsc, 0, sizeof(s_freeze_dsc));
    s_freeze_dsc.header.magic  = LV_IMAGE_HEADER_MAGIC;
    s_freeze_dsc.header.cf     = LV_COLOR_FORMAT_RGB565;
    s_freeze_dsc.header.w      = G3K_SCREEN_W;
    s_freeze_dsc.header.h      = G3K_SCREEN_H;
    s_freeze_dsc.header.stride = G3K_SCREEN_W * 2;
    s_freeze_dsc.data_size     = out_bytes;
    s_freeze_dsc.data          = (const uint8_t *)s_freeze_buf;

    s_freeze_img = lv_image_create(lv_layer_top());
    lv_obj_set_pos(s_freeze_img, 0, 0);
    lv_obj_set_size(s_freeze_img, G3K_SCREEN_W, G3K_SCREEN_H);
    lv_obj_remove_flag(s_freeze_img, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_image_set_src(s_freeze_img, &s_freeze_dsc);
}

static void elf_resume_from_menu(void *ud)
{
    (void)ud;
    if (!s_in_sys_menu) return;
    s_in_sys_menu = false;
    ui_shell_set_ctx_close_cb(NULL, NULL);
    elf_clear_freeze_bg();

    if (!s_active || !s_elf_task || s_exit_req) {
        s_pause_req = false;
        if (s_resume_sem) xSemaphoreGive(s_resume_sem);
        return;
    }

    /* Hand DPI framebuffer, raw HID, and PCM audio back to ELF app BEFORE waking it */
    if (s_lvgl_paused) {
        ui_shell_set_elf_exclusive(true);
    }
    if (s_lvgl_hosted) {
        g3k_state_lock();
        bool te = g3k_state_get()->settings.touch_enabled;
        g3k_state_unlock();
        ui_shell_apply_touch_enabled(te);
    }
    hal_input_set_raw_hid(elf_raw_kbd_cb, elf_raw_mouse_cb, NULL);
    if (s_saved_pcm_cb) {
        hal_audio_set_pcm_cb(s_saved_pcm_cb, s_saved_pcm_ctx);
    }
    s_pause_req = false;
    if (s_resume_sem) xSemaphoreGive(s_resume_sem);
}

static void elf_exit_from_menu(void *ud)
{
    (void)ud;
    s_in_sys_menu = false;
    ui_shell_set_ctx_close_cb(NULL, NULL);
    elf_clear_freeze_bg();
    s_exit_req  = true;
    s_pause_req = false;
    if (s_resume_sem) xSemaphoreGive(s_resume_sem);
}

static void elf_cfg_resume_cb(void)
{
    ui_shell_close_ctx();
}

static void elf_cfg_exit_cb(void)
{
    ui_shell_set_ctx_close_cb(NULL, NULL);
    ui_shell_close_ctx();
    elf_exit_from_menu(NULL);
}

static bool elf_cfg_embed_create(lv_obj_t *parent, void *ctx)
{
    (void)ctx;
    return ui_elf_config_embed_open(parent, elf_cfg_resume_cb, elf_cfg_exit_cb);
}

static void elf_cfg_embed_destroy(void *ctx)
{
    (void)ctx;
    ui_elf_config_close();
}

static bool elf_cfg_embed_key(uint32_t lv_key, uint8_t mod, uint8_t hid, void *ctx)
{
    (void)ctx;
    return ui_elf_config_key(lv_key, mod, hid);
}

static bool elf_cfg_embed_has_modal(void *ctx)
{
    (void)ctx;
    return ui_elf_config_has_modal();
}

static void elf_show_menu_items(void)
{
    if (!s_in_sys_menu || s_exit_req) return;
    char tab_title[48] = "ELF APP";
    if (s_elf_disp_name[0]) {
        size_t i = 0;
        for (; s_elf_disp_name[i] && i + 1 < sizeof(tab_title); i++) {
            tab_title[i] = (char)toupper((unsigned char)s_elf_disp_name[i]);
        }
        tab_title[i] = '\0';
    }
    if (g3k_cfg_has_active()) {
        const g3k_ctx_custom_t custom = {
            .create     = elf_cfg_embed_create,
            .destroy    = elf_cfg_embed_destroy,
            .handle_key = elf_cfg_embed_key,
            .has_modal  = elf_cfg_embed_has_modal,
            .ctx        = NULL,
        };
        ui_shell_open_ctx_custom(tab_title, &custom);
        if (ui_shell_is_ctx_open()) {
            ui_shell_set_ctx_close_cb(elf_resume_from_menu, NULL);
            return;
        }
    }
    const g3k_ctx_item_t items[] = {
        { "Resume",   "Esc",   elf_resume_from_menu, NULL, NULL },
        { "Exit App", "Alt+Q", elf_exit_from_menu,   NULL, NULL },
    };
    ui_shell_open_ctx(tab_title, items, sizeof(items) / sizeof(items[0]));
    ui_shell_set_ctx_close_cb(elf_resume_from_menu, NULL);
}

static void elf_open_system_menu(void)
{
    if (!s_active || !s_elf_task || s_in_sys_menu || s_exit_req) return;
    s_in_sys_menu = true;

    /* 1. Cooperatively freeze the ELF app at its safe frame boundary */
    if (s_paused_sem) xSemaphoreTake(s_paused_sem, 0);
    if (s_resume_sem) xSemaphoreTake(s_resume_sem, 0);
    s_pause_req = true;

    /* Pause ELF audio output cleanly so menu SFX plays cleanly without overlap */
    hal_audio_set_pcm_cb(NULL, NULL);

    /* Wait briefly for app-aware ELF to ack safe suspension at frame boundary (<16ms typical) */
    if (s_paused_sem) {
        if (xSemaphoreTake(s_paused_sem, pdMS_TO_TICKS(200)) != pdTRUE) {
            ESP_LOGW(TAG, "ELF app did not ack cooperative pause within 200ms");
        }
    }

    /* 2. Capture frozen app frame in grayscale as full-screen menu backdrop */
    elf_capture_freeze_bg();

    /* 3. Restore LVGL display & UI input (keyboard + gamepad) for the System Menu */
    if (!s_lvgl_hosted) {
        if (s_status_lbl && lv_obj_is_valid(s_status_lbl)) {
            lv_label_set_text(s_status_lbl, "");
        }
        ui_shell_set_elf_exclusive(false);
    }
    hal_input_set_raw_hid(NULL, NULL, NULL);
    elf_show_menu_items();
}

static bool elf_raw_kbd_cb(uint8_t mod, const uint8_t keys[6], bool is_tap, void *ctx)
{
    (void)ctx;
    portENTER_CRITICAL(&s_kbd_mux);
    s_kbd_state.connected = true;
    s_kbd_state.mod       = mod;
    if (is_tap) {
        for (int k = 0; k < 6; k++) {
            uint8_t code = keys[k];
            if (code == 0 || code == 1) continue;
            if (s_kbd_state.pressed_cnt < 8) {
                s_kbd_state.pressed[s_kbd_state.pressed_cnt++] = code;
            }
        }
    } else {
        for (int k = 0; k < 6; k++) {
            uint8_t code = keys[k];
            if (code == 0 || code == 1) continue;
            bool was = false;
            for (int p = 0; p < 6; p++) {
                if (s_kbd_prev[p] == code) { was = true; break; }
            }
            if (!was && s_kbd_state.pressed_cnt < 8) {
                s_kbd_state.pressed[s_kbd_state.pressed_cnt++] = code;
            }
        }
        memcpy(s_kbd_state.keys, keys, 6);
        memcpy(s_kbd_prev, keys, 6);
    }
    portEXIT_CRITICAL(&s_kbd_mux);
    hal_power_note_activity();
    return true;
}

static bool elf_raw_mouse_cb(uint8_t buttons, int8_t dx, int8_t dy, int8_t wheel, void *ctx)
{
    (void)buttons; (void)dx; (void)dy; (void)wheel; (void)ctx;
    return true; /* Keep LVGL cursor hidden while ELF owns DPI framebuffer */
}

static bool elf_key_cb(uint32_t lv_key, uint8_t mod, uint8_t hid, void *ctx)
{
    (void)ctx;
    if (s_in_sys_menu && ui_elf_config_has_modal() && ui_elf_config_key(lv_key, mod, hid)) return true;
    if (HAL_IS_MENU_KEY(lv_key, mod, hid) && s_elf_task && !s_in_sys_menu) {
        elf_open_system_menu();
        return true;
    }
    if (HAL_IS_QUIT_KEY(lv_key, mod, hid)) {
        s_exit_req  = true;
        s_pause_req = false;
        if (s_resume_sem) xSemaphoreGive(s_resume_sem);
        return true;
    }
    if (!s_elf_task && lv_key == LV_KEY_ESC) {
        ui_shell_open_app(G3K_APP_LAUNCHER);
        return true;
    }
    /* Capture single-shot HID key events (e.g. BLE remote or synthetic keys) */
    if (hid != 0 && s_elf_task && !s_in_sys_menu) {
        portENTER_CRITICAL(&s_kbd_mux);
        s_kbd_state.connected = true;
        s_kbd_state.mod       = mod;
        if (s_kbd_state.pressed_cnt < 8) {
            s_kbd_state.pressed[s_kbd_state.pressed_cnt++] = hid;
        }
        portEXIT_CRITICAL(&s_kbd_mux);
        return true;
    }
    return false;
}

/* ==================== HOST API IMPLEMENTATION ==================== */
static uint16_t *api_get_dpi_fb(size_t *out_bytes)
{
    return (uint16_t *)g3k_display_get_dpi_fb(out_bytes);
}

static int api_screen_w(void) { return G3K_SCREEN_W; }
static int api_screen_h(void) { return G3K_SCREEN_H; }

static void api_pause_lvgl(bool pause)
{
    if (pause == s_lvgl_paused) return;
    if (bsp_display_lock(500)) {
        s_lvgl_paused = pause;
        ui_shell_set_elf_exclusive(pause);
        bsp_display_unlock();
    }
}

static void api_cache_sync(void *addr, size_t size)
{
    if (!addr || size == 0) return;
    esp_cache_msync(addr, size,
                    ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_UNALIGNED);
}

static void api_set_brightness(int pct)
{
    if (pct < 10)  pct = 10;
    if (pct > 100) pct = 100;
    g3k_state_lock();
    g3k_state_get()->settings.brightness = pct;
    g3k_state_unlock();
    hal_power_apply_brightness(pct);
}

static int api_get_brightness(void)
{
    g3k_state_lock();
    int br = g3k_state_get()->settings.brightness;
    g3k_state_unlock();
    return br;
}

static bool api_is_paused(void)
{
    return s_pause_req;
}

static bool api_wait_until_resumed(void)
{
    if (!s_pause_req) return !s_exit_req;
    s_app_paused = true;
    if (s_paused_sem) xSemaphoreGive(s_paused_sem);
    while (s_pause_req && !s_exit_req) {
        if (s_resume_sem) {
            xSemaphoreTake(s_resume_sem, pdMS_TO_TICKS(100));
        } else {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
    }
    s_app_paused = false;
    return !s_exit_req;
}

static int64_t api_time_us(void) { return esp_timer_get_time(); }
static void    api_sleep_ms(uint32_t ms)
{
    /* Return promptly if a cooperative pause or exit is requested so app-aware ELFs
     * immediately reach their frame-boundary is_paused()/wait_until_resumed() hook. */
    while (ms > 0) {
        if (s_pause_req || s_exit_req) return;
        uint32_t step = (ms > 5) ? 5 : ms;
        vTaskDelay(pdMS_TO_TICKS(step));
        ms -= step;
    }
}
static bool    api_should_exit(void) { return s_exit_req; }
static void    api_request_exit(void)
{
    s_exit_req  = true;
    s_pause_req = false;
    if (s_resume_sem) xSemaphoreGive(s_resume_sem);
}
static void    api_note_activity(void) { hal_power_note_activity(); }

static void api_audio_set_pcm_cb(g3k_elf_pcm_cb_t cb, void *ctx)
{
    s_saved_pcm_cb  = cb;
    s_saved_pcm_ctx = ctx;
    if (!s_in_sys_menu) {
        hal_audio_set_pcm_cb(cb, ctx);
    }
}

static void api_audio_set_volume(int pct)
{
    if (pct < 0)   pct = 0;
    if (pct > 100) pct = 100;
    g3k_state_lock();
    bool en = g3k_state_get()->settings.sound_enabled;
    g3k_state_get()->settings.sound_volume = pct;
    g3k_state_unlock();
    hal_audio_apply_settings(en, pct);
}

static int api_audio_get_volume(void)
{
    return hal_audio_get_volume();
}

static void api_input_get_kbd(g3k_elf_kbd_t *out)
{
    if (!out) return;
    portENTER_CRITICAL(&s_kbd_mux);
    *out = s_kbd_state;
    s_kbd_state.pressed_cnt = 0;
    portEXIT_CRITICAL(&s_kbd_mux);
    g3k_state_lock();
    bool kb_conn = (g3k_state_get()->periph.keyboard_count > 0) ||
                   (g3k_state_get()->periph.tab5_kbd_attached);
    g3k_state_unlock();
    if (kb_conn) out->connected = true;
}

static void api_input_get_gamepad(g3k_elf_gamepad_t *out)
{
    if (!out) return;
    hal_usb_gamepad_t gp;
    hal_usb_get_gamepad(&gp);
    out->connected      = gp.connected;
    out->vid            = gp.vid;
    out->pid            = gp.pid;
    out->buttons        = gp.buttons;
    out->lx             = gp.lx;
    out->ly             = gp.ly;
    out->report_rate_hz = gp.report_rate_hz;
}

static bool api_input_get_touch(int *x, int *y)
{
    g3k_state_lock();
    bool touch_en = g3k_state_get()->settings.touch_enabled;
    g3k_state_unlock();
    if (!touch_en) return false;

    lv_indev_t *tp = bsp_display_get_input_dev();
    if (!tp) return false;
    bool pressed = false;
    if (bsp_display_lock(5)) {
        if (lv_indev_get_state(tp) == LV_INDEV_STATE_PRESSED) {
            lv_point_t pt = {0, 0};
            lv_indev_get_point(tp, &pt);
            if (x) *x = (int)pt.x;
            if (y) *y = (int)pt.y;
            pressed = true;
        }
        bsp_display_unlock();
    }
    return pressed;
}

static void api_get_battery(g3k_elf_battery_t *out)
{
    if (!out) return;
    g3k_state_lock();
    g3k_battery_state_t b = g3k_state_get()->battery;
    g3k_state_unlock();
    out->present    = b.present;
    out->charging   = b.charging;
    out->percent    = b.percent;
    out->voltage_mv = (int)(b.voltage_v * 1000.0f);
}

static const char *api_get_apps_dir(void) { return G3K_DIR_APPS; }

static void *api_alloc_psram(size_t bytes)
{
    return heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

static void *api_alloc_dma(size_t bytes, size_t align)
{
    if (align < 4) align = 4;
    return heap_caps_aligned_alloc(align, bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
}

static void api_free_mem(void *ptr)
{
    heap_caps_free(ptr);
}

static void api_cfg_register(const g3k_cfg_provider_t *provider)
{
    g3k_cfg_register(provider);
}

static void api_cfg_unregister(void)
{
    g3k_cfg_unregister();
}

static void api_log_info(const char *tag, const char *fmt, ...)
{
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    ESP_LOGI(tag ? tag : "elf_app", "%s", buf);
}

static void *api_lvgl_enter(void)
{
    if (!bsp_display_lock(1000)) return NULL;
    if (!s_lvgl_hosted) {
        s_host_screen = lv_screen_active();
        s_elf_screen  = lv_obj_create(NULL);
        lv_obj_remove_flag(s_elf_screen, LV_OBJ_FLAG_SCROLLABLE);
        lv_screen_load(s_elf_screen);
        s_lvgl_hosted = true;
        g3k_state_lock();
        bool te = g3k_state_get()->settings.touch_enabled;
        g3k_state_unlock();
        ui_shell_apply_touch_enabled(te);
    }
    lv_obj_t *scr = s_elf_screen;
    bsp_display_unlock();
    return scr;
}

static void api_lvgl_leave(void)
{
    if (!s_lvgl_hosted) return;
    if (!bsp_display_lock(1000)) return;
    if (s_host_screen && lv_obj_is_valid(s_host_screen)) {
        lv_screen_load(s_host_screen);
    }
    if (s_elf_screen && lv_obj_is_valid(s_elf_screen)) {
        lv_obj_delete(s_elf_screen);
    }
    s_elf_screen  = NULL;
    s_host_screen = NULL;
    s_lvgl_hosted = false;
    g3k_state_lock();
    bool te = g3k_state_get()->settings.touch_enabled;
    g3k_state_unlock();
    ui_shell_apply_touch_enabled(te);
    bsp_display_unlock();
}

static bool api_lvgl_lock(uint32_t timeout_ms)
{
    return bsp_display_lock(timeout_ms);
}

static void api_lvgl_unlock(void)
{
    bsp_display_unlock();
}

static void *api_lvgl_get_touch_indev(void)
{
    return (void *)bsp_display_get_input_dev();
}

static void api_play_feedback(int type)
{
    switch (type) {
    case 1:  hal_audio_play(HAL_SFX_CONFIRM); break;
    case 2:  hal_audio_play(HAL_SFX_BACK);    break;
    default: hal_audio_play(HAL_SFX_NAV);     break;
    }
}

static bool api_sd_is_mounted(void)
{
    return hal_sdcard_is_mounted();
}

static void api_get_wifi_status(char *status, size_t status_sz, char *ip, size_t ip_sz)
{
    g3k_state_lock();
    g3k_wifi_state_t w = g3k_state_get()->wifi;
    g3k_state_unlock();
    if (status && status_sz > 0) {
        if (!w.enabled)       snprintf(status, status_sz, "WiFi off");
        else if (w.connected) snprintf(status, status_sz, "%s", w.ssid[0] ? w.ssid : "Connected");
        else                  snprintf(status, status_sz, "Disconnected");
    }
    if (ip && ip_sz > 0) {
        snprintf(ip, ip_sz, "%s", (w.connected && w.ip_str[0]) ? w.ip_str : "--");
    }
}

static bool api_get_touch_enabled(void)
{
    g3k_state_lock();
    bool en = g3k_state_get()->settings.touch_enabled;
    g3k_state_unlock();
    return en;
}

static const g3k_elf_api_t s_host_api = {
    .version             = G3K_ELF_API_VERSION,
    .struct_size         = sizeof(g3k_elf_api_t),
    .get_dpi_fb          = api_get_dpi_fb,
    .screen_w            = api_screen_w,
    .screen_h            = api_screen_h,
    .pause_lvgl          = api_pause_lvgl,
    .cache_sync          = api_cache_sync,
    .set_brightness      = api_set_brightness,
    .get_brightness      = api_get_brightness,
    .time_us             = api_time_us,
    .sleep_ms            = api_sleep_ms,
    .should_exit         = api_should_exit,
    .request_exit        = api_request_exit,
    .note_activity       = api_note_activity,
    .audio_set_pcm_cb    = api_audio_set_pcm_cb,
    .audio_set_volume    = api_audio_set_volume,
    .audio_get_volume    = api_audio_get_volume,
    .input_get_kbd       = api_input_get_kbd,
    .input_get_gamepad   = api_input_get_gamepad,
    .input_get_touch     = api_input_get_touch,
    .get_battery         = api_get_battery,
    .get_apps_dir        = api_get_apps_dir,
    .alloc_psram         = api_alloc_psram,
    .alloc_dma           = api_alloc_dma,
    .free_mem            = api_free_mem,
    .cfg_register        = api_cfg_register,
    .cfg_unregister      = api_cfg_unregister,
    .log_info            = api_log_info,
    .is_paused           = api_is_paused,
    .wait_until_resumed  = api_wait_until_resumed,
    .lvgl_enter          = api_lvgl_enter,
    .lvgl_leave          = api_lvgl_leave,
    .lvgl_lock           = api_lvgl_lock,
    .lvgl_unlock         = api_lvgl_unlock,
    .lvgl_get_touch_indev = api_lvgl_get_touch_indev,
    .play_feedback       = api_play_feedback,
    .sd_is_mounted       = api_sd_is_mounted,
    .get_wifi_status     = api_get_wifi_status,
    .get_touch_enabled   = api_get_touch_enabled,
};

const g3k_elf_api_t *g3k_elf_get_api(void)
{
    return &s_host_api;
}

/* ==================== ELF RUNNER TASK ==================== */
static void set_status_text_safe(const char *msg)
{
    if (bsp_display_lock(200)) {
        if (s_status_lbl && lv_obj_is_valid(s_status_lbl)) {
            lv_label_set_text(s_status_lbl, msg);
        }
        bsp_display_unlock();
    }
}

typedef struct {
    esp_elf_t      *elf;
    const uint8_t  *buf;
    size_t          size;
    int             rc;
    SemaphoreHandle_t done;
} elf_reloc_job_t;

static void elf_reloc_sram_task(void *arg)
{
    elf_reloc_job_t *job = (elf_reloc_job_t *)arg;
    job->rc = esp_elf_relocate(job->elf, job->buf, job->size);
    xSemaphoreGive(job->done);
    vTaskDelete(NULL);
}

/* esp_elf_arch_flush() on ESP32-P4 disables PSRAM cache briefly to sync I-cache,
 * which requires the calling task's stack to reside in internal SRAM. */
static int relocate_elf_on_sram_stack(esp_elf_t *elf, const uint8_t *buf, size_t size)
{
    elf_reloc_job_t job = {
        .elf  = elf,
        .buf  = buf,
        .size = size,
        .rc   = -ENOMEM,
        .done = xSemaphoreCreateBinary(),
    };
    if (!job.done) return -ENOMEM;

    if (xTaskCreatePinnedToCore(elf_reloc_sram_task, "elf_reloc", 6144, &job, 6, NULL, 1) == pdPASS) {
        xSemaphoreTake(job.done, portMAX_DELAY);
    } else {
        ESP_LOGE(TAG, "Failed to create 6KB internal-SRAM relocate task");
    }
    vSemaphoreDelete(job.done);
    return job.rc;
}

static void elf_runner_task(void *arg)
{
    (void)arg;
    char err_msg[300] = {0};
    bool ok_ran = false;
    s_elf_atexit_cnt = 0;
    elf_res_reset();

    if (!s_syms_registered) {
        int rc1 = esp_elf_register_symbol(g_g3k_elf_syms);
        int rc2 = esp_elf_register_symbol(g3k_elf_get_cxx_syms());
        int rc3 = esp_elf_register_symbol(g3k_elf_get_lvgl_syms());
        if (rc1 == 0 && rc2 == 0 && rc3 == 0) {
            s_syms_registered = true;
            ESP_LOGI(TAG, "Registered Gadget3000 C + C++ + LVGL/Net ELF host symbol tables");
        } else {
            ESP_LOGW(TAG, "esp_elf_register_symbol returned c=%d cxx=%d lvgl=%d", rc1, rc2, rc3);
        }
    }

    FILE *f = fopen(s_elf_path, "rb");
    if (!f) {
        ESP_LOGE(TAG, "Failed to open ELF: %s", s_elf_path);
        snprintf(err_msg, sizeof(err_msg), "Cannot open app");
        goto done;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        ESP_LOGE(TAG, "Failed to seek ELF: %s", s_elf_path);
        snprintf(err_msg, sizeof(err_msg), "Invalid app file");
        goto done;
    }
    long fsz = ftell(f);
    if (fsz <= 64 || fsz > 12 * 1024 * 1024) {
        fclose(f);
        ESP_LOGE(TAG, "Invalid ELF size: %ld bytes", fsz);
        snprintf(err_msg, sizeof(err_msg), "Invalid app file");
        goto done;
    }
    rewind(f);

    /* 4-byte aligned PSRAM buffer required by esp_elf_relocate() */
    uint8_t *elf_buf = heap_caps_aligned_alloc(64, (size_t)fsz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!elf_buf) {
        fclose(f);
        ESP_LOGE(TAG, "Out of PSRAM for %ld-byte ELF", fsz);
        snprintf(err_msg, sizeof(err_msg), "Not enough memory");
        goto done;
    }
    size_t got = fread(elf_buf, 1, (size_t)fsz, f);
    fclose(f);
    if (got != (size_t)fsz) {
        heap_caps_free(elf_buf);
        ESP_LOGE(TAG, "ELF short read: %u / %ld bytes", (unsigned)got, fsz);
        snprintf(err_msg, sizeof(err_msg), "Read error");
        goto done;
    }

    ESP_LOGI(TAG, "Loading ELF %s (%ld bytes)...", s_elf_path, fsz);
    esp_elf_t elf;
    memset(&elf, 0, sizeof(elf));
    if (esp_elf_init(&elf) != 0) {
        heap_caps_free(elf_buf);
        ESP_LOGE(TAG, "esp_elf_init failed");
        snprintf(err_msg, sizeof(err_msg), "Failed to launch app");
        goto done;
    }

    int rel = relocate_elf_on_sram_stack(&elf, elf_buf, (size_t)fsz);
    heap_caps_free(elf_buf);
    if (rel != 0) {
        esp_elf_deinit(&elf);
        ESP_LOGE(TAG, "ELF relocate failed (err=%d) for %s", rel, s_elf_path);
        snprintf(err_msg, sizeof(err_msg), "Incompatible app (%d)", rel);
        goto done;
    }

    ESP_LOGI(TAG, "ELF relocated at 0x%08lx; launching entry point...",
             (unsigned long)esp_elf_runtime_base(&elf));

    char *argv_arr[2] = { s_elf_path, NULL };
    int ret = esp_elf_request(&elf, 0, 1, argv_arr);
    ESP_LOGI(TAG, "ELF exited (ret=%d)", ret);
    ok_ran = true;

    /* Run isolated ELF atexit handlers and scrub ALL host callbacks, LVGL resources,
     * and worker tasks BEFORE esp_elf_deinit() unmaps ELF executable memory (#41). */
    s_saved_pcm_cb  = NULL;
    s_saved_pcm_ctx = NULL;
    hal_audio_set_pcm_cb(NULL, NULL);
    g3k_cfg_unregister();
    elf_atexit_run_all();
    elf_reap_tracked_tasks();
    elf_cleanup_lvgl_resources();
    esp_elf_deinit(&elf);

done:
    s_saved_pcm_cb  = NULL;
    s_saved_pcm_ctx = NULL;
    hal_audio_set_pcm_cb(NULL, NULL);
    g3k_cfg_unregister();
    if (!ok_ran) {
        elf_reap_tracked_tasks();
        elf_cleanup_lvgl_resources();
    }

    if (!ok_ran && err_msg[0]) {
        ESP_LOGE(TAG, "%s", err_msg);
        set_status_text_safe(err_msg);
    }

    /* A queued navigation must still see the old launch as live until the UI
     * consumes its completion. Nothing below the unlock touches launch state. */
    bsp_display_lock(0);
    s_completed_id = s_launch_id;
    s_exit_normal = ok_ran;
    ui_shell_on_elf_exited(s_completed_id);
    bsp_display_unlock();

    /* Free the 64 KiB PSRAM stack allocated by xTaskCreatePinnedToCoreWithCaps (#40) */
    vTaskDeleteWithCaps(NULL);
}

/* ==================== APP LIFECYCLE ==================== */
void app_elf_create(lv_obj_t *parent, const char *elf_path)
{
    s_active        = true;
    s_exit_req      = false;
    s_lvgl_paused   = false;
    s_lvgl_hosted   = false;
    s_host_screen   = NULL;
    s_elf_screen    = NULL;
    s_pause_req     = false;
    s_app_paused    = false;
    s_in_sys_menu   = false;
    s_saved_pcm_cb  = NULL;
    s_saved_pcm_ctx = NULL;
    s_status_lbl    = NULL;
    snprintf(s_elf_path, sizeof(s_elf_path), "%s", elf_path ? elf_path : "");

    portENTER_CRITICAL(&s_kbd_mux);
    memset(&s_kbd_state, 0, sizeof(s_kbd_state));
    memset(s_kbd_prev, 0, sizeof(s_kbd_prev));
    portEXIT_CRITICAL(&s_kbd_mux);

    const g3k_fonts_t *f = g3k_fonts_get();
    lv_obj_t *root = g3k_ui_pane(parent, G3K_COL_BG);
    lv_obj_set_size(root, LV_PCT(100), LV_PCT(100));
    lv_obj_remove_flag(root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(root, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(root, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    s_elf_disp_name[0] = '\0';
    if (s_elf_path[0]) {
        g3k_elf_meta_t emeta;
        if (app_elf_read_meta(s_elf_path, &emeta) && emeta.name[0]) {
            snprintf(s_elf_disp_name, sizeof(s_elf_disp_name), "%.47s", emeta.name);
        } else {
            const char *base = strrchr(s_elf_path, '/');
            base = base ? base + 1 : s_elf_path;
            size_t blen = strlen(base);
            if (blen > 4 && strcasecmp(base + blen - 4, ".elf") == 0) blen -= 4;
            if (blen >= sizeof(s_elf_disp_name)) blen = sizeof(s_elf_disp_name) - 1;
            memcpy(s_elf_disp_name, base, blen);
            s_elf_disp_name[blen] = '\0';
        }
    }

    s_status_lbl = lv_label_create(root);
    lv_obj_set_width(s_status_lbl, LV_PCT(90));
    lv_label_set_long_mode(s_status_lbl, LV_LABEL_LONG_WRAP);
    char msg[80];
    if (s_elf_disp_name[0]) snprintf(msg, sizeof(msg), "Loading %s...", s_elf_disp_name);
    else                    snprintf(msg, sizeof(msg), "Loading...");
    lv_label_set_text(s_status_lbl, msg);
    lv_obj_set_style_text_font(s_status_lbl, f->mono_md, 0);
    lv_obj_set_style_text_color(s_status_lbl, G3K_COL_TEXT_MUTED, 0);
    lv_obj_set_style_text_align(s_status_lbl, LV_TEXT_ALIGN_CENTER, 0);

    static const g3k_hint_t hints[] = {
        { "Alt+Z", "Menu" },
        { "Alt+Q", "Exit" },
    };
    static const g3k_hint_t err_hints[] = {
        { "Esc", "Home" },
    };
    ui_shell_set_hints(hints, sizeof(hints) / sizeof(hints[0]));
    ui_shell_set_app_key_cb(elf_key_cb, NULL);
    hal_input_set_raw_hid(elf_raw_kbd_cb, elf_raw_mouse_cb, NULL);

    elf_res_ensure_mtx();
    if (!s_paused_sem) s_paused_sem = xSemaphoreCreateBinary();
    if (!s_resume_sem) s_resume_sem = xSemaphoreCreateBinary();
    if (!s_res_mtx || !s_paused_sem || !s_resume_sem) {
        lv_label_set_text(s_status_lbl, "Not enough memory");
        ui_shell_set_hints(err_hints, sizeof(err_hints) / sizeof(err_hints[0]));
        return;
    }
    if (++s_launch_id == 0) ++s_launch_id;
    xSemaphoreTake(s_paused_sem, 0);
    xSemaphoreTake(s_resume_sem, 0);

    if (!s_elf_path[0]) {
        lv_label_set_text(s_status_lbl, "No app selected");
        ui_shell_set_hints(err_hints, sizeof(err_hints) / sizeof(err_hints[0]));
        return;
    }

    if (xTaskCreatePinnedToCoreWithCaps(elf_runner_task, "g3k_elf", 65536, NULL, 5,
                                        &s_elf_task, 1,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        s_elf_task = NULL;
        ESP_LOGE(TAG, "Failed to start ELF runner task (free PSRAM=%u KB)",
                 (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
        lv_label_set_text(s_status_lbl, "Failed to launch app");
        ui_shell_set_hints(err_hints, sizeof(err_hints) / sizeof(err_hints[0]));
    } else {
        g3k_nc_push_poke();
    }
}

bool app_elf_is_running(void)
{
    return s_active;
}

bool app_elf_has_live_task(void)
{
    return s_elf_task != NULL;
}

bool app_elf_consume_exit(uint32_t id, bool *normal)
{
    /* id zero is reserved for the shell's existing status timer fallback. */
    if (!s_completed_id || s_completed_id != s_launch_id || (id && id != s_completed_id)) return false;
    *normal = s_exit_normal;
    s_completed_id = 0;
    s_elf_task = NULL;
    return true;
}

void app_elf_request_stop(void)
{
    if (s_in_sys_menu) {
        s_in_sys_menu = false;
        ui_elf_config_close();
        ui_shell_set_ctx_close_cb(NULL, NULL);
        ui_shell_close_ctx();
        elf_clear_freeze_bg();
    }
    s_exit_req  = true;
    s_pause_req = false;
    if (s_resume_sem) xSemaphoreGive(s_resume_sem);
}

bool app_elf_read_meta(const char *elf_path, g3k_elf_meta_t *out)
{
    if (!elf_path || !out) return false;
    memset(out, 0, sizeof(*out));

    FILE *f = fopen(elf_path, "rb");
    if (!f) return false;

    /* ELF32 header (52 bytes) */
    uint8_t ehdr[52];
    bool ok = false;
    if (fread(ehdr, 1, sizeof(ehdr), f) == sizeof(ehdr) &&
        ehdr[0] == 0x7F && ehdr[1] == 'E' && ehdr[2] == 'L' && ehdr[3] == 'F' &&
        ehdr[4] == 1 && ehdr[5] == 1) { /* ELFCLASS32, ELFDATA2LSB */
        uint32_t shoff     = (uint32_t)ehdr[32] | ((uint32_t)ehdr[33] << 8) |
                             ((uint32_t)ehdr[34] << 16) | ((uint32_t)ehdr[35] << 24);
        uint16_t shentsize = (uint16_t)ehdr[46] | ((uint16_t)ehdr[47] << 8);
        uint16_t shnum     = (uint16_t)ehdr[48] | ((uint16_t)ehdr[49] << 8);
        uint16_t shstrndx  = (uint16_t)ehdr[50] | ((uint16_t)ehdr[51] << 8);

        if (shoff > 0 && shentsize >= 40 && shentsize <= 128 &&
            shnum > 0 && shnum <= 96 && shstrndx < shnum) {
            uint8_t shdr[128];
            long str_sh_off = (long)shoff + (long)shstrndx * (long)shentsize;
            if (fseek(f, str_sh_off, SEEK_SET) == 0 && fread(shdr, 1, shentsize, f) == shentsize) {
                uint32_t str_off = (uint32_t)shdr[16] | ((uint32_t)shdr[17] << 8) |
                                   ((uint32_t)shdr[18] << 16) | ((uint32_t)shdr[19] << 24);
                uint32_t str_sz  = (uint32_t)shdr[20] | ((uint32_t)shdr[21] << 8) |
                                   ((uint32_t)shdr[22] << 16) | ((uint32_t)shdr[23] << 24);
                if (str_sz > 0 && str_sz <= 8192) {
                    char *shstr = (char *)malloc(str_sz + 1);
                    if (shstr) {
                        if (fseek(f, (long)str_off, SEEK_SET) == 0 &&
                            fread(shstr, 1, str_sz, f) == str_sz) {
                            shstr[str_sz] = '\0';
                            for (uint16_t i = 0; i < shnum; i++) {
                                if (fseek(f, (long)shoff + (long)i * (long)shentsize, SEEK_SET) != 0) break;
                                if (fread(shdr, 1, shentsize, f) != shentsize) break;
                                uint32_t name_off = (uint32_t)shdr[0] | ((uint32_t)shdr[1] << 8) |
                                                    ((uint32_t)shdr[2] << 16) | ((uint32_t)shdr[3] << 24);
                                if (name_off >= str_sz) continue;
                                if (strcmp(shstr + name_off, G3K_ELF_META_SECTION) != 0) continue;

                                uint32_t sec_off = (uint32_t)shdr[16] | ((uint32_t)shdr[17] << 8) |
                                                   ((uint32_t)shdr[18] << 16) | ((uint32_t)shdr[19] << 24);
                                uint32_t sec_sz  = (uint32_t)shdr[20] | ((uint32_t)shdr[21] << 8) |
                                                   ((uint32_t)shdr[22] << 16) | ((uint32_t)shdr[23] << 24);
                                if (sec_sz >= sizeof(g3k_elf_meta_t) &&
                                    fseek(f, (long)sec_off, SEEK_SET) == 0 &&
                                    fread(out, 1, sizeof(g3k_elf_meta_t), f) == sizeof(g3k_elf_meta_t) &&
                                    memcmp(out->magic, G3K_ELF_META_MAGIC, 8) == 0) {
                                    out->app_id[sizeof(out->app_id) - 1]   = '\0';
                                    out->name[sizeof(out->name) - 1]       = '\0';
                                    out->version[sizeof(out->version) - 1] = '\0';
                                    ok = (out->name[0] != '\0');
                                }
                                break;
                            }
                        }
                        free(shstr);
                    }
                }
            }
        }
    }

    fclose(f);
    return ok;
}

void app_elf_destroy(void)
{
    ui_elf_config_close();
    s_active        = false;
    s_exit_req      = true;
    s_pause_req     = false;
    s_in_sys_menu   = false;
    s_saved_pcm_cb  = NULL;
    s_saved_pcm_ctx = NULL;
    ui_shell_set_ctx_close_cb(NULL, NULL);
    if (s_resume_sem) xSemaphoreGive(s_resume_sem);

    hal_input_set_raw_hid(NULL, NULL, NULL);
    hal_input_flush();

    hal_audio_set_pcm_cb(NULL, NULL);
    g3k_cfg_unregister();
    elf_clear_freeze_bg();
    api_pause_lvgl(false);
    s_status_lbl = NULL;
    g3k_nc_push_poke();
}
