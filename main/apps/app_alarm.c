#include "apps/app_alarm.h"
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

/* Column widths matching 1280px screen with 32px hor padding (inner 1216px) */
#define COL_EN_W   110
#define COL_TM_W   210
#define COL_REP_W  240
#define COL_TONE_W 200

static const char *const k_day_names[7] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
static const int         k_day_order[7] = { 1, 2, 3, 4, 5, 6, 0 }; /* Mon..Sun */

static lv_obj_t   *s_root      = NULL;
static lv_obj_t   *s_rows_box  = NULL;
static lv_obj_t   *s_day_bar   = NULL;
static lv_timer_t *s_ui_timer  = NULL;

static int  s_row       = 0;
static int  s_col       = 1;     /* 0=Enable, 1=HH, 2=MM, 3=Repeat, 4=Tone, 5=Label */
static bool s_editing   = false; /* Level 2: single-cell highlight inside s_row */
static char s_digit[4]  = "";
static bool s_day_edit  = false;
static int  s_day_col   = 0;

static void rebuild_rows(void);
static void update_status_right(void);
static void update_hints(void);

static void save_alarms(void)
{
    g3k_timer_svc_notify_alarms_changed();
    g3k_state_save_timer();
    update_status_right();
}

static void add_new_alarm(void)
{
    bool added = false;
    g3k_state_lock();
    g3k_state_t *st = g3k_state_get();
    if (st->alarm_count < G3K_MAX_ALARMS) {
        g3k_alarm_t *al = &st->alarms[st->alarm_count];
        memset(al, 0, sizeof(*al));
        al->enabled     = true;
        al->hour        = 8;
        al->minute      = 0;
        al->repeat_mask = G3K_ALARM_REPEAT_DAILY;
        al->ringtone    = st->settings.timer_ringtone;
        s_row = (int)st->alarm_count;
        st->alarm_count++;
        added = true;
    }
    g3k_state_unlock();

    if (added) {
        s_col = 1;
        s_editing = true;
        s_day_edit = false;
        s_digit[0] = '\0';
        save_alarms();
        hal_audio_play(HAL_SFX_CONFIRM);
        rebuild_rows();
        update_hints();
    } else {
        hal_audio_play(HAL_SFX_ERROR);
    }
}

static void toggle_enable(int idx)
{
    bool ok = false;
    g3k_state_lock();
    g3k_state_t *st = g3k_state_get();
    if (idx >= 0 && (size_t)idx < st->alarm_count) {
        st->alarms[idx].enabled = !st->alarms[idx].enabled;
        ok = true;
    }
    g3k_state_unlock();
    if (ok) {
        save_alarms();
        hal_audio_play(HAL_SFX_CONFIRM);
        rebuild_rows();
    }
}

static void delete_alarm_row(int idx)
{
    bool ok = false;
    g3k_state_lock();
    g3k_state_t *st = g3k_state_get();
    if (idx >= 0 && (size_t)idx < st->alarm_count) {
        if ((size_t)(idx + 1) < st->alarm_count) {
            memmove(&st->alarms[idx], &st->alarms[idx + 1],
                    (st->alarm_count - (size_t)idx - 1) * sizeof(g3k_alarm_t));
        }
        st->alarm_count--;
        memset(&st->alarms[st->alarm_count], 0, sizeof(g3k_alarm_t));
        if (s_row > (int)st->alarm_count) s_row = (int)st->alarm_count;
        ok = true;
    }
    g3k_state_unlock();
    if (ok) {
        s_editing = false;
        s_day_edit = false;
        s_digit[0] = '\0';
        save_alarms();
        hal_audio_play(HAL_SFX_BACK);
        rebuild_rows();
        update_hints();
    }
}

static void adjust_edit_cell(int dir, bool shift)
{
    bool play_ring = false;
    uint8_t ring_id = G3K_RING_CHIME;
    bool changed = false;

    g3k_state_lock();
    g3k_state_t *st = g3k_state_get();
    if (s_row >= 0 && (size_t)s_row < st->alarm_count) {
        g3k_alarm_t *al = &st->alarms[s_row];
        if (s_col == 0) {
            al->enabled = !al->enabled;
            changed = true;
        } else if (s_col == 1) {
            al->hour = (uint8_t)((al->hour + dir + 24) % 24);
            changed = true;
        } else if (s_col == 2) {
            int step = shift ? 5 : 1;
            al->minute = (uint8_t)((al->minute + dir * step + 60) % 60);
            changed = true;
        } else if (s_col == 3) {
            static const uint8_t k_ps[4] = {
                G3K_ALARM_REPEAT_ONCE, G3K_ALARM_REPEAT_DAILY,
                G3K_ALARM_REPEAT_WEEKDAYS, G3K_ALARM_REPEAT_WEEKENDS,
            };
            int p = 0;
            for (int i = 0; i < 4; i++) {
                if (al->repeat_mask == k_ps[i]) { p = i; break; }
            }
            al->repeat_mask = k_ps[(p + dir + 4) % 4];
            changed = true;
        } else if (s_col == 4) {
            al->ringtone = (uint8_t)((al->ringtone + dir + G3K_RING_COUNT) % G3K_RING_COUNT);
            ring_id = al->ringtone;
            play_ring = true;
            changed = true;
        }
    }
    g3k_state_unlock();

    if (changed) {
        save_alarms();
        if (play_ring && ring_id != G3K_RING_SILENT) g3k_timer_svc_play_ringtone(ring_id);
        else                                         hal_audio_play(HAL_SFX_NAV);
        rebuild_rows();
    }
}

