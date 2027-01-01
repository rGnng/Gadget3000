#include "core/timer_svc.h"
#include "core/sys_state.h"
#include "hal/hal_audio.h"
#include "hal/hal_power.h"

#include <stdio.h>
#include <string.h>

#ifndef G3K_HOST_TEST
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_log.h"

static const char *TAG = "timer_svc";
static SemaphoreHandle_t s_mtx = NULL;
static TaskHandle_t      s_task = NULL;

static void svc_lock(void)
{
    if (s_mtx) xSemaphoreTake(s_mtx, portMAX_DELAY);
}

static void svc_unlock(void)
{
    if (s_mtx) xSemaphoreGive(s_mtx);
}

static int64_t svc_now_us(void)
{
    return esp_timer_get_time();
}
#else
static void svc_lock(void) {}
static void svc_unlock(void) {}
extern int64_t g3k_test_now_us(void);
static int64_t svc_now_us(void) { return g3k_test_now_us(); }
#endif

#define RING_REPEAT_US     2200000LL   /* Repeat ringtone every 2.2 s */
#define RING_MAX_COUNT     8           /* Stop audio after 8 rings; keep alert overlay */

typedef struct {
    g3k_timer_mode_t  mode;
    g3k_timer_state_t state;
    bool              in_work;
    int32_t           cur_round;
    int32_t           total_rounds;
    int32_t           work_sec;
    int32_t           rest_sec;
    int64_t           rem_ms;
    int64_t           phase_total_ms;
    int64_t           elapsed_ms;
    int64_t           laps_ms[G3K_TIMER_MAX_LAPS];
    int               lap_total;
    int               lap_stored;
    int               last_tick_sec;

    int64_t           last_tick_us;

    /* Global ringing alert state */
    g3k_timer_alert_t alert;
    int64_t           next_ring_us;
    int               ring_played;

    /* Snooze target */
    bool              snooze_active;
    time_t            snooze_fire_epoch;
    uint8_t           snooze_ringtone;
    char              snooze_label[28];

    /* Deduplication: last minute key fired per alarm slot */
    int64_t           alarm_last_key[G3K_MAX_ALARMS];
} timer_svc_ctx_t;

static timer_svc_ctx_t s_ctx;

static const char *const k_ring_names[G3K_RING_COUNT] = {
    "Chime", "Beep", "Bell", "Pulse", "Silent",
};

const char *g3k_timer_svc_ringtone_name(uint8_t ringtone)
{
    if (ringtone >= G3K_RING_COUNT) ringtone = G3K_RING_CHIME;
    return k_ring_names[ringtone];
}

static hal_sfx_t ringtone_to_sfx(uint8_t rt)
{
    switch (rt) {
    case G3K_RING_CHIME: return HAL_SFX_ALARM_CHIME;
    case G3K_RING_BEEP:  return HAL_SFX_ALARM_BEEP;
    case G3K_RING_BELL:  return HAL_SFX_ALARM_BELL;
    case G3K_RING_PULSE: return HAL_SFX_ALARM_PULSE;
    default:             return HAL_SFX_COUNT;
    }
}

void g3k_timer_svc_play_ringtone(uint8_t ringtone)
{
    if (ringtone == G3K_RING_SILENT) return;
    hal_sfx_t sfx = ringtone_to_sfx(ringtone);
    if (sfx < HAL_SFX_COUNT) {
        hal_audio_play_alarm(sfx);
    }
}

