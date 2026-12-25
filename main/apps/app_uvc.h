#pragma once

#include <stdint.h>
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

void app_uvc_set_next_res(uint32_t res_idx);
void app_uvc_create(lv_obj_t *parent);
void app_uvc_destroy(void);

#ifdef __cplusplus
}
#endif
