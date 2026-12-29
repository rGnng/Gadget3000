#pragma once

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

void app_ssh_set_next_launch(int host_idx);
void app_ssh_debug_dump(void);
void app_ssh_create(lv_obj_t *parent);
void app_ssh_destroy(void);

void app_telnet_set_next_launch(int host_idx);
void app_telnet_create(lv_obj_t *parent);
void app_telnet_destroy(void);

#ifdef __cplusplus
}
#endif
