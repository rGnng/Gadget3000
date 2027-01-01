#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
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
    HAL_SFX_ALARM_CHIME, /* Ascending major triad chime (Timer / Alarm) */
    HAL_SFX_ALARM_BEEP,  /* Crisp triple digital beep (Timer / Alarm) */
    HAL_SFX_ALARM_BELL,  /* Resonant double desk bell (Timer / Alarm) */
    HAL_SFX_ALARM_PULSE, /* Rising urgency pulse (Timer / Alarm) */
    HAL_SFX_PHASE_WORK,  /* Short ascending phase transition (Pomodoro / Interval) */
    HAL_SFX_PHASE_REST,  /* Short descending phase transition (Pomodoro / Interval) */
    HAL_SFX_TICK,        /* Subtle 3-2-1 countdown warning tick */
    HAL_SFX_COUNT,
} hal_sfx_t;

typedef void (*hal_audio_pcm_cb_t)(int16_t *stereo_out, size_t frames, uint32_t sample_rate, void *ctx);

esp_err_t hal_audio_init(void);
void      hal_audio_play(hal_sfx_t sfx);
void      hal_audio_play_alarm(hal_sfx_t sfx);
void      hal_audio_stop_sfx(void);
void      hal_audio_apply_settings(bool enabled, int volume_pct);
int       hal_audio_get_volume(void);
bool      hal_audio_headphones_connected(void);

/* Register/unregister a continuous 48kHz stereo PCM render callback (for ELF apps/games).
 * Passing NULL blocks until any in-flight callback finishes. */
void      hal_audio_set_pcm_cb(hal_audio_pcm_cb_t cb, void *ctx);

#ifdef __cplusplus
}
#endif
