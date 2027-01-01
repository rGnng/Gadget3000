#pragma once

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    APP_TIMER_TAB_COUNTDOWN = 0,
    APP_TIMER_TAB_POMODORO  = 1,
    APP_TIMER_TAB_INTERVAL  = 2,
    APP_TIMER_TAB_STOPWATCH = 3,
    APP_TIMER_TAB_COUNT     = 4,
} app_timer_tab_t;

void app_timer_set_next_tab(app_timer_tab_t tab);
void app_timer_create(lv_obj_t *parent);
void app_timer_destroy(void);

#ifdef __cplusplus
}
#endif
