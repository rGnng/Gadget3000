#pragma once

#include "lvgl.h"
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void     app_kvm_create(lv_obj_t *parent);
void     app_kvm_destroy(void);

/* Shared settings between Launcher KVM pane and KVM Alt+Z menu */
bool     app_kvm_get_mouse_abs(void);
void     app_kvm_set_mouse_abs(bool abs_mode);
uint32_t app_kvm_get_baud(void);
void     app_kvm_set_baud(uint32_t baud);

#ifdef __cplusplus
}
#endif