void g3k_timer_svc_format_repeat(uint8_t mask, char *out, size_t out_sz)
{
    if (!out || out_sz == 0) return;
    mask &= 0x7Fu;
    if (mask == G3K_ALARM_REPEAT_ONCE) {
        snprintf(out, out_sz, "Once");
        return;
    }
    if (mask == G3K_ALARM_REPEAT_DAILY) {
        snprintf(out, out_sz, "Daily");
        return;
    }
    if (mask == G3K_ALARM_REPEAT_WEEKDAYS) {
        snprintf(out, out_sz, "Mon-Fri");
        return;
    }
    if (mask == G3K_ALARM_REPEAT_WEEKENDS) {
        snprintf(out, out_sz, "Sat-Sun");
        return;
    }
    static const char *const k_days[7] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
    /* Display Mon..Sat, Sun order for readability */
    static const int k_order[7] = { 1, 2, 3, 4, 5, 6, 0 };
    out[0] = '\0';
    size_t pos = 0;
    for (int i = 0; i < 7; i++) {
        int d = k_order[i];
        if (mask & (1u << d)) {
            int n = snprintf(out + pos, out_sz - pos, "%s%s", pos ? " " : "", k_days[d]);
            if (n > 0 && pos + (size_t)n < out_sz) pos += (size_t)n;
        }
    }
}

void g3k_timer_svc_format_duration(int32_t sec, char *out, size_t out_sz)
{
    if (!out || out_sz == 0) return;
    if (sec < 0) sec = 0;
    int32_t h = sec / 3600;
    int32_t m = (sec % 3600) / 60;
    int32_t s = sec % 60;
    if (h > 0) {
        snprintf(out, out_sz, "%ld:%02ld:%02ld", (long)h, (long)m, (long)s);
    } else {
        snprintf(out, out_sz, "%02ld:%02ld", (long)m, (long)s);
    }
}

static void load_ready_defaults_locked(g3k_timer_mode_t mode)
{
    g3k_state_lock();
    const g3k_sys_settings_t *cfg = &g3k_state_get()->settings;
    int32_t cd_sec      = cfg->timer_cd_sec > 0 ? cfg->timer_cd_sec : 300;
    int32_t pomo_work   = cfg->timer_pomo_work > 0 ? cfg->timer_pomo_work : 25;
    int32_t pomo_brk    = cfg->timer_pomo_brk > 0 ? cfg->timer_pomo_brk : 5;
    int32_t pomo_rounds = cfg->timer_pomo_rounds > 0 ? cfg->timer_pomo_rounds : 4;
    int32_t int_work    = cfg->timer_int_work > 0 ? cfg->timer_int_work : 30;
    int32_t int_rest    = cfg->timer_int_rest >= 0 ? cfg->timer_int_rest : 15;
    int32_t int_rounds  = cfg->timer_int_rounds > 0 ? cfg->timer_int_rounds : 6;
    g3k_state_unlock();

    s_ctx.mode = mode;
    s_ctx.state = G3K_TMR_READY;
    s_ctx.in_work = true;
    s_ctx.cur_round = 1;
    s_ctx.last_tick_sec = -1;

    switch (mode) {
    case G3K_TMR_COUNTDOWN:
        s_ctx.total_rounds   = 1;
        s_ctx.work_sec       = cd_sec;
        s_ctx.rest_sec       = 0;
        s_ctx.rem_ms         = (int64_t)cd_sec * 1000LL;
        s_ctx.phase_total_ms = s_ctx.rem_ms;
        break;
    case G3K_TMR_POMODORO:
        s_ctx.total_rounds   = pomo_rounds;
        s_ctx.work_sec       = pomo_work * 60;
        s_ctx.rest_sec       = pomo_brk * 60;
        s_ctx.rem_ms         = (int64_t)s_ctx.work_sec * 1000LL;
        s_ctx.phase_total_ms = s_ctx.rem_ms;
        break;
    case G3K_TMR_INTERVAL:
        s_ctx.total_rounds   = int_rounds;
        s_ctx.work_sec       = int_work;
        s_ctx.rest_sec       = int_rest;
        s_ctx.rem_ms         = (int64_t)s_ctx.work_sec * 1000LL;
        s_ctx.phase_total_ms = s_ctx.rem_ms;
        break;
    case G3K_TMR_STOPWATCH:
        s_ctx.total_rounds   = 1;
        s_ctx.work_sec       = 0;
        s_ctx.rest_sec       = 0;
        s_ctx.rem_ms         = 0;
        s_ctx.phase_total_ms = 60000LL;
        s_ctx.elapsed_ms     = 0;
        s_ctx.lap_total      = 0;
        s_ctx.lap_stored     = 0;
        memset(s_ctx.laps_ms, 0, sizeof(s_ctx.laps_ms));
        break;
    }
}

