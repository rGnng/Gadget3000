#pragma once

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

#include <stdbool.h>
#include <stdint.h>

void app_video_set_next_launch(int stream_idx);
void app_video_create(lv_obj_t *parent);
void app_video_destroy(void);
uint32_t app_video_get_fps(void);
bool     app_video_is_fullscreen(void);
bool     app_video_has_signal(void);
void     app_video_get_timing(uint32_t *jpg_us, uint32_t *ppa_us);
uint32_t app_video_get_dropped(void);
uint32_t app_video_get_max_gap_ms(void);

#ifdef __cplusplus
}
#endif
