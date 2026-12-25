#pragma once

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    HAL_SFX_NAV = 0,     /* Subtle tactile tick (cursor / list / cell move) */
    HAL_SFX_CONFIRM,     /* Crisp open / select / save / toggle-on chime */
    HAL_SFX_BACK,        /* Soft back / close / toggle-off tone */
    HAL_SFX_MENU,        /* Context menu pop click */
    HAL_SFX_SHUTTER,     /* Camera / stream snapshot shutter */
    HAL_SFX_ERROR,       /* Muted low double-thud */
    HAL_SFX_COUNT,
} hal_sfx_t;

esp_err_t hal_audio_init(void);
void      hal_audio_play(hal_sfx_t sfx);
void      hal_audio_apply_settings(bool enabled, int volume_pct);
bool      hal_audio_headphones_connected(void);

#ifdef __cplusplus
}
#endif