static void trigger_alert_locked(int64_t now_us, bool is_alarm, g3k_timer_mode_t mode,
                                 uint8_t ringtone, const char *title, const char *subtitle)
{
    s_ctx.alert.active   = true;
    s_ctx.alert.is_alarm = is_alarm;
    s_ctx.alert.mode     = mode;
    s_ctx.alert.ringtone = (ringtone < G3K_RING_COUNT) ? ringtone : G3K_RING_CHIME;
    snprintf(s_ctx.alert.title, sizeof(s_ctx.alert.title), "%s", title ? title : "ALERT");
    snprintf(s_ctx.alert.subtitle, sizeof(s_ctx.alert.subtitle), "%s", subtitle ? subtitle : "");
    s_ctx.alert.seq++;
    s_ctx.next_ring_us    = now_us; /* Ring immediately on this tick */
    s_ctx.ring_played     = 0;
}

void g3k_timer_svc_tick_at(int64_t now_us, time_t wall_now)
{
    bool need_wake = false;
    bool need_save_alarms = false;
    hal_sfx_t sfx_to_play = HAL_SFX_COUNT;

    svc_lock();

    if (s_ctx.last_tick_us <= 0) {
        s_ctx.last_tick_us = now_us;
    }
    int64_t dt_us = now_us - s_ctx.last_tick_us;
    if (dt_us < 0) dt_us = 0;
    if (dt_us > 10000000LL) dt_us = 10000000LL; /* Clamp huge jump */
    int64_t dt_ms = dt_us / 1000LL;
    s_ctx.last_tick_us += dt_ms * 1000LL;

    g3k_state_lock();
    uint8_t def_ring = g3k_state_get()->settings.timer_ringtone;
    g3k_state_unlock();

    /* 1. Advance active timer session */
    if (s_ctx.state == G3K_TMR_RUNNING && dt_ms > 0) {
        if (s_ctx.mode == G3K_TMR_STOPWATCH) {
            s_ctx.elapsed_ms += dt_ms;
        } else {
            s_ctx.rem_ms -= dt_ms;
            if (s_ctx.rem_ms <= 0) {
                s_ctx.last_tick_sec = -1;
                if (s_ctx.mode == G3K_TMR_COUNTDOWN) {
                    s_ctx.rem_ms = 0;
                    s_ctx.state = G3K_TMR_RINGING;
                    char dur[24];
                    g3k_timer_svc_format_duration(s_ctx.work_sec, dur, sizeof(dur));
                    char sub[48];
                    snprintf(sub, sizeof(sub), "Countdown (%s) finished", dur);
                    trigger_alert_locked(now_us, false, G3K_TMR_COUNTDOWN, def_ring,
                                         "COUNTDOWN DONE", sub);
                    need_wake = true;
                } else {
                    /* Pomodoro or Interval phase transition */
                    bool is_pomo = (s_ctx.mode == G3K_TMR_POMODORO);
                    bool enter_rest = s_ctx.in_work && s_ctx.rest_sec > 0 &&
                                      (s_ctx.cur_round < s_ctx.total_rounds || is_pomo);
                    if (enter_rest) {
                        s_ctx.in_work = false;
                        s_ctx.phase_total_ms = (int64_t)s_ctx.rest_sec * 1000LL;
                        s_ctx.rem_ms = s_ctx.phase_total_ms;
                        need_wake = true;
                        if (def_ring != G3K_RING_SILENT) sfx_to_play = HAL_SFX_PHASE_REST;
                    } else if (!s_ctx.in_work && s_ctx.cur_round < s_ctx.total_rounds) {
                        s_ctx.in_work = true;
                        s_ctx.cur_round++;
                        s_ctx.phase_total_ms = (int64_t)s_ctx.work_sec * 1000LL;
                        s_ctx.rem_ms = s_ctx.phase_total_ms;
                        need_wake = true;
                        if (def_ring != G3K_RING_SILENT) sfx_to_play = HAL_SFX_PHASE_WORK;
                    } else if (s_ctx.in_work && s_ctx.rest_sec == 0 && s_ctx.cur_round < s_ctx.total_rounds) {
                        s_ctx.cur_round++;
                        s_ctx.phase_total_ms = (int64_t)s_ctx.work_sec * 1000LL;
                        s_ctx.rem_ms = s_ctx.phase_total_ms;
                        need_wake = true;
                        if (def_ring != G3K_RING_SILENT) sfx_to_play = HAL_SFX_PHASE_WORK;
                    } else {
                        s_ctx.rem_ms = 0;
                        s_ctx.state = G3K_TMR_RINGING;
                        char sub[48];
                        snprintf(sub, sizeof(sub), "%ld %s completed",
                                 (long)s_ctx.total_rounds,
                                 s_ctx.total_rounds == 1 ? "round" : "rounds");
                        trigger_alert_locked(now_us, false, s_ctx.mode, def_ring,
                                             is_pomo ? "POMODORO DONE" : "INTERVAL DONE", sub);
                        need_wake = true;
                    }
                }
            } else if (s_ctx.mode == G3K_TMR_INTERVAL) {
                /* 3-2-1 countdown warning ticks for Interval mode */
                int sec_ceil = (int)((s_ctx.rem_ms + 999LL) / 1000LL);
                if (sec_ceil >= 1 && sec_ceil <= 3 && sec_ceil != s_ctx.last_tick_sec) {
                    s_ctx.last_tick_sec = sec_ceil;
                    if (def_ring != G3K_RING_SILENT) sfx_to_play = HAL_SFX_TICK;
                }
            }
        }
    }

    /* 2. Check active snooze */
    if (s_ctx.snooze_active && wall_now > 0 && wall_now >= s_ctx.snooze_fire_epoch) {
        s_ctx.snooze_active = false;
        struct tm tm_now = {0};
        localtime_r(&wall_now, &tm_now);
        char title[40];
        snprintf(title, sizeof(title), "ALARM %02d:%02d", tm_now.tm_hour, tm_now.tm_min);
        char sub[48];
        if (s_ctx.snooze_label[0]) {
            snprintf(sub, sizeof(sub), "%s (Snooze)", s_ctx.snooze_label);
        } else {
            snprintf(sub, sizeof(sub), "Snooze alarm");
        }
        trigger_alert_locked(now_us, true, s_ctx.mode, s_ctx.snooze_ringtone, title, sub);
        need_wake = true;
    }

    /* 3. Check RTC wall-clock alarms */
    if (wall_now > 1577836800LL) { /* >= 2020-01-01 sanity check */
        struct tm tm_now = {0};
        localtime_r(&wall_now, &tm_now);
        int64_t minute_key = (int64_t)(tm_now.tm_year * 400 + tm_now.tm_yday) * 1440LL +
                             (int64_t)tm_now.tm_hour * 60LL + (int64_t)tm_now.tm_min;
        uint8_t today_bit = (uint8_t)(1u << (tm_now.tm_wday & 7));

        bool fired = false;
        g3k_alarm_t fired_al = {0};

        g3k_state_lock();
        g3k_state_t *st = g3k_state_get();
        for (size_t i = 0; i < st->alarm_count && i < G3K_MAX_ALARMS; i++) {
            g3k_alarm_t *al = &st->alarms[i];
            if (!al->enabled) continue;
            if (al->hour != tm_now.tm_hour || al->minute != tm_now.tm_min) continue;
            if (al->repeat_mask != G3K_ALARM_REPEAT_ONCE && !(al->repeat_mask & today_bit)) {
                continue;
            }
            if (s_ctx.alarm_last_key[i] == minute_key) continue;

            s_ctx.alarm_last_key[i] = minute_key;
            fired = true;
            fired_al = *al;
            if (al->repeat_mask == G3K_ALARM_REPEAT_ONCE) {
                al->enabled = false;
                need_save_alarms = true;
            }
            break;
        }
        g3k_state_unlock();

        if (fired) {
            char title[40];
            snprintf(title, sizeof(title), "ALARM %02u:%02u",
                     (unsigned)fired_al.hour, (unsigned)fired_al.minute);
            const char *sub = fired_al.label[0] ? fired_al.label : "Scheduled RTC Alarm";
            trigger_alert_locked(now_us, true, s_ctx.mode, fired_al.ringtone, title, sub);
            need_wake = true;
        }
    }

    /* 4. Drive repeating ringtone while alert is active (stop after 8 rings, keep overlay) */
    if (s_ctx.alert.active && s_ctx.alert.ringtone != G3K_RING_SILENT) {
        if (s_ctx.ring_played < RING_MAX_COUNT && now_us >= s_ctx.next_ring_us) {
            hal_sfx_t rsfx = ringtone_to_sfx(s_ctx.alert.ringtone);
            if (rsfx < HAL_SFX_COUNT) {
                sfx_to_play = rsfx;
            }
            s_ctx.ring_played++;
            s_ctx.next_ring_us = now_us + RING_REPEAT_US;
        }
    }

    svc_unlock();

    if (need_save_alarms) {
        g3k_state_save_timer();
    }
    if (need_wake) {
        hal_power_wake_if_asleep();
    }
    if (sfx_to_play < HAL_SFX_COUNT) {
        hal_audio_play_alarm(sfx_to_play);
    }
}

