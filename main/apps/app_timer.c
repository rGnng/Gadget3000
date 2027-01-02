#include "apps/app_timer.h"
#include "core/timer_svc.h"
#include "core/sys_state.h"
#include "core/fonts.h"
#include "core/theme.h"
#include "ui/ui_shell.h"
#include "hal/hal_audio.h"
#include "hal/hal_input.h"
#include "app_config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TMR_BAR_W        820
#define TMR_MAX_VIS_LAPS 5

static const char *const k_tab_names[APP_TIMER_TAB_COUNT] = {
    "Countdown", "Pomodoro", "Interval", "Stopwatch",
};
static const char k_tab_keys[APP_TIMER_TAB_COUNT] = { '1', '2', '3', '4' };

static lv_obj_t   *s_root        = NULL;
static lv_obj_t   *s_tabs[APP_TIMER_TAB_COUNT];
static lv_obj_t   *s_tab_k[APP_TIMER_TAB_COUNT];
static lv_obj_t   *s_tab_n[APP_TIMER_TAB_COUNT];
static lv_obj_t   *s_stage       = NULL;
static lv_obj_t   *s_meta_l      = NULL;
static lv_obj_t   *s_meta_r      = NULL;
static lv_obj_t   *s_hero_box    = NULL;
static lv_obj_t   *s_hero_lbl    = NULL;
static lv_obj_t   *s_prog_bar    = NULL;
static lv_obj_t   *s_bottom      = NULL;

/* Pomodoro / Interval 3 parameter cells */
static lv_obj_t   *s_pcells[3];
static lv_obj_t   *s_plbls[3];

/* Stopwatch 5 lap rows (left: L#, mid: total, right: +split) */
static lv_obj_t   *s_lap_rows[TMR_MAX_VIS_LAPS];
static lv_obj_t   *s_lap_l[TMR_MAX_VIS_LAPS];
static lv_obj_t   *s_lap_m[TMR_MAX_VIS_LAPS];
static lv_obj_t   *s_lap_r[TMR_MAX_VIS_LAPS];

static lv_font_t  *s_hero_font   = NULL;
static lv_timer_t *s_ui_timer    = NULL;

static app_timer_tab_t s_next_tab = APP_TIMER_TAB_COUNTDOWN;
static bool            s_has_next = false;
static app_timer_tab_t s_tab      = APP_TIMER_TAB_COUNTDOWN;
static int             s_col      = 0; /* 0..2 for Pomodoro / Interval */
static bool            s_edit_cd  = false;
static char            s_typing[8] = "";

static void build_stage(void);
static void refresh_ui(void);
static void update_tab_styles(void);
static void update_hints(void);

