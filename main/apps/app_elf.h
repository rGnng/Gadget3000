#pragma once

#include "lvgl.h"
#include "core/g3k_elf_sdk.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#ifdef __cplusplus
extern "C" {
#endif

void app_elf_create(lv_obj_t *parent, const char *elf_path);
void app_elf_destroy(void);
bool app_elf_is_running(void);
bool app_elf_has_live_task(void);
bool app_elf_consume_exit(uint32_t id, bool *normal);
void app_elf_request_stop(void);

/* Read embedded .g3k_meta section from an ELF32 file header without loading the app */
bool app_elf_read_meta(const char *elf_path, g3k_elf_meta_t *out);

/* Tracked host wrappers exported to ELF apps for leak-free teardown (used by app_elf_lvgl.c) */
lv_timer_t *g3k_elf_wrap_lv_timer_create(lv_timer_cb_t timer_xcb, uint32_t period, void *user_data);
void        g3k_elf_wrap_lv_timer_delete(lv_timer_t *timer);
lv_result_t g3k_elf_wrap_lv_async_call(lv_async_cb_t async_xcb, void *user_data);
lv_anim_t  *g3k_elf_wrap_lv_anim_start(const lv_anim_t *a);
bool        g3k_elf_wrap_lv_anim_delete(void *var, lv_anim_exec_xcb_t exec_cb);
lv_event_dsc_t *g3k_elf_wrap_lv_display_add_event_cb(lv_display_t *disp, lv_event_cb_t event_cb,
                                                 lv_event_code_t filter, void *user_data);
uint32_t    g3k_elf_wrap_lv_display_remove_event_cb_with_user_data(lv_display_t *disp,
                                                                   lv_event_cb_t event_cb,
                                                                   void *user_data);
lv_event_dsc_t *g3k_elf_wrap_lv_indev_add_event_cb(lv_indev_t *indev, lv_event_cb_t event_cb,
                                               lv_event_code_t filter, void *user_data);
uint32_t    g3k_elf_wrap_lv_indev_remove_event_cb_with_user_data(lv_indev_t *indev,
                                                                 lv_event_cb_t event_cb,
                                                                 void *user_data);
lv_obj_t   *g3k_elf_wrap_lv_obj_create(lv_obj_t *parent);
void        g3k_elf_wrap_lv_obj_delete(lv_obj_t *obj);
BaseType_t  g3k_elf_wrap_xTaskCreatePinnedToCore(TaskFunction_t pvTaskCode,
                                                 const char *const pcName,
                                                 const configSTACK_DEPTH_TYPE usStackDepth,
                                                 void *const pvParameters,
                                                 UBaseType_t uxPriority,
                                                 TaskHandle_t *const pvCreatedTask,
                                                 const BaseType_t xCoreID);
BaseType_t  g3k_elf_wrap_xTaskCreatePinnedToCoreWithCaps(TaskFunction_t pvTaskCode,
                                                         const char *const pcName,
                                                         const configSTACK_DEPTH_TYPE usStackDepth,
                                                         void *const pvParameters,
                                                         UBaseType_t uxPriority,
                                                         TaskHandle_t *const pvCreatedTask,
                                                         const BaseType_t xCoreID,
                                                         UBaseType_t uxMemoryCaps);
void        g3k_elf_wrap_vTaskDelete(TaskHandle_t xTaskToDelete);

#ifdef __cplusplus
}
#endif