/* ==================== TOUCH EVENTS ==================== */
static void on_chk_click(lv_event_t *e)
{
    lv_event_stop_bubbling(e);
    int r = (int)(intptr_t)lv_event_get_user_data(e);
    s_row = r;
    toggle_enable(r);
}

static void on_cell_click(lv_event_t *e)
{
    lv_event_stop_bubbling(e);
    intptr_t tag = (intptr_t)lv_event_get_user_data(e);
    int r = (int)(tag >> 4);
    int c = (int)(tag & 0xF);
    if (s_editing && s_row == r && s_col == c) {
        if (c == 0) toggle_enable(r);
        else if (c == 3) { s_day_edit = !s_day_edit; s_day_col = 0; hal_audio_play(HAL_SFX_NAV); rebuild_rows(); update_hints(); }
        else if (c != 5) adjust_edit_cell(1, false);
        return;
    }
    s_row = r;
    s_col = c;
    s_editing = true;
    s_day_edit = false;
    s_digit[0] = '\0';
    hal_audio_play(HAL_SFX_NAV);
    rebuild_rows();
    update_hints();
}

static void on_row_click(lv_event_t *e)
{
    int r = (int)(intptr_t)lv_event_get_user_data(e);
    s_row = r;
    s_col = 1;
    s_editing = true;
    s_day_edit = false;
    s_digit[0] = '\0';
    hal_audio_play(HAL_SFX_NAV);
    rebuild_rows();
    update_hints();
}

static void on_add_row_click(lv_event_t *e)
{
    (void)e;
    add_new_alarm();
}

static void on_day_chip_click(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    if (idx == -1) {
        s_day_edit = false;
        hal_audio_play(HAL_SFX_CONFIRM);
        rebuild_rows();
        update_hints();
        return;
    }
    if (idx < 0 || idx > 6) return;
    s_day_col = idx;
    int d = k_day_order[idx];
    bool ok = false;
    g3k_state_lock();
    g3k_state_t *st = g3k_state_get();
    if (s_row >= 0 && (size_t)s_row < st->alarm_count) {
        st->alarms[s_row].repeat_mask ^= (uint8_t)(1u << d);
        ok = true;
    }
    g3k_state_unlock();
    if (ok) {
        save_alarms();
        hal_audio_play(HAL_SFX_CONFIRM);
        rebuild_rows();
    }
}

