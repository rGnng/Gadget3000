#!/usr/bin/env python3
"""Host unit tests for global Timer & RTC Alarm service (main/core/timer_svc.c)."""

import os
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

HARNESS = r'''
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "core/sys_state.h"
#include "core/timer_svc.h"
#include "hal/hal_audio.h"
#include "hal/hal_power.h"

static g3k_state_t s_fake_state;
static int64_t     s_now_us = 1000000LL;
static int         s_wake_count = 0;
static int         s_save_count = 0;
static int         s_stop_sfx_count = 0;
static hal_sfx_t   s_last_sfx = HAL_SFX_COUNT;
static int         s_sfx_plays[HAL_SFX_COUNT];

int64_t g3k_test_now_us(void) { return s_now_us; }
void g3k_state_lock(void) {}
void g3k_state_unlock(void) {}
g3k_state_t *g3k_state_get(void) { return &s_fake_state; }
esp_err_t g3k_state_save_timer(void) { s_save_count++; return 0; }

bool hal_power_wake_if_asleep(void) { s_wake_count++; return true; }
void hal_audio_play_alarm(hal_sfx_t sfx) {
    s_last_sfx = sfx;
    if (sfx < HAL_SFX_COUNT) s_sfx_plays[sfx]++;
}
void hal_audio_stop_sfx(void) { s_stop_sfx_count++; }

static void reset_env(void) {
    memset(&s_fake_state, 0, sizeof(s_fake_state));
    s_fake_state.settings.timer_cd_sec      = 10;
    s_fake_state.settings.timer_pomo_work   = 1; /* 60s for test */
    s_fake_state.settings.timer_pomo_brk    = 1; /* 60s */
    s_fake_state.settings.timer_pomo_rounds = 2;
    s_fake_state.settings.timer_int_work    = 5;
    s_fake_state.settings.timer_int_rest    = 3;
    s_fake_state.settings.timer_int_rounds  = 2;
    s_fake_state.settings.timer_ringtone    = G3K_RING_CHIME;
    s_now_us = 1000000LL;
    s_wake_count = 0;
    s_save_count = 0;
    s_stop_sfx_count = 0;
    s_last_sfx = HAL_SFX_COUNT;
    memset(s_sfx_plays, 0, sizeof(s_sfx_plays));
    g3k_timer_svc_init();
}

static time_t make_utc_time(int y, int mo, int d, int hh, int mm, int ss) {
    struct tm t;
    memset(&t, 0, sizeof(t));
    t.tm_year = y - 1900;
    t.tm_mon  = mo - 1;
    t.tm_mday = d;
    t.tm_hour = hh;
    t.tm_min  = mm;
    t.tm_sec  = ss;
    return mktime(&t);
}

static void test_countdown_and_badge(void) {
    reset_env();
    char badge[32];
    g3k_timer_state_t st;
    g3k_timer_svc_format_badge(badge, sizeof(badge), &st);
    assert(st == G3K_TMR_READY && badge[0] == '\0');

    g3k_timer_svc_start(G3K_TMR_COUNTDOWN);
    s_now_us += 3000000LL; /* 3s */
    g3k_timer_svc_tick_at(s_now_us, 0);

    g3k_timer_svc_format_badge(badge, sizeof(badge), &st);
    assert(st == G3K_TMR_RUNNING);
    assert(strcmp(badge, "CD 00:07") == 0);

    /* Pause and verify time freezes */
    g3k_timer_svc_pause();
    s_now_us += 5000000LL;
    g3k_timer_svc_tick_at(s_now_us, 0);
    g3k_timer_svc_format_badge(badge, sizeof(badge), &st);
    assert(st == G3K_TMR_PAUSED);
    assert(strcmp(badge, "CD 00:07") == 0);

    /* Resume and finish */
    g3k_timer_svc_resume();
    s_now_us += 7000000LL;
    g3k_timer_svc_tick_at(s_now_us, 0);

    g3k_timer_alert_t al;
    assert(g3k_timer_svc_get_alert(&al) == true);
    assert(al.is_alarm == false);
    assert(strcmp(al.title, "COUNTDOWN DONE") == 0);
    assert(s_wake_count == 1);
    assert(s_sfx_plays[HAL_SFX_ALARM_CHIME] == 1);

    /* Repeat ringtone every 2.2s, stop audio after exactly 8 rings while alert stays visible */
    for (int i = 0; i < 12; i++) {
        s_now_us += 2300000LL;
        g3k_timer_svc_tick_at(s_now_us, 0);
    }
    assert(s_sfx_plays[HAL_SFX_ALARM_CHIME] == 8);
    assert(g3k_timer_svc_get_alert(&al) == true);

    /* Dismiss resets timer & stops audio */
    g3k_timer_svc_dismiss();
    assert(g3k_timer_svc_get_alert(&al) == false);
    assert(s_stop_sfx_count == 1);
    assert(g3k_timer_svc_is_active() == false);
}

static void test_pomodoro_and_interval(void) {
    reset_env();
    g3k_timer_svc_start(G3K_TMR_POMODORO);
    /* Advance 60s in 10s chunks -> enters BREAK 1/2 */
    for (int i = 0; i < 6; i++) {
        s_now_us += 10000000LL;
        g3k_timer_svc_tick_at(s_now_us, 0);
    }
    g3k_timer_snap_t sn;
    g3k_timer_svc_get_snap(&sn);
    assert(sn.state == G3K_TMR_RUNNING && !sn.in_work && sn.cur_round == 1);
    assert(s_sfx_plays[HAL_SFX_PHASE_REST] == 1);

    /* Skip phase -> WORK 2/2 */
    g3k_timer_svc_skip_phase();
    g3k_timer_svc_get_snap(&sn);
    assert(sn.in_work && sn.cur_round == 2);

    /* Test Interval with 3-2-1 warning ticks and no rest after final round */
    reset_env();
    g3k_timer_svc_start(G3K_TMR_INTERVAL);
    for (int s = 0; s < 5; s++) {
        s_now_us += 1000000LL;
        g3k_timer_svc_tick_at(s_now_us, 0);
    }
    assert(s_sfx_plays[HAL_SFX_TICK] >= 2);
    g3k_timer_svc_get_snap(&sn);
    assert(!sn.in_work && sn.cur_round == 1); /* REST 1/2 */

    /* Finish REST 1/2 (3s) -> WORK 2/2 */
    s_now_us += 3000000LL;
    g3k_timer_svc_tick_at(s_now_us, 0);
    g3k_timer_svc_get_snap(&sn);
    assert(sn.in_work && sn.cur_round == 2);

    /* Finish WORK 2/2 (5s) -> DONE immediately (no rest after last interval round) */
    s_now_us += 5000000LL;
    g3k_timer_svc_tick_at(s_now_us, 0);
    g3k_timer_alert_t al;
    assert(g3k_timer_svc_get_alert(&al) && strcmp(al.title, "INTERVAL DONE") == 0);
}

static void test_stopwatch_laps(void) {
    reset_env();
    g3k_timer_svc_start(G3K_TMR_STOPWATCH);
    s_now_us += 2500000LL;
    g3k_timer_svc_tick_at(s_now_us, 0);
    g3k_timer_svc_lap();
    s_now_us += 1500000LL;
    g3k_timer_svc_tick_at(s_now_us, 0);
    g3k_timer_svc_lap();

    g3k_timer_snap_t sn;
    g3k_timer_svc_get_snap(&sn);
    assert(sn.lap_total == 2 && sn.lap_stored == 2);
    assert(sn.laps_ms[0] == 4000 && sn.laps_ms[1] == 2500);
}

static void test_rtc_alarms_and_snooze(void) {
    reset_env();
    /* 2027-01-01 is Friday (tm_wday == 5) */
    /* Alarm 0: Weekdays 07:30 */
    s_fake_state.alarms[0] = (g3k_alarm_t){
        .enabled = true, .hour = 7, .minute = 30,
        .repeat_mask = G3K_ALARM_REPEAT_WEEKDAYS,
        .ringtone = G3K_RING_BELL,
        .label = "Workday",
    };
    /* Alarm 1: Once 08:00 */
    s_fake_state.alarms[1] = (g3k_alarm_t){
        .enabled = true, .hour = 8, .minute = 0,
        .repeat_mask = G3K_ALARM_REPEAT_ONCE,
        .ringtone = G3K_RING_PULSE,
        .label = "OneShot",
    };
    s_fake_state.alarm_count = 2;

    /* Next alarm at Fri 07:00 should be 07:30 Today */
    time_t t0 = make_utc_time(2027, 1, 1, 7, 0, 0);
    g3k_next_alarm_t na;
    assert(g3k_timer_svc_get_next_alarm_at(t0, &na));
    assert(na.hour == 7 && na.minute == 30 && na.days_away == 0 && !na.is_snooze);

    /* Tick at Fri 07:30:00 -> fires Alarm 0 */
    time_t t_fire = make_utc_time(2027, 1, 1, 7, 30, 0);
    s_now_us += 1000000LL;
    g3k_timer_svc_tick_at(s_now_us, t_fire);
    g3k_timer_alert_t al;
    assert(g3k_timer_svc_get_alert(&al) && al.is_alarm);
    assert(strcmp(al.title, "ALARM 07:30") == 0);
    assert(strcmp(al.subtitle, "Workday") == 0);
    assert(s_sfx_plays[HAL_SFX_ALARM_BELL] == 1);

    /* Dismiss and tick again in the same minute (07:30:20) -> must NOT double-fire */
    g3k_timer_svc_dismiss();
    s_now_us += 20000000LL;
    g3k_timer_svc_tick_at(s_now_us, t_fire + 20);
    assert(g3k_timer_svc_get_alert(&al) == false);

    /* Tick at Fri 08:00:00 -> fires OneShot Alarm 1 and auto-disables + saves */
    time_t t_once = make_utc_time(2027, 1, 1, 8, 0, 0);
    s_now_us += 1000000LL;
    g3k_timer_svc_tick_at(s_now_us, t_once);
    assert(g3k_timer_svc_get_alert(&al) && al.is_alarm);
    assert(strcmp(al.title, "ALARM 08:00") == 0);
    assert(s_fake_state.alarms[1].enabled == false);
    assert(s_save_count == 1);

    /* Snooze for 5 minutes -> next alarm is Snooze at 08:05 */
    g3k_timer_svc_snooze_at(t_once, 5);
    assert(g3k_timer_svc_has_snooze());
    assert(g3k_timer_svc_get_next_alarm_at(t_once + 60, &na));
    assert(na.is_snooze && na.hour == 8 && na.minute == 5);

    /* Tick at 08:05:00 -> snooze triggers */
    s_now_us += 1000000LL;
    g3k_timer_svc_tick_at(s_now_us, t_once + 300);
    assert(g3k_timer_svc_get_alert(&al) && al.is_alarm);
    assert(!g3k_timer_svc_has_snooze());
    g3k_timer_svc_dismiss();

    /* Saturday 07:30 -> Weekdays alarm must NOT fire, next alarm is Monday (days_away == 2) */
    time_t t_sat = make_utc_time(2027, 1, 2, 7, 30, 0);
    s_now_us += 1000000LL;
    g3k_timer_svc_tick_at(s_now_us, t_sat);
    assert(g3k_timer_svc_get_alert(&al) == false);
    assert(g3k_timer_svc_get_next_alarm_at(t_sat, &na));
    assert(na.hour == 7 && na.minute == 30 && na.days_away == 2);
}

int main(void) {
    setenv("TZ", "UTC0", 1);
    tzset();
    test_countdown_and_badge();
    test_pomodoro_and_interval();
    test_stopwatch_laps();
    test_rtc_alarms_and_snooze();
    printf("ALL timer_svc tests passed!\n");
    return 0;
}
'''

