"""Offline ELF registry boundary and navigation checks. No device or ELF required."""
from pathlib import Path
import subprocess
import tempfile

main = Path(__file__).resolve().parents[1] / "main"
elf = (main / "apps/app_elf.c").read_text()
ui = (main / "ui/ui_shell.c").read_text()


def section(source, start, end):
    i = source.index(start)
    return source[i:source.index(end, i)]


program = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef int lv_timer_t, BaseType_t, UBaseType_t, configSTACK_DEPTH_TYPE;
typedef int lv_display_t, lv_indev_t, lv_obj_t, lv_event_dsc_t, lv_event_code_t;
typedef void *SemaphoreHandle_t, *TaskFunction_t, *TaskHandle_t;
typedef void *lv_timer_cb_t, *lv_event_cb_t, *lv_async_cb_t, *lv_anim_exec_xcb_t;
typedef struct { void *var; lv_anim_exec_xcb_t exec_cb; } lv_anim_t;
static int timers[128], tasks[128], objects[128], active, top, created, destroyed, spawned, reaped;
static int display_count, input_count, animation_count;
#define lv_timer_create(...) (&timers[created++])
#define lv_timer_delete(t) (destroyed++)
#define lv_layer_top() (&top)
#define lv_obj_create(p) (&objects[active++])
#define lv_obj_delete(p) active--
#define lv_display_add_event_cb(...) (&objects[display_count++])
#define lv_indev_add_event_cb(...) (&objects[input_count++])
#define lv_display_remove_event_cb_with_user_data(...) (--display_count)
#define lv_indev_remove_event_cb_with_user_data(...) (--input_count)
#define lv_anim_start(a) (animation_count++, (lv_anim_t *)(a))
#define lv_anim_get(v,cb) (v)
#define lv_anim_delete(v,cb) (animation_count--,true)
#define xSemaphoreCreateMutex() ((void*)1)
#define xSemaphoreTake(...)
#define xSemaphoreGive(...)
#define ESP_LOGW(...)
#define vTaskDelay(...)
#define errCOULD_NOT_ALLOCATE_REQUIRED_MEMORY -1
#define pdPASS 1
#define xTaskGetCurrentTaskHandle() NULL
#define xTaskCreatePinnedToCore(a,b,c,d,e,h,f) (*(h)=&tasks[spawned++],pdPASS)
#define xTaskCreatePinnedToCoreWithCaps(a,b,c,d,e,h,f,g) (*(h)=&tasks[spawned++],pdPASS)
#define vTaskDeleteWithCaps(h) (reaped++)
#define vTaskDelete(h) (reaped++)
bool g3k_elf_wrap_lv_anim_delete(void *var, lv_anim_exec_xcb_t cb);
""" + section(elf, "static TaskHandle_t      s_elf_task", "static SemaphoreHandle_t s_paused_sem") + section(
    elf, "#define ELF_MAX_TIMERS", "static void elf_lv_async_trampoline"
) + section(elf, "lv_anim_t *g3k_elf_wrap_lv_anim_start", "static void elf_cleanup_lvgl_resources") + r"""
static void cleanup(void) {
""" + section(elf, "    /* 2. Delete surviving", "    /* 5. Delete surviving") + r"""
}
""" + section(elf, "bool app_elf_has_live_task(", "void app_elf_request_stop(") + r"""
typedef enum { G3K_APP_LAUNCHER, G3K_APP_ELF_APPS, G3K_APP_MARKDOWN } g3k_app_id_t;
static g3k_app_id_t s_cur_app=G3K_APP_ELF_APPS;
static int stopped,opened;
static bool busy, queue_full;
static void (*queued)(void *);
static void *payload;
#define app_elf_request_stop() stopped++
#define app_markdown_busy() busy
#define ui_shell_toast(...)
#define LV_RESULT_OK 0
static int lv_async_call(void (*cb)(void*),void *arg){
    if (queue_full) return 1;
    queued=cb; payload=arg;
    return 0;
}
static void run_callback(void){
    assert(queued);
    void (*cb)(void*)=queued;
    queued=NULL;
    cb(payload);
}
static void open_app_now(g3k_app_id_t id,const char *path){
    assert(!app_elf_has_live_task());
    opened++;
    s_cur_app=id;
    if (id==G3K_APP_ELF_APPS) {
        s_elf_task=&top;
        ++s_launch_id;
    }
}
""" + section(ui, "static bool s_nav_pending", "static volatile bool s_elf_exclusive") + section(
    ui, "static void nav_async_cb(", "    if (ref_f || ref_t)"
) + section(ui, "    if (target == G3K_APP_ELF_APPS", "void ui_shell_open_app(") + section(
    ui, "bool ui_shell_open_elf_app(", "bool ui_shell_is_refreshing("
) + r"""
int main(void) {
    elf_res_reset();
    for (int i=0; i<ELF_MAX_TIMERS; ++i) assert(g3k_elf_wrap_lv_timer_create(NULL,1,NULL));
    assert(!g3k_elf_wrap_lv_timer_create(NULL,1,NULL));
    for (int i=0; i<ELF_MAX_TASKS; ++i)
        assert(g3k_elf_wrap_xTaskCreatePinnedToCoreWithCaps(NULL,"test",0,NULL,0,NULL,0,0)==pdPASS);
    assert(g3k_elf_wrap_xTaskCreatePinnedToCoreWithCaps(NULL,"test",0,NULL,0,NULL,0,0)!=pdPASS);
    assert(g3k_elf_wrap_xTaskCreatePinnedToCore(NULL,"test",0,NULL,0,NULL,0)!=pdPASS);
    for (int i=0; i<ELF_MAX_ANIMS+1; ++i) {
        lv_anim_t a={&objects[i],&top};
        assert(!!g3k_elf_wrap_lv_anim_start(&a)==(i<ELF_MAX_ANIMS));
    }
    for (int i=0;i<=ELF_MAX_DISP_CBS;i++)
        assert(!!g3k_elf_wrap_lv_display_add_event_cb(&top,&tasks[i],0,NULL)==(i<ELF_MAX_DISP_CBS));
    for (int i=0;i<=ELF_MAX_INDEV_CBS;i++)
        assert(!!g3k_elf_wrap_lv_indev_add_event_cb(&top,&tasks[i],0,NULL)==(i<ELF_MAX_INDEV_CBS));
    for (int i=0;i<=ELF_MAX_TOP_OBJS;i++)
        assert(!!g3k_elf_wrap_lv_obj_create(&top)==(i<ELF_MAX_TOP_OBJS));
    while (s_elf_top_obj_cnt) g3k_elf_wrap_lv_obj_delete(s_elf_top_objs[0]);
    cleanup();
    elf_reap_tracked_tasks();
    assert(created==ELF_MAX_TIMERS && created==destroyed && spawned==ELF_MAX_TASKS && spawned==reaped);
    assert(!display_count && !input_count && !animation_count && !active);
    puts("All six registries reject excess resources and release tracked entries");

    s_launch_id=1; s_elf_task=&top;
    assert(ui_shell_open_elf_app("B.elf")); run_callback();
    assert(stopped==1 && !opened && s_elf_defer_pending);
    s_completed_id=1; s_exit_normal=true; ui_shell_on_elf_exited(1);
    run_callback();
    assert(s_launch_id==2 && opened==1 && app_elf_has_live_task());
    s_completed_id=2; queue_full=true; ui_shell_on_elf_exited(2);
    elf_exited_async_cb((void*)1);
    assert(opened==1 && app_elf_has_live_task());
    elf_exited_async_cb(NULL);
    assert(opened==2 && s_cur_app==G3K_APP_LAUNCHER && !app_elf_has_live_task());
    puts("Deferred launch, stale completion and failed enqueue fallback passed");

    queue_full=false; s_cur_app=G3K_APP_MARKDOWN; busy=true;
    assert(!ui_shell_open_elf_app("blocked.elf") && !queued);
    busy=false;
    assert(ui_shell_open_elf_app("pending.elf"));
    busy=true;
    run_callback();
    assert(s_cur_app==G3K_APP_MARKDOWN && opened==2);
    puts("Web launch blocked before enqueue and after intervening edits");
}
"""
with tempfile.TemporaryDirectory() as folder:
    subprocess.run(["cc", "-std=gnu11", "-Werror=implicit-function-declaration",
                    "-x", "c", "-", "-o", "check"], input=program, cwd=folder, text=True, check=True)
    subprocess.run(["./check"], cwd=folder, check=True)