static int32_t clamp_i32(int32_t v, int32_t lo, int32_t hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static void cycle_tone(int dir)
{
    g3k_state_lock();
    int rt = (int)g3k_state_get()->settings.timer_ringtone;
    rt = (rt + dir + G3K_RING_COUNT) % G3K_RING_COUNT;
    g3k_state_get()->settings.timer_ringtone = (uint8_t)rt;
    g3k_state_unlock();
    g3k_state_save_timer();
    if (rt == G3K_RING_SILENT) hal_audio_play(HAL_SFX_NAV);
    else                       g3k_timer_svc_play_ringtone((uint8_t)rt);
    refresh_ui();
}

static void adjust_cd(int32_t delta)
{
    g3k_timer_snap_t sn;
    g3k_timer_svc_get_snap(&sn);
    if (sn.mode == G3K_TMR_COUNTDOWN && sn.state == G3K_TMR_RUNNING) return;

    g3k_state_lock();
    int32_t v = clamp_i32(g3k_state_get()->settings.timer_cd_sec + delta, 5, 35999);
    g3k_state_get()->settings.timer_cd_sec = v;
    g3k_state_unlock();
    g3k_state_save_timer();

    if (sn.mode == G3K_TMR_COUNTDOWN) {
        g3k_timer_svc_reset(G3K_TMR_COUNTDOWN);
    }
    hal_audio_play(HAL_SFX_NAV);
    refresh_ui();
}

static void commit_cd_typing(void)
{
    if (s_typing[0]) {
        char pad[5] = "0000";
        size_t len = strlen(s_typing);
        if (len > 4) len = 4;
        memcpy(pad + (4 - len), s_typing, len);
        int mm = (pad[0] - '0') * 10 + (pad[1] - '0');
        int ss = (pad[2] - '0') * 10 + (pad[3] - '0');
        int32_t sec = clamp_i32(mm * 60 + ss, 5, 35999);
        g3k_state_lock();
        g3k_state_get()->settings.timer_cd_sec = sec;
        g3k_state_unlock();
        g3k_state_save_timer();
    }
    s_edit_cd = false;
    s_typing[0] = '\0';
    g3k_timer_svc_start(G3K_TMR_COUNTDOWN);
    hal_audio_play(HAL_SFX_CONFIRM);
    refresh_ui();
    update_hints();
}

static void adjust_cycle_param(bool is_pomo, int col, int dir)
{
    g3k_timer_mode_t mode = is_pomo ? G3K_TMR_POMODORO : G3K_TMR_INTERVAL;
    g3k_timer_snap_t sn;
    g3k_timer_svc_get_snap(&sn);
    if (sn.mode == mode && sn.state == G3K_TMR_RUNNING) return;

    g3k_state_lock();
    g3k_sys_settings_t *cfg = &g3k_state_get()->settings;
    if (is_pomo) {
        if (col == 0)      cfg->timer_pomo_work   = clamp_i32(cfg->timer_pomo_work + dir * 5, 5, 60);
        else if (col == 1) cfg->timer_pomo_brk    = clamp_i32(cfg->timer_pomo_brk + dir, 1, 30);
        else               cfg->timer_pomo_rounds = clamp_i32(cfg->timer_pomo_rounds + dir, 1, 8);
    } else {
        if (col == 0)      cfg->timer_int_work   = clamp_i32(cfg->timer_int_work + dir * 5, 5, 300);
        else if (col == 1) cfg->timer_int_rest   = clamp_i32(cfg->timer_int_rest + dir * 5, 0, 180);
        else               cfg->timer_int_rounds = clamp_i32(cfg->timer_int_rounds + dir, 1, 30);
    }
    g3k_state_unlock();
    g3k_state_save_timer();

    if (sn.mode == mode && sn.state == G3K_TMR_READY) {
        g3k_timer_svc_reset(mode);
    }
    hal_audio_play(HAL_SFX_NAV);
    refresh_ui();
}

static void switch_tab(app_timer_tab_t nt)
{
    s_tab = nt;
    s_col = 0;
    s_edit_cd = false;
    s_typing[0] = '\0';
    hal_audio_play(HAL_SFX_NAV);
    update_tab_styles();
    build_stage();
    refresh_ui();
    update_hints();
}

/* ==================== TOUCH EVENTS ==================== */
static void on_tab_click(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    if (idx >= 0 && idx < APP_TIMER_TAB_COUNT && (app_timer_tab_t)idx != s_tab) {
        switch_tab((app_timer_tab_t)idx);
    }
}

static void on_tone_click(lv_event_t *e)
{
    (void)e;
    if (s_tab != APP_TIMER_TAB_STOPWATCH) {
        cycle_tone(1);
    }
}

static void on_hero_click(lv_event_t *e)
{
    (void)e;
    if (s_edit_cd) {
        commit_cd_typing();
        return;
    }
    hal_audio_play(HAL_SFX_CONFIRM);
    g3k_timer_svc_toggle((g3k_timer_mode_t)s_tab);
    refresh_ui();
}

static void on_pcell_click(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    if (idx < 0 || idx > 2) return;
    if (s_col == idx) {
        adjust_cycle_param(s_tab == APP_TIMER_TAB_POMODORO, idx, 1);
    } else {
        s_col = idx;
        hal_audio_play(HAL_SFX_NAV);
        refresh_ui();
    }
}

static void on_lap_area_click(lv_event_t *e)
{
    (void)e;
    if (s_tab != APP_TIMER_TAB_STOPWATCH) return;
    g3k_timer_snap_t sn;
    g3k_timer_svc_get_snap(&sn);
    if (sn.mode == G3K_TMR_STOPWATCH && sn.state != G3K_TMR_READY) {
        hal_audio_play(HAL_SFX_NAV);
        g3k_timer_svc_lap();
        refresh_ui();
    }
}

/* ==================== UI BUILD ==================== */
static void update_tab_styles(void)
{
    for (int i = 0; i < APP_TIMER_TAB_COUNT; i++) {
        if (!s_tabs[i]) continue;
        bool on = ((int)s_tab == i);
        lv_obj_set_style_bg_color(s_tabs[i], on ? G3K_COL_FOCUS_BG : G3K_COL_BG, 0);
        lv_obj_set_style_text_color(s_tab_k[i], on ? G3K_COL_FOCUS_MUTED : G3K_COL_TEXT_DIM, 0);
        lv_obj_set_style_text_color(s_tab_n[i], on ? G3K_COL_FOCUS_FG : G3K_COL_TEXT_MUTED, 0);
    }
}

static void build_stage(void)
{
    if (!s_stage) return;
    lv_obj_clean(s_stage);
    s_meta_l = s_meta_r = s_hero_box = s_hero_lbl = s_prog_bar = s_bottom = NULL;
    memset(s_pcells, 0, sizeof(s_pcells));
    memset(s_plbls, 0, sizeof(s_plbls));
    memset(s_lap_rows, 0, sizeof(s_lap_rows));
    memset(s_lap_l, 0, sizeof(s_lap_l));
    memset(s_lap_m, 0, sizeof(s_lap_m));
    memset(s_lap_r, 0, sizeof(s_lap_r));

    const g3k_fonts_t *f = g3k_fonts_get();
    bool is_sw = (s_tab == APP_TIMER_TAB_STOPWATCH);

    /* Top-left phase & top-right tone (floating cleanly, zero clutter) */
    s_meta_l = lv_label_create(s_stage);
    lv_label_set_text(s_meta_l, "");
    lv_obj_set_style_text_font(s_meta_l, f->mono_md, 0);
    lv_obj_set_style_text_color(s_meta_l, G3K_COL_TEXT_MUTED, 0);
    lv_obj_add_flag(s_meta_l, LV_OBJ_FLAG_IGNORE_LAYOUT);
    lv_obj_align(s_meta_l, LV_ALIGN_TOP_LEFT, 36, 20);

    s_meta_r = lv_label_create(s_stage);
    lv_label_set_text(s_meta_r, "");
    lv_obj_set_style_text_font(s_meta_r, f->mono_md, 0);
    lv_obj_set_style_text_color(s_meta_r, G3K_COL_TEXT_MUTED, 0);
    lv_obj_add_flag(s_meta_r, LV_OBJ_FLAG_IGNORE_LAYOUT | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_align(s_meta_r, LV_ALIGN_TOP_RIGHT, -36, 20);
    lv_obj_add_event_cb(s_meta_r, on_tone_click, LV_EVENT_CLICKED, NULL);

    /* Stage vertical alignment: Stopwatch fixed top anchor so laps never shift digits;
     * Countdown / Pomodoro / Interval cleanly centered vertically! */
    if (is_sw) {
        lv_obj_set_flex_align(s_stage, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_top(s_stage, 102, 0);
    } else {
        lv_obj_set_flex_align(s_stage, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_top(s_stage, 0, 0);
    }

    /* Clickable giant hero clock container */
    s_hero_box = lv_obj_create(s_stage);
    lv_obj_set_size(s_hero_box, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_remove_flag(s_hero_box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_hero_box, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_bg_opa(s_hero_box, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_side(s_hero_box, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_color(s_hero_box, G3K_COL_FOCUS_BG, 0);
    lv_obj_set_style_border_width(s_hero_box, 0, 0);
    lv_obj_set_style_radius(s_hero_box, 0, 0);
    lv_obj_set_style_pad_all(s_hero_box, 0, 0);
    lv_obj_add_event_cb(s_hero_box, on_hero_click, LV_EVENT_CLICKED, NULL);

    s_hero_lbl = lv_label_create(s_hero_box);
    lv_label_set_text(s_hero_lbl, "05:00");
    lv_obj_set_style_text_font(s_hero_lbl, s_hero_font ? s_hero_font : f->ui_xl, 0);
    lv_obj_set_style_text_color(s_hero_lbl, G3K_COL_TEXT, 0);
    lv_obj_add_flag(s_hero_lbl, LV_OBJ_FLAG_EVENT_BUBBLE);

    /* 820px crisp square 4px progress bar */
    s_prog_bar = lv_bar_create(s_stage);
    lv_obj_set_size(s_prog_bar, TMR_BAR_W, 4);
    lv_bar_set_range(s_prog_bar, 0, 1000);
    lv_bar_set_value(s_prog_bar, 1000, LV_ANIM_OFF);
    lv_obj_set_style_margin_top(s_prog_bar, 24, 0);
    lv_obj_set_style_radius(s_prog_bar, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(s_prog_bar, 0, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(s_prog_bar, G3K_COL_BORDER, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_prog_bar, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_prog_bar, G3K_COL_ACCENT, LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(s_prog_bar, LV_OPA_COVER, LV_PART_INDICATOR);

    if (s_tab == APP_TIMER_TAB_POMODORO || s_tab == APP_TIMER_TAB_INTERVAL) {
        s_bottom = lv_obj_create(s_stage);
        lv_obj_set_size(s_bottom, TMR_BAR_W, 54);
        lv_obj_remove_flag(s_bottom, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_style_margin_top(s_bottom, 34, 0);
        lv_obj_set_style_bg_opa(s_bottom, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(s_bottom, 0, 0);
        lv_obj_set_style_pad_all(s_bottom, 0, 0);
        lv_obj_set_flex_flow(s_bottom, LV_FLEX_FLOW_ROW);
        lv_obj_set_style_pad_column(s_bottom, 12, 0);

        for (int i = 0; i < 3; i++) {
            lv_obj_t *c = lv_obj_create(s_bottom);
            lv_obj_set_height(c, 52);
            lv_obj_set_flex_grow(c, 1);
            lv_obj_remove_flag(c, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_add_flag(c, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_set_style_bg_color(c, G3K_COL_BG, 0);
            lv_obj_set_style_bg_opa(c, LV_OPA_COVER, 0);
            lv_obj_set_style_border_color(c, G3K_COL_BORDER, 0);
            lv_obj_set_style_border_width(c, 1, 0);
            lv_obj_set_style_radius(c, 0, 0);
            lv_obj_set_style_pad_all(c, 0, 0);
            lv_obj_add_event_cb(c, on_pcell_click, LV_EVENT_CLICKED, (void *)(intptr_t)i);
            s_pcells[i] = c;

            lv_obj_t *l = lv_label_create(c);
            lv_label_set_text(l, "");
            lv_obj_set_style_text_font(l, f->mono_md, 0);
            lv_obj_set_style_text_color(l, G3K_COL_TEXT_MUTED, 0);
            lv_obj_center(l);
            lv_obj_add_flag(l, LV_OBJ_FLAG_EVENT_BUBBLE);
            s_plbls[i] = l;
        }
    } else if (s_tab == APP_TIMER_TAB_STOPWATCH) {
        s_bottom = lv_obj_create(s_stage);
        lv_obj_set_size(s_bottom, TMR_BAR_W, TMR_MAX_VIS_LAPS * 38 + 2);
        lv_obj_remove_flag(s_bottom, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(s_bottom, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_margin_top(s_bottom, 30, 0);
        lv_obj_set_style_bg_opa(s_bottom, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(s_bottom, 0, 0);
        lv_obj_set_style_pad_all(s_bottom, 0, 0);
        lv_obj_set_flex_flow(s_bottom, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_pad_row(s_bottom, 0, 0);
        lv_obj_add_event_cb(s_bottom, on_lap_area_click, LV_EVENT_CLICKED, NULL);

        for (int i = 0; i < TMR_MAX_VIS_LAPS; i++) {
            lv_obj_t *r = lv_obj_create(s_bottom);
            lv_obj_set_size(r, TMR_BAR_W, 38);
            lv_obj_remove_flag(r, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_add_flag(r, LV_OBJ_FLAG_EVENT_BUBBLE);
            lv_obj_set_style_bg_opa(r, LV_OPA_TRANSP, 0);
            lv_obj_set_style_border_side(r, i == 0 ? (LV_BORDER_SIDE_TOP | LV_BORDER_SIDE_BOTTOM) : LV_BORDER_SIDE_BOTTOM, 0);
            lv_obj_set_style_border_color(r, G3K_COL_BORDER, 0);
            lv_obj_set_style_border_width(r, 1, 0);
            lv_obj_set_style_radius(r, 0, 0);
            lv_obj_set_style_pad_hor(r, 4, 0);
            lv_obj_set_style_pad_ver(r, 0, 0);
            lv_obj_add_flag(r, LV_OBJ_FLAG_HIDDEN);
            s_lap_rows[i] = r;

            s_lap_l[i] = lv_label_create(r);
            lv_obj_set_style_text_font(s_lap_l[i], f->mono_sm, 0);
            lv_obj_set_style_text_color(s_lap_l[i], i == 0 ? G3K_COL_TEXT : G3K_COL_TEXT_MUTED, 0);
            lv_obj_align(s_lap_l[i], LV_ALIGN_LEFT_MID, 0, 0);

            s_lap_m[i] = lv_label_create(r);
            lv_obj_set_style_text_font(s_lap_m[i], f->mono_sm, 0);
            lv_obj_set_style_text_color(s_lap_m[i], i == 0 ? G3K_COL_TEXT : G3K_COL_TEXT_MUTED, 0);
            lv_obj_align(s_lap_m[i], LV_ALIGN_CENTER, 0, 0);

            s_lap_r[i] = lv_label_create(r);
            lv_obj_set_style_text_font(s_lap_r[i], f->mono_sm, 0);
            lv_obj_set_style_text_color(s_lap_r[i], G3K_COL_TEXT_DIM, 0);
            lv_obj_align(s_lap_r[i], LV_ALIGN_RIGHT_MID, 0, 0);
        }
    }
}

static void refresh_ui(void)
{
    if (!s_root || !s_hero_lbl) return;

    g3k_timer_snap_t sn;
    g3k_timer_svc_get_snap(&sn);

    g3k_state_lock();
    const g3k_sys_settings_t cfg = g3k_state_get()->settings;
    g3k_state_unlock();

    bool owns = (sn.state != G3K_TMR_READY && (int)sn.mode == (int)s_tab);
    g3k_timer_state_t vis_st = owns ? sn.state : G3K_TMR_READY;

    char digits[24] = "00:00";
    char ml[32] = "";
    char mr[24] = "";
    int32_t prog = 1000;
    lv_color_t txt_col = G3K_COL_TEXT;
    lv_color_t bar_col = G3K_COL_ACCENT;

    if (s_tab != APP_TIMER_TAB_STOPWATCH) {
        snprintf(mr, sizeof(mr), "%s", g3k_timer_svc_ringtone_name(cfg.timer_ringtone));
    }

    if (s_tab == APP_TIMER_TAB_COUNTDOWN) {
        if (s_edit_cd) {
            char pad[5] = "0000";
            size_t len = strlen(s_typing);
            if (len > 4) len = 4;
            memcpy(pad + (4 - len), s_typing, len);
            snprintf(digits, sizeof(digits), "%c%c:%c%c", pad[0], pad[1], pad[2], pad[3]);
            snprintf(ml, sizeof(ml), "MM:SS");
        } else {
            int32_t sec = owns ? (int32_t)((sn.rem_ms + 999LL) / 1000LL) : cfg.timer_cd_sec;
            g3k_timer_svc_format_duration(sec, digits, sizeof(digits));
        }
        if (owns && sn.phase_total_ms > 0) {
            prog = (int32_t)((sn.rem_ms * 1000LL) / sn.phase_total_ms);
        }
    } else if (s_tab == APP_TIMER_TAB_POMODORO || s_tab == APP_TIMER_TAB_INTERVAL) {
        bool is_pomo = (s_tab == APP_TIMER_TAB_POMODORO);
        int32_t def_sec = is_pomo ? (cfg.timer_pomo_work * 60) : cfg.timer_int_work;
        int32_t sec = owns ? (int32_t)((sn.rem_ms + 999LL) / 1000LL) : def_sec;
        g3k_timer_svc_format_duration(sec, digits, sizeof(digits));
        if (owns && sn.phase_total_ms > 0) {
            prog = (int32_t)((sn.rem_ms * 1000LL) / sn.phase_total_ms);
        }
        if (owns) {
            snprintf(ml, sizeof(ml), "%s  %ld/%ld",
                     sn.in_work ? "WORK" : (is_pomo ? "BREAK" : "REST"),
                     (long)sn.cur_round, (long)sn.total_rounds);
            if (!sn.in_work && vis_st == G3K_TMR_RUNNING) {
                txt_col = G3K_COL_SUCCESS;
                bar_col = G3K_COL_SUCCESS;
            }
        }
        char cell_txt[3][24];
        if (is_pomo) {
            snprintf(cell_txt[0], sizeof(cell_txt[0]), "Work  %ldm",   (long)cfg.timer_pomo_work);
            snprintf(cell_txt[1], sizeof(cell_txt[1]), "Break  %ldm",  (long)cfg.timer_pomo_brk);
            snprintf(cell_txt[2], sizeof(cell_txt[2]), "Rounds  %ld",  (long)cfg.timer_pomo_rounds);
        } else {
            snprintf(cell_txt[0], sizeof(cell_txt[0]), "Work  %lds",   (long)cfg.timer_int_work);
            snprintf(cell_txt[1], sizeof(cell_txt[1]), "Rest  %lds",   (long)cfg.timer_int_rest);
            snprintf(cell_txt[2], sizeof(cell_txt[2]), "Rounds  %ld",  (long)cfg.timer_int_rounds);
        }
        for (int i = 0; i < 3; i++) {
            if (!s_pcells[i] || !s_plbls[i]) continue;
            if (strcmp(lv_label_get_text(s_plbls[i]), cell_txt[i]) != 0) {
                lv_label_set_text(s_plbls[i], cell_txt[i]);
            }
            bool foc = (vis_st != G3K_TMR_RUNNING && s_col == i);
            lv_obj_set_style_bg_color(s_pcells[i], foc ? G3K_COL_FOCUS_BG : G3K_COL_BG, 0);
            lv_obj_set_style_border_color(s_pcells[i], foc ? G3K_COL_FOCUS_BG : G3K_COL_BORDER, 0);
            lv_obj_set_style_text_color(s_plbls[i], foc ? G3K_COL_FOCUS_FG : G3K_COL_TEXT_MUTED, 0);
        }
    } else {
        int64_t ems = owns ? sn.elapsed_ms : 0;
        int32_t tot = (int32_t)(ems / 1000LL);
        int32_t tenth = (int32_t)((ems / 100LL) % 10LL);
        int32_t hh = tot / 3600;
        int32_t mm = (tot % 3600) / 60;
        int32_t ss = tot % 60;
        if (hh > 0) snprintf(digits, sizeof(digits), "%ld:%02ld:%02ld.%ld", (long)hh, (long)mm, (long)ss, (long)tenth);
        else        snprintf(digits, sizeof(digits), "%02ld:%02ld.%ld", (long)mm, (long)ss, (long)tenth);
        prog = (int32_t)(((ems % 60000LL) * 1000LL) / 60000LL);

        int show = owns ? sn.lap_stored : 0;
        if (show > TMR_MAX_VIS_LAPS) show = TMR_MAX_VIS_LAPS;
        for (int i = 0; i < TMR_MAX_VIS_LAPS; i++) {
            if (!s_lap_rows[i]) continue;
            if (i < show) {
                int64_t lm = sn.laps_ms[i];
                int64_t prev = (i + 1 < sn.lap_stored) ? sn.laps_ms[i + 1] : 0;
                int64_t diff = lm - prev;
                char bl[16], bm[24], br[24];
                snprintf(bl, sizeof(bl), "L%d", sn.lap_total - i);
                snprintf(bm, sizeof(bm), "%02ld:%02ld.%ld",
                         (long)(lm / 60000LL), (long)((lm / 1000LL) % 60LL), (long)((lm / 100LL) % 10LL));
                snprintf(br, sizeof(br), "+%02ld:%02ld.%ld",
                         (long)(diff / 60000LL), (long)((diff / 1000LL) % 60LL), (long)((diff / 100LL) % 10LL));
                if (strcmp(lv_label_get_text(s_lap_l[i]), bl) != 0) lv_label_set_text(s_lap_l[i], bl);
                if (strcmp(lv_label_get_text(s_lap_m[i]), bm) != 0) lv_label_set_text(s_lap_m[i], bm);
                if (strcmp(lv_label_get_text(s_lap_r[i]), br) != 0) lv_label_set_text(s_lap_r[i], br);
                lv_obj_remove_flag(s_lap_rows[i], LV_OBJ_FLAG_HIDDEN);
            } else {
                lv_obj_add_flag(s_lap_rows[i], LV_OBJ_FLAG_HIDDEN);
            }
        }
    }

    if (vis_st == G3K_TMR_PAUSED) {
        txt_col = G3K_COL_WARN;
        bar_col = G3K_COL_WARN;
    } else if (vis_st == G3K_TMR_RINGING) {
        txt_col = G3K_COL_DANGER;
        bar_col = G3K_COL_DANGER;
    }

    if (prog < 0) prog = 0;
    if (prog > 1000) prog = 1000;

    if (strcmp(lv_label_get_text(s_hero_lbl), digits) != 0) lv_label_set_text(s_hero_lbl, digits);
    lv_obj_set_style_text_color(s_hero_lbl, txt_col, 0);
    if (s_hero_box) {
        lv_obj_set_style_border_width(s_hero_box, (s_tab == APP_TIMER_TAB_COUNTDOWN && s_edit_cd) ? 4 : 0, 0);
    }
    if (s_meta_l && strcmp(lv_label_get_text(s_meta_l), ml) != 0) lv_label_set_text(s_meta_l, ml);
    if (s_meta_r && strcmp(lv_label_get_text(s_meta_r), mr) != 0) lv_label_set_text(s_meta_r, mr);
    if (s_prog_bar) {
        bool show_bar = (vis_st != G3K_TMR_READY);
        lv_obj_set_style_opa(s_prog_bar, show_bar ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
        if (show_bar) {
            lv_bar_set_value(s_prog_bar, prog, LV_ANIM_OFF);
            lv_obj_set_style_bg_color(s_prog_bar, bar_col, LV_PART_INDICATOR);
        }
    }
    static int s_last_vis_st = -1;
    static int s_last_hint_tab = -1;
    static bool s_last_edit_cd = false;
    if ((int)vis_st != s_last_vis_st || (int)s_tab != s_last_hint_tab || s_edit_cd != s_last_edit_cd) {
        s_last_vis_st   = (int)vis_st;
        s_last_hint_tab = (int)s_tab;
        s_last_edit_cd  = s_edit_cd;
        update_hints();
    }
}

static void update_hints(void)
{
    g3k_timer_snap_t sn;
    g3k_timer_svc_get_snap(&sn);
    bool matching = (sn.mode == (g3k_timer_mode_t)s_tab);
    g3k_timer_state_t st = matching ? sn.state : G3K_TMR_READY;
    bool running = (st == G3K_TMR_RUNNING);

    if (s_tab == APP_TIMER_TAB_COUNTDOWN) {
        if (s_edit_cd) {
            static const g3k_hint_t he[] = {
                { "0-9", "MM:SS" }, { "Enter", "Start" }, { "Esc", "Cancel" },
            };
            ui_shell_set_hints(he, sizeof(he) / sizeof(he[0]));
        } else if (running) {
            static const g3k_hint_t hcr[] = {
                { "Space", "Pause" }, { "R", "Reset" }, { "[ ]", "Tone" }, { "Esc", "Home" },
            };
            ui_shell_set_hints(hcr, sizeof(hcr) / sizeof(hcr[0]));
        } else {
            static const g3k_hint_t hci[] = {
                { "Space", "Start" }, { "Up/Down", "+/-1m" }, { "Left/Right", "+/-10s" },
                { "E", "Type" }, { "[ ]", "Tone" }, { "Esc", "Home" },
            };
            ui_shell_set_hints(hci, sizeof(hci) / sizeof(hci[0]));
        }
    } else if (s_tab == APP_TIMER_TAB_STOPWATCH) {
        if (st == G3K_TMR_READY) {
            static const g3k_hint_t hsr[] = {
                { "Space", "Start" }, { "Esc", "Home" },
            };
            ui_shell_set_hints(hsr, sizeof(hsr) / sizeof(hsr[0]));
        } else {
            const g3k_hint_t hsw[] = {
                { "Space", running ? "Pause" : "Start" }, { "L", "Lap" },
                { "R", "Reset" }, { "Esc", "Home" },
            };
            ui_shell_set_hints(hsw, sizeof(hsw) / sizeof(hsw[0]));
        }
    } else {
        if (running) {
            static const g3k_hint_t hpr[] = {
                { "Space", "Pause" }, { "N", "Skip" }, { "R", "Reset" },
                { "[ ]", "Tone" }, { "Esc", "Home" },
            };
            ui_shell_set_hints(hpr, sizeof(hpr) / sizeof(hpr[0]));
        } else {
            static const g3k_hint_t hpi[] = {
                { "Space", "Start" }, { "Left/Right", "Field" }, { "Up/Down", "Adjust" },
                { "R", "Reset" }, { "[ ]", "Tone" }, { "Esc", "Home" },
            };
            ui_shell_set_hints(hpi, sizeof(hpi) / sizeof(hpi[0]));
        }
    }
}

static void ui_timer_cb(lv_timer_t *t)
{
    (void)t;
    refresh_ui();
}

/* ==================== KEYBOARD HANDLER ==================== */
static bool timer_key_cb(uint32_t lv_key, uint8_t mod, uint8_t hid, void *ctx)
{
    (void)ctx;
    bool ctrl  = (mod & (HAL_MOD_LCTRL  | HAL_MOD_RCTRL))  != 0;
    bool shift = (mod & (HAL_MOD_LSHIFT | HAL_MOD_RSHIFT)) != 0;
    bool alt   = (mod & (HAL_MOD_LALT   | HAL_MOD_RALT))   != 0;

    if (s_tab == APP_TIMER_TAB_COUNTDOWN && s_edit_cd) {
        if (lv_key == LV_KEY_ESC) {
            s_edit_cd = false;
            s_typing[0] = '\0';
            hal_audio_play(HAL_SFX_BACK);
            refresh_ui();
            update_hints();
            return true;
        }
        if (lv_key == LV_KEY_BACKSPACE) {
            size_t len = strlen(s_typing);
            if (len > 0) s_typing[len - 1] = '\0';
            hal_audio_play(HAL_SFX_BACK);
            refresh_ui();
            return true;
        }
        if (lv_key == LV_KEY_ENTER || lv_key == ' ') {
            commit_cd_typing();
            return true;
        }
        if (!ctrl && !alt && lv_key >= '0' && lv_key <= '9') {
            size_t len = strlen(s_typing);
            if (len < 4) {
                s_typing[len] = (char)lv_key;
                s_typing[len + 1] = '\0';
                hal_audio_play(HAL_SFX_NAV);
                refresh_ui();
            }
            return true;
        }
        return true;
    }

    if (lv_key == LV_KEY_ESC) {
        hal_audio_play(HAL_SFX_BACK);
        ui_shell_open_app(G3K_APP_LAUNCHER);
        return true;
    }

    if (hid == 0x2B || lv_key == '\t' || lv_key == LV_KEY_NEXT || lv_key == LV_KEY_PREV) {
        int dir = (shift || lv_key == LV_KEY_PREV) ? (APP_TIMER_TAB_COUNT - 1) : 1;
        switch_tab((app_timer_tab_t)(((int)s_tab + dir) % APP_TIMER_TAB_COUNT));
        return true;
    }

    if (!ctrl && !alt && lv_key >= '1' && lv_key <= '4') {
        app_timer_tab_t nt = (app_timer_tab_t)(lv_key - '1');
        if (nt != s_tab) switch_tab(nt);
        return true;
    }

    if (!ctrl && !alt && s_tab != APP_TIMER_TAB_STOPWATCH && (lv_key == '[' || lv_key == ']')) {
        cycle_tone(lv_key == ']' ? 1 : -1);
        return true;
    }

    if (lv_key == ' ' || lv_key == LV_KEY_ENTER) {
        hal_audio_play(HAL_SFX_CONFIRM);
        g3k_timer_svc_toggle((g3k_timer_mode_t)s_tab);
        refresh_ui();
        return true;
    }

    if (!ctrl && !alt && (lv_key == 'r' || lv_key == 'R')) {
        hal_audio_play(HAL_SFX_BACK);
        g3k_timer_svc_reset((g3k_timer_mode_t)s_tab);
        refresh_ui();
        return true;
    }

    if (s_tab == APP_TIMER_TAB_COUNTDOWN) {
        if (!ctrl && !alt && (lv_key == 'e' || lv_key == 'E')) {
            g3k_timer_snap_t sn;
            g3k_timer_svc_get_snap(&sn);
            if (sn.mode == G3K_TMR_COUNTDOWN && sn.state == G3K_TMR_RUNNING) return true;
            s_edit_cd = true;
            s_typing[0] = '\0';
            hal_audio_play(HAL_SFX_NAV);
            refresh_ui();
            update_hints();
            return true;
        }
        if (lv_key == LV_KEY_UP)    { adjust_cd(60);  return true; }
        if (lv_key == LV_KEY_DOWN)  { adjust_cd(-60); return true; }
        if (lv_key == LV_KEY_RIGHT) { adjust_cd(10);  return true; }
        if (lv_key == LV_KEY_LEFT)  { adjust_cd(-10); return true; }
    } else if (s_tab == APP_TIMER_TAB_POMODORO || s_tab == APP_TIMER_TAB_INTERVAL) {
        if (lv_key == LV_KEY_LEFT) {
            s_col = (s_col + 2) % 3;
            hal_audio_play(HAL_SFX_NAV);
            refresh_ui();
            return true;
        }
        if (lv_key == LV_KEY_RIGHT) {
            s_col = (s_col + 1) % 3;
            hal_audio_play(HAL_SFX_NAV);
            refresh_ui();
            return true;
        }
        if (lv_key == LV_KEY_UP) {
            adjust_cycle_param(s_tab == APP_TIMER_TAB_POMODORO, s_col, 1);
            return true;
        }
        if (lv_key == LV_KEY_DOWN) {
            adjust_cycle_param(s_tab == APP_TIMER_TAB_POMODORO, s_col, -1);
            return true;
        }
        if (!ctrl && !alt && (lv_key == 'n' || lv_key == 'N')) {
            hal_audio_play(HAL_SFX_NAV);
            g3k_timer_svc_skip_phase();
            refresh_ui();
            return true;
        }
    } else if (s_tab == APP_TIMER_TAB_STOPWATCH) {
        if (!ctrl && !alt && (lv_key == 'l' || lv_key == 'L')) {
            g3k_timer_snap_t sn;
            g3k_timer_svc_get_snap(&sn);
            if (sn.mode == G3K_TMR_STOPWATCH && sn.state != G3K_TMR_READY) {
                hal_audio_play(HAL_SFX_NAV);
                g3k_timer_svc_lap();
                refresh_ui();
            }
            return true;
        }
    }

    return false;
}

/* ==================== LIFECYCLE ==================== */
void app_timer_set_next_tab(app_timer_tab_t tab)
{
    if (tab < APP_TIMER_TAB_COUNT) {
        s_next_tab = tab;
        s_has_next = true;
    }
}

void app_timer_create(lv_obj_t *parent)
{
    const g3k_fonts_t *f = g3k_fonts_get();

    if (s_has_next) {
        s_tab = s_next_tab;
        s_has_next = false;
    } else if (g3k_timer_svc_is_active()) {
        g3k_timer_snap_t sn;
        g3k_timer_svc_get_snap(&sn);
        s_tab = (app_timer_tab_t)sn.mode;
    }
    s_col = 0;
    s_edit_cd = false;
    s_typing[0] = '\0';

    if (!s_hero_font) {
        s_hero_font = g3k_fonts_create_mono_px(156, 96 * 1024);
    }

    s_root = lv_obj_create(parent);
    lv_obj_set_size(s_root, LV_PCT(100), LV_PCT(100));
    lv_obj_remove_flag(s_root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(s_root, G3K_COL_BG, 0);
    lv_obj_set_style_bg_opa(s_root, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_root, 0, 0);
    lv_obj_set_style_radius(s_root, 0, 0);
    lv_obj_set_style_pad_all(s_root, 0, 0);
    lv_obj_set_flex_flow(s_root, LV_FLEX_FLOW_COLUMN);

    /* Top 46px 4-mode tab bar */
    lv_obj_t *tbar = lv_obj_create(s_root);
    lv_obj_set_size(tbar, LV_PCT(100), 46);
    lv_obj_remove_flag(tbar, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(tbar, G3K_COL_BG, 0);
    lv_obj_set_style_bg_opa(tbar, LV_OPA_COVER, 0);
    lv_obj_set_style_border_side(tbar, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_color(tbar, G3K_COL_BORDER, 0);
    lv_obj_set_style_border_width(tbar, 1, 0);
    lv_obj_set_style_radius(tbar, 0, 0);
    lv_obj_set_style_pad_all(tbar, 0, 0);
    lv_obj_set_flex_flow(tbar, LV_FLEX_FLOW_ROW);

    for (int i = 0; i < APP_TIMER_TAB_COUNT; i++) {
        lv_obj_t *tb = lv_obj_create(tbar);
        lv_obj_set_height(tb, LV_PCT(100));
        lv_obj_set_flex_grow(tb, 1);
        lv_obj_remove_flag(tb, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(tb, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_bg_opa(tb, LV_OPA_COVER, 0);
        lv_obj_set_style_border_side(tb, i < APP_TIMER_TAB_COUNT - 1 ? LV_BORDER_SIDE_RIGHT : LV_BORDER_SIDE_NONE, 0);
        lv_obj_set_style_border_color(tb, G3K_COL_BORDER, 0);
        lv_obj_set_style_border_width(tb, i < APP_TIMER_TAB_COUNT - 1 ? 1 : 0, 0);
        lv_obj_set_style_radius(tb, 0, 0);
        lv_obj_set_style_pad_all(tb, 0, 0);
        lv_obj_set_flex_flow(tb, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(tb, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(tb, 10, 0);
        lv_obj_add_event_cb(tb, on_tab_click, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        s_tabs[i] = tb;

        char kb[4] = { k_tab_keys[i], '\0' };
        s_tab_k[i] = lv_label_create(tb);
        lv_label_set_text(s_tab_k[i], kb);
        lv_obj_set_style_text_font(s_tab_k[i], f->mono_sm, 0);
        lv_obj_add_flag(s_tab_k[i], LV_OBJ_FLAG_EVENT_BUBBLE);

        s_tab_n[i] = lv_label_create(tb);
        lv_label_set_text(s_tab_n[i], k_tab_names[i]);
        lv_obj_set_style_text_font(s_tab_n[i], f->ui_md, 0);
        lv_obj_add_flag(s_tab_n[i], LV_OBJ_FLAG_EVENT_BUBBLE);
    }

    /* Main stage */
    s_stage = lv_obj_create(s_root);
    lv_obj_set_width(s_stage, LV_PCT(100));
    lv_obj_set_flex_grow(s_stage, 1);
    lv_obj_remove_flag(s_stage, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(s_stage, G3K_COL_BG, 0);
    lv_obj_set_style_bg_opa(s_stage, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_stage, 0, 0);
    lv_obj_set_style_radius(s_stage, 0, 0);
    lv_obj_set_style_pad_all(s_stage, 0, 0);
    lv_obj_set_flex_flow(s_stage, LV_FLEX_FLOW_COLUMN);

    update_tab_styles();
    build_stage();
    refresh_ui();
    update_hints();

    ui_shell_set_app_key_cb(timer_key_cb, NULL);
    s_ui_timer = lv_timer_create(ui_timer_cb, 100, NULL);
}

void app_timer_destroy(void)
{
    if (s_ui_timer) {
        lv_timer_delete(s_ui_timer);
        s_ui_timer = NULL;
    }
    if (s_root) {
        lv_obj_delete(s_root);
        s_root = NULL;
    }
    if (s_hero_font) {
        g3k_fonts_destroy_font(s_hero_font);
        s_hero_font = NULL;
    }
    s_stage = s_meta_l = s_meta_r = s_hero_box = s_hero_lbl = s_prog_bar = s_bottom = NULL;
    memset(s_tabs, 0, sizeof(s_tabs));
    memset(s_tab_k, 0, sizeof(s_tab_k));
    memset(s_tab_n, 0, sizeof(s_tab_n));
    memset(s_pcells, 0, sizeof(s_pcells));
    memset(s_plbls, 0, sizeof(s_plbls));
    memset(s_lap_rows, 0, sizeof(s_lap_rows));
    memset(s_lap_l, 0, sizeof(s_lap_l));
    memset(s_lap_m, 0, sizeof(s_lap_m));
    memset(s_lap_r, 0, sizeof(s_lap_r));
}