def main():
    with tempfile.TemporaryDirectory() as tmp:
        tdir = Path(tmp)
        (tdir / "esp_err.h").write_text("#pragma once\ntypedef int esp_err_t;\n")
        (tdir / "harness.c").write_text(HARNESS)
        exe = tdir / "test_timer"
        cmd = [
            "cc", "-std=gnu11", "-Wall", "-Wextra", "-Werror",
            "-DG3K_HOST_TEST",
            f"-I{tdir}", f"-I{ROOT / 'main'}",
            str(ROOT / "main/core/timer_svc.c"),
            str(tdir / "harness.c"),
            "-o", str(exe),
        ]
        subprocess.run(cmd, check=True)
        res = subprocess.run([str(exe)], check=True, text=True, capture_output=True)
        print(res.stdout.strip())

    # Quick static sanity check on config persistence & shell integration
    sd_cfg = (ROOT / "main/core/sd_config.c").read_text()
    assert '"timer"' in sd_cfg and '"alarms"' in sd_cfg and '"world_clocks"' in sd_cfg, "sd_config.c missing persistence"
    shell = (ROOT / "main/ui/ui_shell.c").read_text()
    assert all(k in shell for k in ("G3K_APP_TIMER", "G3K_APP_ALARM", "G3K_APP_WORLDCLOCK", "sync_timer_alert_overlay"))
    launcher = (ROOT / "main/ui/ui_launcher.c").read_text()
    assert all(k in launcher for k in ("SUB_ACT_UTIL_TIMER", "SUB_ACT_UTIL_ALARM", "SUB_ACT_UTIL_WORLDCLOCK", '"Alarm Clock"', '"World Clock"'))
    print("Static wiring checks passed!")

if __name__ == "__main__":
    main()