/* ==================== RENDERING ==================== */
static lv_obj_t *make_cell_pill(lv_obj_t *parent, const char *txt, bool focused,
                                bool tight, lv_color_t fg, int r, int c)
{
    const g3k_fonts_t *f = g3k_fonts_get();
    lv_obj_t *p = lv_obj_create(parent);
    lv_obj_set_size(p, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_remove_flag(p, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(p, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_bg_color(p, focused ? G3K_COL_FOCUS_BG : G3K_COL_BG, 0);
    lv_obj_set_style_bg_opa(p, focused ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(p, 0, 0);
    lv_obj_set_style_radius(p, 0, 0);
    lv_obj_set_style_pad_hor(p, tight ? 5 : 10, 0);
    lv_obj_set_style_pad_ver(p, 5, 0);
    lv_obj_add_event_cb(p, on_cell_click, LV_EVENT_CLICKED, (void *)(((intptr_t)r << 4) | c));

    lv_obj_t *l = lv_label_create(p);
    lv_label_set_text(l, txt);
    lv_obj_set_style_text_font(l, f->mono_md, 0);
    lv_obj_set_style_text_color(l, focused ? G3K_COL_FOCUS_FG : fg, 0);
    lv_obj_add_flag(l, LV_OBJ_FLAG_EVENT_BUBBLE);
    return p;
}

static void rebuild_rows(void)
{
    if (!s_rows_box) return;
    lv_obj_clean(s_rows_box);
    if (s_day_bar) {
        lv_obj_delete(s_day_bar);
        s_day_bar = NULL;
    }

    const g3k_fonts_t *f = g3k_fonts_get();
    g3k_alarm_t list[G3K_MAX_ALARMS];
    size_t cnt = 0;

    g3k_state_lock();
    const g3k_state_t *st = g3k_state_get();
    cnt = st->alarm_count;
    if (cnt > G3K_MAX_ALARMS) cnt = G3K_MAX_ALARMS;
    if (cnt > 0) memcpy(list, st->alarms, cnt * sizeof(g3k_alarm_t));
    g3k_state_unlock();

    int max_row = (cnt < G3K_MAX_ALARMS) ? (int)cnt : (int)(cnt - 1);
    if (s_row > max_row) s_row = max_row;
    if (s_row < 0) s_row = 0;
    if ((size_t)s_row >= cnt) {
        s_editing = false;
        s_day_edit = false;
    }

    for (size_t i = 0; i < cnt; i++) {
        const g3k_alarm_t *al = &list[i];
        bool cur = ((int)i == s_row);
        bool row_edit = cur && s_editing;
        bool row_foc  = cur && !s_editing;

        lv_color_t bg = row_foc ? G3K_COL_FOCUS_BG : (row_edit ? G3K_COL_SEL_BG : G3K_COL_BG);
        lv_color_t fg = row_foc ? G3K_COL_FOCUS_FG : (al->enabled ? G3K_COL_TEXT : G3K_COL_TEXT_DIM);

        lv_obj_t *row = lv_obj_create(s_rows_box);
        lv_obj_set_width(row, LV_PCT(100));
        lv_obj_set_flex_grow(row, 1);
        lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_bg_color(row, bg, 0);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
        lv_obj_set_style_border_side(row, row_edit ? (LV_BORDER_SIDE_BOTTOM | LV_BORDER_SIDE_LEFT) : LV_BORDER_SIDE_BOTTOM, 0);
        lv_obj_set_style_border_color(row, row_edit ? G3K_COL_FOCUS_BG : G3K_COL_BORDER, 0);
        lv_obj_set_style_border_width(row, row_edit ? 2 : 1, 0);
        lv_obj_set_style_radius(row, 0, 0);
        lv_obj_set_style_pad_hor(row, 32, 0);
        lv_obj_set_style_pad_ver(row, 0, 0);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_add_event_cb(row, on_row_click, LV_EVENT_CLICKED, (void *)(intptr_t)i);

        /* Col 0: Enable square checkbox (✓ or empty box) */
        lv_obj_t *c0 = lv_obj_create(row);
        lv_obj_set_size(c0, COL_EN_W, LV_PCT(100));
        lv_obj_remove_flag(c0, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_style_bg_opa(c0, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(c0, 0, 0);
        lv_obj_set_style_pad_all(c0, 0, 0);
        lv_obj_set_flex_flow(c0, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(c0, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

        bool c0_foc = (row_edit && !s_day_edit && s_col == 0);
        lv_obj_t *chk_wrap = lv_obj_create(c0);
        lv_obj_set_size(chk_wrap, 40, 40);
        lv_obj_remove_flag(chk_wrap, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(chk_wrap, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_bg_color(chk_wrap, c0_foc ? G3K_COL_FOCUS_BG : G3K_COL_BG, 0);
        lv_obj_set_style_bg_opa(chk_wrap, c0_foc ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(chk_wrap, 0, 0);
        lv_obj_set_style_radius(chk_wrap, 0, 0);
        lv_obj_set_style_pad_all(chk_wrap, 0, 0);
        lv_obj_add_event_cb(chk_wrap, on_chk_click, LV_EVENT_CLICKED, (void *)(intptr_t)i);

        lv_obj_t *chk = lv_obj_create(chk_wrap);
        lv_obj_set_size(chk, 28, 28);
        lv_obj_center(chk);
        lv_obj_remove_flag(chk, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(chk, LV_OBJ_FLAG_EVENT_BUBBLE);
        lv_obj_set_style_bg_opa(chk, LV_OPA_TRANSP, 0);
        lv_color_t chk_col = (row_foc || c0_foc) ? G3K_COL_FOCUS_FG : (al->enabled ? G3K_COL_TEXT : G3K_COL_BORDER_STRONG);
        lv_obj_set_style_border_color(chk, chk_col, 0);
        lv_obj_set_style_border_width(chk, 2, 0);
        lv_obj_set_style_radius(chk, 0, 0);
        lv_obj_set_style_pad_all(chk, 0, 0);

        if (al->enabled) {
            lv_obj_t *ok_l = lv_label_create(chk);
            lv_label_set_text(ok_l, LV_SYMBOL_OK);
            lv_obj_set_style_text_font(ok_l, f->sym_md, 0);
            lv_obj_set_style_text_color(ok_l, chk_col, 0);
            lv_obj_center(ok_l);
            lv_obj_add_flag(ok_l, LV_OBJ_FLAG_EVENT_BUBBLE);
        }

        /* Col 1+2: Time HH:MM */
        lv_obj_t *c12 = lv_obj_create(row);
        lv_obj_set_size(c12, COL_TM_W, LV_PCT(100));
        lv_obj_remove_flag(c12, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(c12, LV_OBJ_FLAG_EVENT_BUBBLE);
        lv_obj_set_style_bg_opa(c12, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(c12, 0, 0);
        lv_obj_set_style_pad_all(c12, 0, 0);
        lv_obj_set_flex_flow(c12, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(c12, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

        char hbuf[8], mbuf[8];
        if (row_edit && s_col == 1 && s_digit[0]) snprintf(hbuf, sizeof(hbuf), "%s_", s_digit);
        else                                      snprintf(hbuf, sizeof(hbuf), "%02u", (unsigned)al->hour);
        if (row_edit && s_col == 2 && s_digit[0]) snprintf(mbuf, sizeof(mbuf), "%s_", s_digit);
        else                                      snprintf(mbuf, sizeof(mbuf), "%02u", (unsigned)al->minute);

        lv_obj_t *ph = make_cell_pill(c12, hbuf, row_edit && !s_day_edit && s_col == 1, true, fg, (int)i, 1);
        lv_obj_set_style_margin_left(ph, -5, 0);
        lv_obj_t *col_l = lv_label_create(c12);
        lv_label_set_text(col_l, ":");
        lv_obj_set_style_text_font(col_l, f->mono_md, 0);
        lv_obj_set_style_text_color(col_l, fg, 0);
        make_cell_pill(c12, mbuf, row_edit && !s_day_edit && s_col == 2, true, fg, (int)i, 2);

        /* Col 3: Repeat */
        lv_obj_t *c3 = lv_obj_create(row);
        lv_obj_set_size(c3, COL_REP_W, LV_PCT(100));
        lv_obj_remove_flag(c3, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(c3, LV_OBJ_FLAG_EVENT_BUBBLE);
        lv_obj_set_style_bg_opa(c3, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(c3, 0, 0);
        lv_obj_set_style_pad_all(c3, 0, 0);
        lv_obj_set_flex_flow(c3, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(c3, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

        char repbuf[36];
        g3k_timer_svc_format_repeat(al->repeat_mask, repbuf, sizeof(repbuf));
        lv_obj_t *pr = make_cell_pill(c3, repbuf, row_edit && !s_day_edit && s_col == 3, false, fg, (int)i, 3);
        lv_obj_set_style_margin_left(pr, -10, 0);

        /* Col 4: Tone */
        lv_obj_t *c4 = lv_obj_create(row);
        lv_obj_set_size(c4, COL_TONE_W, LV_PCT(100));
        lv_obj_remove_flag(c4, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(c4, LV_OBJ_FLAG_EVENT_BUBBLE);
        lv_obj_set_style_bg_opa(c4, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(c4, 0, 0);
        lv_obj_set_style_pad_all(c4, 0, 0);
        lv_obj_set_flex_flow(c4, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(c4, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

        lv_obj_t *pt = make_cell_pill(c4, g3k_timer_svc_ringtone_name(al->ringtone),
                                      row_edit && !s_day_edit && s_col == 4, false, fg, (int)i, 4);
        lv_obj_set_style_margin_left(pt, -10, 0);

        /* Col 5: Label */
        lv_obj_t *c5 = lv_obj_create(row);
        lv_obj_set_height(c5, LV_PCT(100));
        lv_obj_set_flex_grow(c5, 1);
        lv_obj_remove_flag(c5, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(c5, LV_OBJ_FLAG_EVENT_BUBBLE);
        lv_obj_set_style_bg_opa(c5, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(c5, 0, 0);
        lv_obj_set_style_pad_all(c5, 0, 0);
        lv_obj_set_flex_flow(c5, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(c5, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

        char lbuf[36];
        if (row_edit && !s_day_edit && s_col == 5) {
            snprintf(lbuf, sizeof(lbuf), "%s_", al->label);
        } else {
            snprintf(lbuf, sizeof(lbuf), "%s", al->label[0] ? al->label : "-");
        }
        lv_obj_t *pl = make_cell_pill(c5, lbuf, row_edit && !s_day_edit && s_col == 5, false, fg, (int)i, 5);
        lv_obj_set_style_margin_left(pl, -10, 0);
    }

    /* + New row when below max 6 */
    if (cnt < G3K_MAX_ALARMS) {
        bool foc = ((int)cnt == s_row);
        lv_obj_t *row = lv_obj_create(s_rows_box);
        lv_obj_set_width(row, LV_PCT(100));
        lv_obj_set_flex_grow(row, 1);
        lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_bg_color(row, foc ? G3K_COL_FOCUS_BG : G3K_COL_BG, 0);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
        lv_obj_set_style_border_side(row, LV_BORDER_SIDE_BOTTOM, 0);
        lv_obj_set_style_border_color(row, G3K_COL_BORDER, 0);
        lv_obj_set_style_border_width(row, 1, 0);
        lv_obj_set_style_radius(row, 0, 0);
        lv_obj_set_style_pad_hor(row, 32, 0);
        lv_obj_set_style_pad_ver(row, 0, 0);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_add_event_cb(row, on_add_row_click, LV_EVENT_CLICKED, NULL);

        lv_obj_t *p = lv_obj_create(row);
        lv_obj_set_size(p, COL_EN_W, LV_PCT(100));
        lv_obj_remove_flag(p, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(p, LV_OBJ_FLAG_EVENT_BUBBLE);
        lv_obj_set_style_bg_opa(p, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(p, 0, 0);
        lv_obj_set_style_pad_all(p, 0, 0);
        lv_obj_t *pl = lv_label_create(p);
        lv_label_set_text(pl, "+");
        lv_obj_set_style_text_font(pl, f->mono_md, 0);
        lv_obj_set_style_text_color(pl, foc ? G3K_COL_FOCUS_FG : G3K_COL_TEXT_MUTED, 0);
        lv_obj_center(pl);

        lv_obj_t *nl = lv_label_create(row);
        lv_label_set_text(nl, "New");
        lv_obj_set_style_text_font(nl, f->mono_md, 0);
        lv_obj_set_style_text_color(nl, foc ? G3K_COL_FOCUS_FG : G3K_COL_TEXT_MUTED, 0);
        lv_obj_add_flag(nl, LV_OBJ_FLAG_EVENT_BUBBLE);
    }

    /* Invisible flex spacers so rows stay uniform height filling the full 640px screen */
    size_t used = cnt + (cnt < G3K_MAX_ALARMS ? 1 : 0);
    for (size_t i = used; i < G3K_MAX_ALARMS; i++) {
        lv_obj_t *sp = lv_obj_create(s_rows_box);
        lv_obj_set_width(sp, LV_PCT(100));
        lv_obj_set_flex_grow(sp, 1);
        lv_obj_remove_flag(sp, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_style_bg_opa(sp, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(sp, 0, 0);
        lv_obj_set_style_pad_all(sp, 0, 0);
    }

    /* Optional 7-day custom repeat bar */
    if (s_day_edit && (size_t)s_row < cnt) {
        uint8_t mask = list[s_row].repeat_mask;
        s_day_bar = lv_obj_create(s_root);
        lv_obj_set_size(s_day_bar, LV_PCT(100), 54);
        lv_obj_remove_flag(s_day_bar, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_style_bg_color(s_day_bar, G3K_COL_SURFACE_ALT, 0);
        lv_obj_set_style_bg_opa(s_day_bar, LV_OPA_COVER, 0);
        lv_obj_set_style_border_side(s_day_bar, LV_BORDER_SIDE_TOP, 0);
        lv_obj_set_style_border_color(s_day_bar, G3K_COL_BORDER_STRONG, 0);
        lv_obj_set_style_border_width(s_day_bar, 1, 0);
        lv_obj_set_style_radius(s_day_bar, 0, 0);
        lv_obj_set_style_pad_hor(s_day_bar, 32, 0);
        lv_obj_set_style_pad_ver(s_day_bar, 0, 0);
        lv_obj_set_flex_flow(s_day_bar, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(s_day_bar, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(s_day_bar, 10, 0);

        lv_obj_t *dl = lv_label_create(s_day_bar);
        lv_label_set_text(dl, "Days");
        lv_obj_set_style_text_font(dl, f->mono_sm, 0);
        lv_obj_set_style_text_color(dl, G3K_COL_TEXT_MUTED, 0);

        for (int k = 0; k < 7; k++) {
            int d = k_day_order[k];
            bool on = (mask & (1u << d)) != 0;
            bool foc = (k == s_day_col);
            lv_obj_t *ch = lv_obj_create(s_day_bar);
            lv_obj_set_size(ch, 72, 34);
            lv_obj_remove_flag(ch, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_add_flag(ch, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_set_style_bg_color(ch, foc ? G3K_COL_FOCUS_BG : (on ? G3K_COL_SEL_BG : G3K_COL_BG), 0);
            lv_obj_set_style_bg_opa(ch, LV_OPA_COVER, 0);
            lv_obj_set_style_border_color(ch, foc ? G3K_COL_FOCUS_BG : (on ? G3K_COL_TEXT : G3K_COL_BORDER_STRONG), 0);
            lv_obj_set_style_border_width(ch, 1, 0);
            lv_obj_set_style_radius(ch, 0, 0);
            lv_obj_set_style_pad_all(ch, 0, 0);
            lv_obj_add_event_cb(ch, on_day_chip_click, LV_EVENT_CLICKED, (void *)(intptr_t)k);

            lv_obj_t *tl = lv_label_create(ch);
            lv_label_set_text(tl, k_day_names[d]);
            lv_obj_set_style_text_font(tl, f->mono_sm, 0);
            lv_obj_set_style_text_color(tl, foc ? G3K_COL_FOCUS_FG : (on ? G3K_COL_TEXT : G3K_COL_TEXT_DIM), 0);
            lv_obj_center(tl);
            lv_obj_add_flag(tl, LV_OBJ_FLAG_EVENT_BUBBLE);
        }

        lv_obj_t *sp = lv_obj_create(s_day_bar);
        lv_obj_set_size(sp, 1, 1);
        lv_obj_set_flex_grow(sp, 1);
        lv_obj_set_style_bg_opa(sp, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(sp, 0, 0);

        lv_obj_t *bdone = lv_obj_create(s_day_bar);
        lv_obj_set_size(bdone, 84, 34);
        lv_obj_remove_flag(bdone, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(bdone, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_bg_color(bdone, G3K_COL_FOCUS_BG, 0);
        lv_obj_set_style_bg_opa(bdone, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(bdone, 0, 0);
        lv_obj_set_style_radius(bdone, 0, 0);
        lv_obj_set_style_pad_all(bdone, 0, 0);
        lv_obj_add_event_cb(bdone, on_day_chip_click, LV_EVENT_CLICKED, (void *)(intptr_t)-1);

        lv_obj_t *dlbl = lv_label_create(bdone);
        lv_label_set_text(dlbl, "Done");
        lv_obj_set_style_text_font(dlbl, f->mono_sm, 0);
        lv_obj_set_style_text_color(dlbl, G3K_COL_FOCUS_FG, 0);
        lv_obj_center(dlbl);
        lv_obj_add_flag(dlbl, LV_OBJ_FLAG_EVENT_BUBBLE);
    }
}

static void update_status_right(void)
{
    g3k_next_alarm_t na;
    if (g3k_timer_svc_get_next_alarm(&na)) {
        char buf[40];
        int hh = na.minutes_away / 60;
        int mm = na.minutes_away % 60;
        if (na.is_snooze) {
            snprintf(buf, sizeof(buf), "Snooze %02u:%02u (%dm)",
                     (unsigned)na.hour, (unsigned)na.minute, na.minutes_away);
        } else if (hh > 0 && mm == 0) {
            snprintf(buf, sizeof(buf), "%02u:%02u  %dh",
                     (unsigned)na.hour, (unsigned)na.minute, hh);
        } else if (hh > 0) {
            snprintf(buf, sizeof(buf), "%02u:%02u  %dh %dm",
                     (unsigned)na.hour, (unsigned)na.minute, hh, mm);
        } else {
            snprintf(buf, sizeof(buf), "%02u:%02u  %dm",
                     (unsigned)na.hour, (unsigned)na.minute, mm);
        }
        ui_shell_set_status_right(buf);
    } else {
        ui_shell_set_status_right("");
    }
}

static void update_hints(void)
{
    if (s_day_edit) {
        static const g3k_hint_t hd[] = {
            { "Left/Right", "Day" }, { "Space", "Toggle" }, { "Enter", "Done" },
        };
        ui_shell_set_hints(hd, sizeof(hd) / sizeof(hd[0]));
    } else if (s_editing && s_col == 5) {
        static const g3k_hint_t hl[] = {
            { "Type", "Label" }, { "Left/Right", "Col" }, { "Enter", "Done" },
        };
        ui_shell_set_hints(hl, sizeof(hl) / sizeof(hl[0]));
    } else if (s_editing) {
        g3k_hint_t he[5];
        size_t n = 0;
        he[n++] = (g3k_hint_t){ "Left/Right", "Col" };
        if (s_col == 0) {
            he[n++] = (g3k_hint_t){ "Space", "Toggle" };
        } else if (s_col == 1 || s_col == 2) {
            he[n++] = (g3k_hint_t){ "Up/Down", "Adjust" };
            he[n++] = (g3k_hint_t){ "0-9", "Time" };
        } else if (s_col == 3) {
            he[n++] = (g3k_hint_t){ "Up/Down", "Preset" };
            he[n++] = (g3k_hint_t){ "Space", "Days" };
        } else {
            he[n++] = (g3k_hint_t){ "Up/Down", "Tone" };
        }
        he[n++] = (g3k_hint_t){ "Enter", "Done" };
        ui_shell_set_hints(he, n);
    } else {
        g3k_state_lock();
        size_t cnt = g3k_state_get()->alarm_count;
        g3k_state_unlock();
        bool on_new = ((size_t)s_row >= cnt);
        g3k_hint_t hb[7];
        size_t n = 0;
        if (cnt > 0) hb[n++] = (g3k_hint_t){ "Up/Down", "Row" };
        if (on_new) {
            hb[n++] = (g3k_hint_t){ "Enter", "New" };
        } else {
            hb[n++] = (g3k_hint_t){ "Enter", "Edit" };
            hb[n++] = (g3k_hint_t){ "Space", "Toggle" };
            if (cnt < G3K_MAX_ALARMS) hb[n++] = (g3k_hint_t){ "N", "New" };
            hb[n++] = (g3k_hint_t){ "Del", "Delete" };
        }
        if (g3k_timer_svc_has_snooze()) hb[n++] = (g3k_hint_t){ "X", "Cancel Snooze" };
        hb[n++] = (g3k_hint_t){ "Esc", "Home" };
        ui_shell_set_hints(hb, n);
    }
}

static void ui_timer_cb(lv_timer_t *t)
{
    (void)t;
    update_status_right();
}

/* ==================== KEYBOARD HANDLER ==================== */
static bool alarm_key_cb(uint32_t lv_key, uint8_t mod, uint8_t hid, void *ctx)
{
    (void)hid; (void)ctx;
    bool ctrl  = (mod & (HAL_MOD_LCTRL  | HAL_MOD_RCTRL))  != 0;
    bool shift = (mod & (HAL_MOD_LSHIFT | HAL_MOD_RSHIFT)) != 0;
    bool alt   = (mod & (HAL_MOD_LALT   | HAL_MOD_RALT))   != 0;

    g3k_state_lock();
    size_t cnt = g3k_state_get()->alarm_count;
    g3k_state_unlock();
    int row_count = (cnt < G3K_MAX_ALARMS) ? (int)(cnt + 1) : (int)cnt;

    /* Sub-mode: 7-day repeat bar */
    if (s_day_edit) {
        if (lv_key == LV_KEY_ESC || lv_key == LV_KEY_ENTER ||
            (!ctrl && !alt && (lv_key == 'w' || lv_key == 'W'))) {
            s_day_edit = false;
            hal_audio_play(HAL_SFX_CONFIRM);
            rebuild_rows();
            update_hints();
            return true;
        }
        if (lv_key == LV_KEY_LEFT) {
            s_day_col = (s_day_col + 6) % 7;
            hal_audio_play(HAL_SFX_NAV);
            rebuild_rows();
            return true;
        }
        if (lv_key == LV_KEY_RIGHT) {
            s_day_col = (s_day_col + 1) % 7;
            hal_audio_play(HAL_SFX_NAV);
            rebuild_rows();
            return true;
        }
        if (lv_key == ' ') {
            int d = k_day_order[s_day_col];
            g3k_state_lock();
            if ((size_t)s_row < g3k_state_get()->alarm_count) {
                g3k_state_get()->alarms[s_row].repeat_mask ^= (uint8_t)(1u << d);
            }
            g3k_state_unlock();
            save_alarms();
            hal_audio_play(HAL_SFX_CONFIRM);
            rebuild_rows();
            return true;
        }
        return true;
    }

    /* Level 2: Editing cells inside the selected row (only after Enter / N) */
    if (s_editing) {
        if (lv_key == LV_KEY_ENTER || lv_key == LV_KEY_ESC) {
            s_editing = false;
            s_digit[0] = '\0';
            hal_audio_play(HAL_SFX_CONFIRM);
            rebuild_rows();
            update_hints();
            return true;
        }
        if (lv_key == LV_KEY_LEFT || lv_key == LV_KEY_RIGHT) {
            s_digit[0] = '\0';
            s_col = (s_col + (lv_key == LV_KEY_RIGHT ? 1 : 5)) % 6;
            hal_audio_play(HAL_SFX_NAV);
            rebuild_rows();
            update_hints();
            return true;
        }
        if (s_col == 5) {
            bool changed = false;
            g3k_state_lock();
            if ((size_t)s_row < g3k_state_get()->alarm_count) {
                char *lbl = g3k_state_get()->alarms[s_row].label;
                size_t len = strlen(lbl);
                if (lv_key == LV_KEY_BACKSPACE) {
                    if (len > 0) { lbl[len - 1] = '\0'; changed = true; }
                } else if (!ctrl && !alt && lv_key >= 0x20 && lv_key <= 0x7E && len + 1 < 24) {
                    lbl[len] = (char)lv_key;
                    lbl[len + 1] = '\0';
                    changed = true;
                }
            }
            g3k_state_unlock();
            if (changed) {
                save_alarms();
                hal_audio_play(lv_key == LV_KEY_BACKSPACE ? HAL_SFX_BACK : HAL_SFX_NAV);
                rebuild_rows();
            }
            return true;
        }
        if ((s_col == 1 || s_col == 2) && !ctrl && !alt && lv_key >= '0' && lv_key <= '9') {
            size_t len = strlen(s_digit);
            if (len < 2) {
                s_digit[len] = (char)lv_key;
                s_digit[len + 1] = '\0';
                len++;
            }
            if (len >= 2) {
                int val = (s_digit[0] - '0') * 10 + (s_digit[1] - '0');
                g3k_state_lock();
                if ((size_t)s_row < g3k_state_get()->alarm_count) {
                    if (s_col == 1) {
                        g3k_state_get()->alarms[s_row].hour = (uint8_t)(val > 23 ? 23 : val);
                        s_col = 2;
                    } else {
                        g3k_state_get()->alarms[s_row].minute = (uint8_t)(val > 59 ? 59 : val);
                        s_col = 3;
                    }
                }
                g3k_state_unlock();
                s_digit[0] = '\0';
                save_alarms();
                hal_audio_play(HAL_SFX_CONFIRM);
            } else {
                hal_audio_play(HAL_SFX_NAV);
            }
            rebuild_rows();
            update_hints();
            return true;
        }
        if (lv_key == LV_KEY_BACKSPACE && s_digit[0]) {
            s_digit[0] = '\0';
            hal_audio_play(HAL_SFX_BACK);
            rebuild_rows();
            return true;
        }
        if (lv_key == ' ') {
            if (s_col == 3) {
                s_day_edit = true;
                s_day_col = 0;
                hal_audio_play(HAL_SFX_NAV);
                rebuild_rows();
                update_hints();
            } else {
                toggle_enable(s_row);
            }
            return true;
        }
        if (!ctrl && !alt && (lv_key == 'w' || lv_key == 'W')) {
            s_day_edit = true;
            s_day_col = 0;
            hal_audio_play(HAL_SFX_NAV);
            rebuild_rows();
            update_hints();
            return true;
        }
        if (lv_key == LV_KEY_UP || lv_key == LV_KEY_DOWN) {
            s_digit[0] = '\0';
            adjust_edit_cell(lv_key == LV_KEY_UP ? 1 : -1, shift);
            return true;
        }
        return true;
    }

    /* Level 1: Whole-row browse mode (no per-cell focus until Enter!) */
    if (lv_key == LV_KEY_ESC) {
        hal_audio_play(HAL_SFX_BACK);
        ui_shell_open_app(G3K_APP_LAUNCHER);
        return true;
    }
    if (lv_key == LV_KEY_UP && row_count > 0) {
        s_row = (s_row + row_count - 1) % row_count;
        hal_audio_play(HAL_SFX_NAV);
        rebuild_rows();
        update_hints();
        return true;
    }
    if (lv_key == LV_KEY_DOWN && row_count > 0) {
        s_row = (s_row + 1) % row_count;
        hal_audio_play(HAL_SFX_NAV);
        rebuild_rows();
        update_hints();
        return true;
    }
    if (!ctrl && !alt && (lv_key == 'n' || lv_key == 'N')) {
        add_new_alarm();
        return true;
    }
    if (!ctrl && !alt && (lv_key == 'x' || lv_key == 'X') && g3k_timer_svc_has_snooze()) {
        g3k_timer_svc_cancel_snooze();
        hal_audio_play(HAL_SFX_BACK);
        update_status_right();
        update_hints();
        return true;
    }

    if ((size_t)s_row == cnt) {
        if (lv_key == LV_KEY_ENTER || lv_key == ' ') {
            add_new_alarm();
            return true;
        }
        return false;
    }

    if (lv_key == ' ') {
        toggle_enable(s_row);
        return true;
    }
    if (lv_key == LV_KEY_ENTER) {
        s_col = 1;
        s_editing = true;
        s_digit[0] = '\0';
        hal_audio_play(HAL_SFX_NAV);
        rebuild_rows();
        update_hints();
        return true;
    }
    if (!ctrl && !alt && (lv_key == 't' || lv_key == 'T')) {
        uint8_t rt = G3K_RING_CHIME;
        g3k_state_lock();
        if ((size_t)s_row < g3k_state_get()->alarm_count) {
            rt = g3k_state_get()->alarms[s_row].ringtone;
        }
        g3k_state_unlock();
        if (rt != G3K_RING_SILENT) g3k_timer_svc_play_ringtone(rt);
        return true;
    }
    if (lv_key == LV_KEY_DEL || (!ctrl && !alt && (lv_key == 'd' || lv_key == 'D'))) {
        delete_alarm_row(s_row);
        return true;
    }

    return false;
}

/* ==================== LIFECYCLE ==================== */
void app_alarm_create(lv_obj_t *parent)
{
    const g3k_fonts_t *f = g3k_fonts_get();
    s_editing  = false;
    s_day_edit = false;
    s_digit[0] = '\0';

    s_root = lv_obj_create(parent);
    lv_obj_set_size(s_root, LV_PCT(100), LV_PCT(100));
    lv_obj_remove_flag(s_root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(s_root, G3K_COL_BG, 0);
    lv_obj_set_style_bg_opa(s_root, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_root, 0, 0);
    lv_obj_set_style_radius(s_root, 0, 0);
    lv_obj_set_style_pad_all(s_root, 0, 0);
    lv_obj_set_flex_flow(s_root, LV_FLEX_FLOW_COLUMN);

    /* Column header bar */
    lv_obj_t *hdr = lv_obj_create(s_root);
    lv_obj_set_size(hdr, LV_PCT(100), 40);
    lv_obj_remove_flag(hdr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(hdr, G3K_COL_SURFACE_ALT, 0);
    lv_obj_set_style_bg_opa(hdr, LV_OPA_COVER, 0);
    lv_obj_set_style_border_side(hdr, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_color(hdr, G3K_COL_BORDER, 0);
    lv_obj_set_style_border_width(hdr, 1, 0);
    lv_obj_set_style_radius(hdr, 0, 0);
    lv_obj_set_style_pad_hor(hdr, 32, 0);
    lv_obj_set_style_pad_ver(hdr, 0, 0);
    lv_obj_set_flex_flow(hdr, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(hdr, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    const struct { const char *t; int32_t w; bool center; } cols[5] = {
        { "ON",     COL_EN_W,   true  },
        { "TIME",   COL_TM_W,   false },
        { "REPEAT", COL_REP_W,  false },
        { "TONE",   COL_TONE_W, false },
        { "LABEL",  0,          false },
    };
    for (int i = 0; i < 5; i++) {
        lv_obj_t *c = lv_obj_create(hdr);
        if (cols[i].w > 0) lv_obj_set_size(c, cols[i].w, LV_PCT(100));
        else { lv_obj_set_height(c, LV_PCT(100)); lv_obj_set_flex_grow(c, 1); }
        lv_obj_remove_flag(c, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_style_bg_opa(c, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(c, 0, 0);
        lv_obj_set_style_pad_all(c, 0, 0);
        lv_obj_t *l = lv_label_create(c);
        lv_label_set_text(l, cols[i].t);
        lv_obj_set_style_text_font(l, f->mono_sm, 0);
        lv_obj_set_style_text_color(l, G3K_COL_TEXT_DIM, 0);
        lv_obj_align(l, cols[i].center ? LV_ALIGN_CENTER : LV_ALIGN_LEFT_MID, 0, 0);
    }

    s_rows_box = lv_obj_create(s_root);
    lv_obj_set_width(s_rows_box, LV_PCT(100));
    lv_obj_set_flex_grow(s_rows_box, 1);
    lv_obj_remove_flag(s_rows_box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_opa(s_rows_box, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_rows_box, 0, 0);
    lv_obj_set_style_pad_all(s_rows_box, 0, 0);
    lv_obj_set_flex_flow(s_rows_box, LV_FLEX_FLOW_COLUMN);

    rebuild_rows();
    update_status_right();
    update_hints();

    ui_shell_set_app_key_cb(alarm_key_cb, NULL);
    s_ui_timer = lv_timer_create(ui_timer_cb, 1000, NULL);
}

void app_alarm_destroy(void)
{
    if (s_ui_timer) {
        lv_timer_delete(s_ui_timer);
        s_ui_timer = NULL;
    }
    if (s_root) {
        lv_obj_delete(s_root);
        s_root = NULL;
    }
    s_rows_box = NULL;
    s_day_bar  = NULL;
    s_editing  = false;
    s_day_edit = false;
}
