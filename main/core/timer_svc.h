#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>
#include "core/sys_state.h"

#ifdef __cplusplus
extern "C" {
#endif

#define G3K_TIMER_MAX_LAPS 12

typedef enum {
    G3K_TMR_COUNTDOWN = 0,
    G3K_TMR_POMODORO  = 1,
    G3K_TMR_INTERVAL  = 2,
    G3K_TMR_STOPWATCH = 3,
} g3k_timer_mode_t;

typedef enum {
    G3K_TMR_READY   = 0,
    G3K_TMR_RUNNING = 1,
    G3K_TMR_PAUSED  = 2,
    G3K_TMR_RINGING = 3,
} g3k_timer_state_t;

typedef struct {
    g3k_timer_mode_t  mode;
    g3k_timer_state_t state;
    bool              in_work;          /* Pomodoro / Interval: true=WORK, false=BREAK/REST */
    int32_t           cur_round;        /* 1-based current round */
    int32_t           total_rounds;
    int64_t           rem_ms;           /* Countdown / Pomodoro / Interval remaining ms */
    int64_t           phase_total_ms;   /* Total ms of current phase (for progress bar) */
    int64_t           elapsed_ms;       /* Stopwatch elapsed ms */
    int64_t           laps_ms[G3K_TIMER_MAX_LAPS];
    int               lap_total;        /* Total laps recorded (1-based index of laps_ms[0]) */
    int               lap_stored;       /* Number of valid entries in laps_ms[] */
} g3k_timer_snap_t;

typedef struct {
    bool             active;            /* Global ringing / completion overlay active */
    bool             is_alarm;          /* true = RTC alarm or snooze, false = timer finished */
    g3k_timer_mode_t mode;
    uint8_t          ringtone;
    char             title[40];
    char             subtitle[48];
    uint32_t         seq;               /* Monotonic alert counter */
} g3k_timer_alert_t;

typedef struct {
    bool    valid;
    bool    is_snooze;
    uint8_t hour;
    uint8_t minute;
    int     days_away;                  /* 0=Today, 1=Tomorrow, 2..7 */
    int     minutes_away;
    char    label[28];
} g3k_next_alarm_t;

/* Initialize background global timer & RTC alarm task (safe to call once at boot). */
void g3k_timer_svc_init(void);

/* Deterministic step helper (also used by host unit tests). */
void g3k_timer_svc_tick_at(int64_t now_us, time_t wall_now);

/* Active timer snapshot & controls */
void g3k_timer_svc_get_snap(g3k_timer_snap_t *out);
bool g3k_timer_svc_is_active(void); /* RUNNING, PAUSED, or RINGING */

void g3k_timer_svc_start(g3k_timer_mode_t mode);
void g3k_timer_svc_toggle(g3k_timer_mode_t mode);
void g3k_timer_svc_pause(void);
void g3k_timer_svc_resume(void);
void g3k_timer_svc_reset(g3k_timer_mode_t mode);
void g3k_timer_svc_skip_phase(void);
void g3k_timer_svc_lap(void);

/* Global alert (alarm / finished timer) controls */
bool g3k_timer_svc_get_alert(g3k_timer_alert_t *out);
void g3k_timer_svc_dismiss(void);
void g3k_timer_svc_snooze_at(time_t wall_now, int minutes);
void g3k_timer_svc_snooze(int minutes);
void g3k_timer_svc_cancel_snooze(void);
bool g3k_timer_svc_has_snooze(void);

/* RTC Alarm helpers */
bool g3k_timer_svc_get_next_alarm_at(time_t wall_now, g3k_next_alarm_t *out);
bool g3k_timer_svc_get_next_alarm(g3k_next_alarm_t *out);
int  g3k_timer_svc_enabled_alarm_count(void);
void g3k_timer_svc_notify_alarms_changed(void);

/* Formatting & ringtone utilities */
const char *g3k_timer_svc_ringtone_name(uint8_t ringtone);
void        g3k_timer_svc_play_ringtone(uint8_t ringtone);
void        g3k_timer_svc_format_repeat(uint8_t mask, char *out, size_t out_sz);
void        g3k_timer_svc_format_duration(int32_t sec, char *out, size_t out_sz);
void        g3k_timer_svc_format_badge(char *out, size_t out_sz, g3k_timer_state_t *out_state);

#ifdef __cplusplus
}
#endif