#ifndef G3K_HOST_TEST
static void timer_svc_task(void *arg)
{
    (void)arg;
    while (1) {
        g3k_timer_svc_tick_at(esp_timer_get_time(), time(NULL));
        vTaskDelay(pdMS_TO_TICKS(250));
    }
}

void g3k_timer_svc_init(void)
{
    if (!s_mtx) {
        s_mtx = xSemaphoreCreateMutex();
    }
    svc_lock();
    memset(&s_ctx, 0, sizeof(s_ctx));
    s_ctx.last_tick_us = esp_timer_get_time();
    load_ready_defaults_locked(G3K_TMR_COUNTDOWN);
    svc_unlock();

    if (!s_task) {
        xTaskCreatePinnedToCoreWithCaps(timer_svc_task, "g3k_timer", 3072, NULL, 3,
                                        &s_task, 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    ESP_LOGI(TAG, "Global Timer & RTC Alarm service started");
}
#else
void g3k_timer_svc_init(void)
{
    memset(&s_ctx, 0, sizeof(s_ctx));
    s_ctx.last_tick_us = svc_now_us();
    load_ready_defaults_locked(G3K_TMR_COUNTDOWN);
}
#endif

void g3k_timer_svc_get_snap(g3k_timer_snap_t *out)
{
    if (!out) return;
    svc_lock();
    /* Keep READY countdown preview synchronized with live config */
    if (s_ctx.state == G3K_TMR_READY && s_ctx.mode != G3K_TMR_STOPWATCH) {
        load_ready_defaults_locked(s_ctx.mode);
    }
    out->mode           = s_ctx.mode;
    out->state          = s_ctx.state;
    out->in_work        = s_ctx.in_work;
    out->cur_round      = s_ctx.cur_round;
    out->total_rounds   = s_ctx.total_rounds;
    out->rem_ms         = s_ctx.rem_ms;
    out->phase_total_ms = s_ctx.phase_total_ms;
    out->elapsed_ms     = s_ctx.elapsed_ms;
    out->lap_total      = s_ctx.lap_total;
    out->lap_stored     = s_ctx.lap_stored;
    memcpy(out->laps_ms, s_ctx.laps_ms, sizeof(out->laps_ms));
    svc_unlock();
}

bool g3k_timer_svc_is_active(void)
{
    svc_lock();
    bool a = (s_ctx.state != G3K_TMR_READY);
    svc_unlock();
    return a;
}

void g3k_timer_svc_start(g3k_timer_mode_t mode)
{
    svc_lock();
    load_ready_defaults_locked(mode);
    s_ctx.state = G3K_TMR_RUNNING;
    s_ctx.last_tick_us = svc_now_us();
    if (s_ctx.alert.active && !s_ctx.alert.is_alarm) {
        s_ctx.alert.active = false;
    }
    svc_unlock();
}

void g3k_timer_svc_toggle(g3k_timer_mode_t mode)
{
    bool stop_audio = false;
    svc_lock();
    if (s_ctx.state == G3K_TMR_RINGING && s_ctx.mode == mode) {
        if (!s_ctx.alert.is_alarm) s_ctx.alert.active = false;
        load_ready_defaults_locked(mode);
        stop_audio = true;
    } else if (s_ctx.mode != mode || s_ctx.state == G3K_TMR_READY) {
        load_ready_defaults_locked(mode);
        s_ctx.state = G3K_TMR_RUNNING;
        s_ctx.last_tick_us = svc_now_us();
    } else if (s_ctx.state == G3K_TMR_RUNNING) {
        s_ctx.state = G3K_TMR_PAUSED;
    } else if (s_ctx.state == G3K_TMR_PAUSED) {
        s_ctx.state = G3K_TMR_RUNNING;
        s_ctx.last_tick_us = svc_now_us();
    }
    svc_unlock();
    if (stop_audio) hal_audio_stop_sfx();
}

void g3k_timer_svc_pause(void)
{
    svc_lock();
    if (s_ctx.state == G3K_TMR_RUNNING) {
        s_ctx.state = G3K_TMR_PAUSED;
    }
    svc_unlock();
}

void g3k_timer_svc_resume(void)
{
    svc_lock();
    if (s_ctx.state == G3K_TMR_PAUSED) {
        s_ctx.state = G3K_TMR_RUNNING;
        s_ctx.last_tick_us = svc_now_us();
    }
    svc_unlock();
}

void g3k_timer_svc_reset(g3k_timer_mode_t mode)
{
    bool stop_audio = false;
    svc_lock();
    if (s_ctx.mode == mode || s_ctx.state == G3K_TMR_READY) {
        if (s_ctx.state == G3K_TMR_RINGING && !s_ctx.alert.is_alarm) {
            s_ctx.alert.active = false;
            stop_audio = true;
        }
        load_ready_defaults_locked(mode);
    }
    svc_unlock();
    if (stop_audio) hal_audio_stop_sfx();
}

void g3k_timer_svc_skip_phase(void)
{
    svc_lock();
    if ((s_ctx.mode == G3K_TMR_POMODORO || s_ctx.mode == G3K_TMR_INTERVAL) &&
        (s_ctx.state == G3K_TMR_RUNNING || s_ctx.state == G3K_TMR_PAUSED)) {
        bool is_pomo = (s_ctx.mode == G3K_TMR_POMODORO);
        if (s_ctx.in_work && s_ctx.rest_sec > 0 &&
            (s_ctx.cur_round < s_ctx.total_rounds || is_pomo)) {
            s_ctx.in_work = false;
            s_ctx.phase_total_ms = (int64_t)s_ctx.rest_sec * 1000LL;
            s_ctx.rem_ms = s_ctx.phase_total_ms;
        } else if (s_ctx.cur_round < s_ctx.total_rounds) {
            s_ctx.in_work = true;
            s_ctx.cur_round++;
            s_ctx.phase_total_ms = (int64_t)s_ctx.work_sec * 1000LL;
            s_ctx.rem_ms = s_ctx.phase_total_ms;
        } else {
            load_ready_defaults_locked(s_ctx.mode);
        }
        s_ctx.last_tick_sec = -1;
    }
    svc_unlock();
}

void g3k_timer_svc_lap(void)
{
    svc_lock();
    if (s_ctx.mode == G3K_TMR_STOPWATCH &&
        (s_ctx.state == G3K_TMR_RUNNING || s_ctx.state == G3K_TMR_PAUSED)) {
        if (s_ctx.lap_stored > 0) {
            int move = s_ctx.lap_stored < G3K_TIMER_MAX_LAPS ? s_ctx.lap_stored : (G3K_TIMER_MAX_LAPS - 1);
            memmove(&s_ctx.laps_ms[1], &s_ctx.laps_ms[0], (size_t)move * sizeof(int64_t));
        }
        s_ctx.laps_ms[0] = s_ctx.elapsed_ms;
        s_ctx.lap_total++;
        if (s_ctx.lap_stored < G3K_TIMER_MAX_LAPS) s_ctx.lap_stored++;
    }
    svc_unlock();
}

bool g3k_timer_svc_get_alert(g3k_timer_alert_t *out)
{
    svc_lock();
    bool active = s_ctx.alert.active;
    if (out) *out = s_ctx.alert;
    svc_unlock();
    return active;
}

void g3k_timer_svc_dismiss(void)
{
    svc_lock();
    bool was_timer = s_ctx.alert.active && !s_ctx.alert.is_alarm;
    s_ctx.alert.active = false;
    if (was_timer || s_ctx.state == G3K_TMR_RINGING) {
        load_ready_defaults_locked(s_ctx.mode);
    }
    svc_unlock();
    hal_audio_stop_sfx();
}

void g3k_timer_svc_snooze_at(time_t wall_now, int minutes)
{
    if (minutes < 1) minutes = 5;
    if (minutes > 60) minutes = 60;
    svc_lock();
    if (s_ctx.alert.active && s_ctx.alert.is_alarm) {
        s_ctx.snooze_active     = true;
        s_ctx.snooze_fire_epoch = wall_now + (time_t)minutes * 60;
        s_ctx.snooze_ringtone   = s_ctx.alert.ringtone;
        snprintf(s_ctx.snooze_label, sizeof(s_ctx.snooze_label), "%.27s", s_ctx.alert.subtitle);
        s_ctx.alert.active      = false;
    }
    svc_unlock();
    hal_audio_stop_sfx();
}

void g3k_timer_svc_snooze(int minutes)
{
    g3k_timer_svc_snooze_at(time(NULL), minutes);
}

void g3k_timer_svc_cancel_snooze(void)
{
    svc_lock();
    s_ctx.snooze_active = false;
    svc_unlock();
}

bool g3k_timer_svc_has_snooze(void)
{
    svc_lock();
    bool s = s_ctx.snooze_active;
    svc_unlock();
    return s;
}

void g3k_timer_svc_notify_alarms_changed(void)
{
    svc_lock();
    for (int i = 0; i < G3K_MAX_ALARMS; i++) {
        s_ctx.alarm_last_key[i] = 0;
    }
    svc_unlock();
}

int g3k_timer_svc_enabled_alarm_count(void)
{
    int cnt = 0;
    g3k_state_lock();
    const g3k_state_t *st = g3k_state_get();
    for (size_t i = 0; i < st->alarm_count && i < G3K_MAX_ALARMS; i++) {
        if (st->alarms[i].enabled) cnt++;
    }
    g3k_state_unlock();
    return cnt;
}

bool g3k_timer_svc_get_next_alarm_at(time_t wall_now, g3k_next_alarm_t *out)
{
    if (out) memset(out, 0, sizeof(*out));
    struct tm tm_now = {0};
    localtime_r(&wall_now, &tm_now);
    int now_min = tm_now.tm_hour * 60 + tm_now.tm_min;
    int best_delta = 8 * 1440;
    g3k_next_alarm_t best = {0};

    svc_lock();
    if (s_ctx.snooze_active && s_ctx.snooze_fire_epoch > wall_now) {
        int diff_min = (int)((s_ctx.snooze_fire_epoch - wall_now + 59) / 60);
        if (diff_min < 1) diff_min = 1;
        struct tm tm_snz = {0};
        localtime_r(&s_ctx.snooze_fire_epoch, &tm_snz);
        best_delta         = diff_min;
        best.valid         = true;
        best.is_snooze     = true;
        best.hour          = (uint8_t)tm_snz.tm_hour;
        best.minute        = (uint8_t)tm_snz.tm_min;
        best.days_away     = diff_min / 1440;
        best.minutes_away  = diff_min;
        snprintf(best.label, sizeof(best.label), "%s", s_ctx.snooze_label);
    }
    svc_unlock();

    g3k_state_lock();
    const g3k_state_t *st = g3k_state_get();
    for (size_t i = 0; i < st->alarm_count && i < G3K_MAX_ALARMS; i++) {
        const g3k_alarm_t *al = &st->alarms[i];
        if (!al->enabled) continue;
        int al_min = (int)al->hour * 60 + (int)al->minute;

        for (int d = 0; d <= 7; d++) {
            int delta = d * 1440 + (al_min - now_min);
            if (delta <= 0) continue; /* Strictly in the future */
            int wday = (tm_now.tm_wday + d) % 7;
            if (al->repeat_mask != G3K_ALARM_REPEAT_ONCE &&
                !(al->repeat_mask & (1u << wday))) {
                continue;
            }
            if (delta < best_delta) {
                best_delta        = delta;
                best.valid        = true;
                best.is_snooze    = false;
                best.hour         = al->hour;
                best.minute       = al->minute;
                best.days_away    = d;
                best.minutes_away = delta;
                snprintf(best.label, sizeof(best.label), "%s", al->label);
            }
            break;
        }
    }
    g3k_state_unlock();

    if (out) *out = best;
    return best.valid;
}

bool g3k_timer_svc_get_next_alarm(g3k_next_alarm_t *out)
{
    return g3k_timer_svc_get_next_alarm_at(time(NULL), out);
}

void g3k_timer_svc_format_badge(char *out, size_t out_sz, g3k_timer_state_t *out_state)
{
    if (out && out_sz > 0) out[0] = '\0';
    if (out_state) *out_state = G3K_TMR_READY;

    g3k_timer_snap_t sn;
    g3k_timer_svc_get_snap(&sn);
    if (out_state) *out_state = sn.state;
    if (!out || out_sz == 0 || sn.state == G3K_TMR_READY) return;

    char dur[20];
    if (sn.mode == G3K_TMR_STOPWATCH) {
        g3k_timer_svc_format_duration((int32_t)(sn.elapsed_ms / 1000LL), dur, sizeof(dur));
        snprintf(out, out_sz, "SW %s", dur);
    } else {
        int32_t sec = (int32_t)((sn.rem_ms + 999LL) / 1000LL);
        g3k_timer_svc_format_duration(sec, dur, sizeof(dur));
        const char *pfx = "CD";
        if (sn.mode == G3K_TMR_POMODORO)      pfx = sn.in_work ? "PM" : "BK";
        else if (sn.mode == G3K_TMR_INTERVAL) pfx = sn.in_work ? "IN" : "RS";
        snprintf(out, out_sz, "%s %s", pfx, dur);
    }
}
