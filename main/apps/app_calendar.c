#include "apps/app_calendar.h"
#include "core/caldav.h"
#include "core/fonts.h"
#include "core/theme.h"
#include "ui/ui_shell.h"
#include "hal/hal_audio.h"
#include "hal/hal_input.h"
#include "app_config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "esp_heap_caps.h"

static lv_obj_t   *s_root        = NULL;
static lv_obj_t   *s_lbl_month   = NULL;
static lv_obj_t   *s_grid        = NULL;
static lv_obj_t   *s_agenda_hdr  = NULL;
static lv_obj_t   *s_agenda_list = NULL;
static lv_obj_t   *s_day_list, *s_month_list;
static lv_obj_t   *s_cells[42];
static int         s_first, s_selected;
static lv_timer_t *s_poll_tmr    = NULL;

static int s_year  = 2026;
static int s_month = 12;
static int s_day   = 27;
static int s_today_y = 2026, s_today_m = 12, s_today_d = 27;

static g3k_caldav_event_t *s_events   = NULL;
static size_t              s_event_n  = 0;
static int                 s_ev_y     = 0;
static int                 s_ev_m     = 0;
static uint32_t            s_last_gen = 0;

static const char *k_months[12] = {
    "January", "February", "March", "April", "May", "June",
    "July", "August", "September", "October", "November", "December"
};
static const char *k_wdays[7] = { "Mon", "Tue", "Wed", "Thu", "Fri", "Sat", "Sun" };

static bool is_leap(int y) { return (y % 4 == 0 && y % 100 != 0) || (y % 400 == 0); }

static int days_in_month(int y, int m)
{
    static const int d[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    if (m == 2 && is_leap(y)) return 29;
    return d[(m - 1) % 12];
}

/* Monday = 0 .. Sunday = 6 (Sakamoto's algorithm) */
static int weekday_mon0(int y, int m, int d)
{
    static const int t[12] = { 0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4 };
    int yy = (m < 3) ? (y - 1) : y;
    int sun0 = (yy + yy / 4 - yy / 100 + yy / 400 + t[m - 1] + d) % 7;
    return (sun0 + 6) % 7;
}

static bool day_has_event(int y, int m, int d)
{
    if (!s_events || s_ev_y != y || s_ev_m != m) return false;
    for (size_t i = 0; i < s_event_n; i++) {
        if (s_events[i].day == (uint8_t)d) return true;
    }
    return false;
}

static void refresh_events_snapshot(void)
{
    if (!s_events) {
        s_events = heap_caps_calloc(G3K_CALDAV_MAX_EVENTS, sizeof(g3k_caldav_event_t),
                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_events) s_events = calloc(G3K_CALDAV_MAX_EVENTS, sizeof(g3k_caldav_event_t));
    }
    if (!s_events) { s_event_n = 0; return; }
    s_event_n = g3k_caldav_get_events(s_events, G3K_CALDAV_MAX_EVENTS, &s_ev_y, &s_ev_m);
}

static void render_calendar(void);
static void update_selection(void);

static void change_month(int delta)
{
    s_month += delta;
    while (s_month < 1)  { s_month += 12; s_year--; }
    while (s_month > 12) { s_month -= 12; s_year++; }
    int dim = days_in_month(s_year, s_month);
    if (s_day > dim) s_day = dim;
    render_calendar();
    g3k_caldav_sync_events_if_stale_async(s_year, s_month);
}

static void move_day(int delta)
{
    int nd = s_day + delta;
    if (nd < 1) {
        s_month--;
        if (s_month < 1) { s_month = 12; s_year--; }
        s_day = days_in_month(s_year, s_month) + nd;
        if (s_day < 1) s_day = 1;
        g3k_caldav_sync_events_if_stale_async(s_year, s_month);
    } else {
        int dim = days_in_month(s_year, s_month);
        if (nd > dim) {
            s_month++;
            if (s_month > 12) { s_month = 1; s_year++; }
            s_day = nd - dim;
            g3k_caldav_sync_events_if_stale_async(s_year, s_month);
        } else {
            s_day = nd;
            update_selection();
            return;
        }
    }
    render_calendar();
}

static void jump_today(void)
{
    bool month_changed = (s_year != s_today_y || s_month != s_today_m);
    s_year  = s_today_y;
    s_month = s_today_m;
    s_day   = s_today_d;
    if (month_changed) render_calendar();
    else update_selection();
    if (month_changed) g3k_caldav_sync_events_async(s_year, s_month);
}

static void on_day_click(lv_event_t *e)
{
    int d = (int)(intptr_t)lv_event_get_user_data(e) - s_first + 1;
    if (d >= 1 && d <= days_in_month(s_year, s_month)) {
        s_day = d;
        hal_audio_play(HAL_SFX_NAV);
        update_selection();
    }
}

static void on_prev_m(lv_event_t *e) { (void)e; hal_audio_play(HAL_SFX_NAV); change_month(-1); }
static void on_next_m(lv_event_t *e) { (void)e; hal_audio_play(HAL_SFX_NAV); change_month(1); }
static void on_today_btn(lv_event_t *e) { (void)e; hal_audio_play(HAL_SFX_CONFIRM); jump_today(); }
static void render_month_events(void);

static void render_agenda(void)
{
    if (!s_agenda_list || !s_agenda_hdr) return;
    lv_obj_clean(s_day_list);
    const g3k_fonts_t *f = g3k_fonts_get();

    char hdr[64];
    snprintf(hdr, sizeof(hdr), "%04d-%02d-%02d (%s)", s_year, s_month, s_day, k_wdays[weekday_mon0(s_year, s_month, s_day)]);
    lv_label_set_text(s_agenda_hdr, hdr);

    int shown = 0;
    if (s_events && s_ev_y == s_year && s_ev_m == s_month) {
        for (size_t i = 0; i < s_event_n; i++) {
            if (s_events[i].day != (uint8_t)s_day) continue;
            char tstr[32];
            if (s_events[i].all_day) snprintf(tstr, sizeof(tstr), "All day");
            else snprintf(tstr, sizeof(tstr), "%02u:%02u-%02u:%02u",
                          s_events[i].start_hour, s_events[i].start_min,
                          s_events[i].end_hour, s_events[i].end_min);
            lv_obj_t *row = g3k_ui_menu_row(s_day_list, s_events[i].summary, tstr, false, false, 52, NULL, NULL);
            if (s_events[i].location[0]) {
                lv_obj_set_style_border_width(row, 0, 0);
                lv_obj_t *loc = lv_label_create(s_day_list);
                lv_obj_set_width(loc, LV_PCT(100));
                lv_label_set_text_fmt(loc, "@ %s", s_events[i].location);
                lv_obj_set_style_text_font(loc, f->mono_sm, 0);
                lv_obj_set_style_text_color(loc, G3K_COL_TEXT_MUTED, 0);
                lv_obj_set_style_pad_hor(loc, 16, 0);
                lv_obj_set_style_pad_bottom(loc, 8, 0);
                lv_obj_set_style_border_side(loc, LV_BORDER_SIDE_BOTTOM, 0);
                lv_obj_set_style_border_color(loc, G3K_COL_BORDER, 0);
                lv_obj_set_style_border_width(loc, 1, 0);
            }
            shown++;
        }
    }

    if (shown == 0) {
        lv_obj_t *e = lv_label_create(s_day_list);
        lv_label_set_text(e, g3k_caldav_is_busy() ? "Syncing..." : "No events");
        lv_obj_set_style_text_font(e, f->ui_md, 0);
        lv_obj_set_style_text_color(e, G3K_COL_TEXT_MUTED, 0);
        lv_obj_set_style_pad_all(e, 18, 0);
    }

    render_month_events();
    lv_obj_scroll_to_y(s_agenda_list, 0, LV_ANIM_OFF);
}

static void render_month_events(void)
{
    lv_obj_clean(s_month_list);
    size_t other = 0;
    if (s_events && s_ev_y == s_year && s_ev_m == s_month && s_event_n) {
        for (size_t i = 0; i < s_event_n; i++) {
            if (s_events[i].day == (uint8_t)s_day) continue;
            if (other == 0) g3k_ui_section_title(s_month_list, "THIS MONTH");
            char rstr[32];
            if (s_events[i].all_day) {
                snprintf(rstr, sizeof(rstr), "%02u-%02u All day", s_events[i].month, s_events[i].day);
            } else {
                snprintf(rstr, sizeof(rstr), "%02u-%02u %02u:%02u",
                         s_events[i].month, s_events[i].day, s_events[i].start_hour, s_events[i].start_min);
            }
            g3k_ui_menu_row(s_month_list, s_events[i].summary, rstr, false, false, 44, NULL, NULL);
            other++;
        }
    }
    lv_obj_set_hidden(s_month_list, other == 0);
}

static void create_grid(void)
{
    const g3k_fonts_t *f = g3k_fonts_get();

    /* Weekday header row */
    lv_obj_t *whdr = lv_obj_create(s_grid);
    lv_obj_set_size(whdr, LV_PCT(100), 34);
    lv_obj_set_style_bg_opa(whdr, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(whdr, 0, 0);
    lv_obj_set_style_pad_all(whdr, 0, 0);
    lv_obj_set_flex_flow(whdr, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(whdr, 4, 0);
    for (int c = 0; c < 7; c++) {
        lv_obj_t *cell = lv_obj_create(whdr);
        lv_obj_set_flex_grow(cell, 1);
        lv_obj_set_height(cell, LV_PCT(100));
        lv_obj_set_style_bg_opa(cell, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(cell, 0, 0);
        lv_obj_set_style_pad_all(cell, 0, 0);
        lv_obj_t *wl = lv_label_create(cell);
        lv_label_set_text(wl, k_wdays[c]);
        lv_obj_center(wl);
        lv_obj_set_style_text_font(wl, f->mono_sm, 0);
        lv_obj_set_style_text_color(wl, c >= 5 ? G3K_COL_TEXT_DIM : G3K_COL_TEXT_MUTED, 0);
    }

    for (int r = 0; r < 6; r++) {
        lv_obj_t *row = lv_obj_create(s_grid);
        lv_obj_set_width(row, LV_PCT(100));
        lv_obj_set_flex_grow(row, 1);
        lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(row, 0, 0);
        lv_obj_set_style_pad_all(row, 0, 0);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_style_pad_column(row, 4, 0);

        for (int c = 0; c < 7; c++) {
            lv_obj_t *cell = lv_button_create(row);
            lv_group_t *grp = hal_input_get_group();
            if (grp) lv_group_remove_obj(cell);
            lv_obj_set_flex_grow(cell, 1);
            lv_obj_set_height(cell, LV_PCT(100));
            lv_obj_set_style_radius(cell, 0, 0);
            lv_obj_set_style_shadow_width(cell, 0, 0);
            lv_obj_set_style_pad_all(cell, 4, 0);

            int idx = r * 7 + c;
            s_cells[idx] = cell;
            lv_obj_add_event_cb(cell, on_day_click, LV_EVENT_CLICKED, (void *)(intptr_t)idx);
            lv_obj_t *label = lv_label_create(cell);
            lv_obj_center(label);
            lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
            lv_obj_t *dot = lv_label_create(cell);
            lv_label_set_text(dot, "*");
            lv_obj_set_style_text_font(dot, f->mono_sm, 0);
            lv_obj_align(dot, LV_ALIGN_BOTTOM_MID, 0, -2);
            lv_obj_add_flag(dot, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

static void style_day(int day)
{
    const g3k_fonts_t *f = g3k_fonts_get();
    lv_obj_t *cell = s_cells[s_first + day - 1];
    lv_obj_t *label = lv_obj_get_child(cell, 0);
    lv_obj_t *dot   = lv_obj_get_child(cell, 1);
    bool selected = day == s_day;
    bool today = s_year == s_today_y && s_month == s_today_m && day == s_today_d;
    lv_obj_set_style_bg_color(cell, selected ? G3K_COL_FOCUS_BG : (today ? G3K_COL_SEL_BG : G3K_COL_SURFACE), 0);
    lv_obj_set_style_border_color(cell, today ? G3K_COL_ACCENT : G3K_COL_BORDER, 0);
    lv_obj_set_style_border_width(cell, today ? 2 : 1, 0);
    lv_obj_set_style_text_font(label, (selected || today) ? f->ui_bold_md : f->ui_md, 0);
    lv_obj_set_style_text_color(label, selected ? G3K_COL_FOCUS_FG : G3K_COL_TEXT, 0);
    if (dot) lv_obj_set_style_text_color(dot, selected ? G3K_COL_FOCUS_MUTED : G3K_COL_ACCENT, 0);
}

static void update_selection(void)
{
    if (s_selected == s_day) return;
    style_day(s_selected);
    style_day(s_day);
    s_selected = s_day;
    render_agenda();
}

static void render_calendar(void)
{
    if (!s_grid || !s_lbl_month) return;
    lv_label_set_text_fmt(s_lbl_month, "%s %d", k_months[s_month - 1], s_year);
    s_first = weekday_mon0(s_year, s_month, 1);
    s_selected = s_day;
    int dim = days_in_month(s_year, s_month);
    int prev_dim = s_month == 1 ? 31 : days_in_month(s_year, s_month - 1);
    for (int i = 0; i < 42; i++) {
        lv_obj_t *cell = s_cells[i];
        lv_obj_t *label = lv_obj_get_child(cell, 0);
        lv_obj_t *dot   = lv_obj_get_child(cell, 1);
        int d = i - s_first + 1;
        bool current = d >= 1 && d <= dim;
        lv_obj_set_clickable(cell, current);
        if (current) {
            lv_label_set_text_fmt(label, "%d", d);
            if (dot) lv_obj_set_hidden(dot, !day_has_event(s_year, s_month, d));
            style_day(d);
        } else {
            lv_label_set_text_fmt(label, "%d", d < 1 ? prev_dim + d : d - dim);
            if (dot) lv_obj_add_flag(dot, LV_OBJ_FLAG_HIDDEN);
            lv_obj_set_style_bg_color(cell, G3K_COL_BG, 0);
            lv_obj_set_style_border_color(cell, G3K_COL_BORDER, 0);
            lv_obj_set_style_border_width(cell, 1, 0);
            lv_obj_set_style_text_font(label, g3k_fonts_get()->ui_md, 0);
            lv_obj_set_style_text_color(label, G3K_COL_TEXT_DIM, 0);
        }
    }
    render_agenda();
}

static void ctx_today(void *ud) { (void)ud; jump_today(); }
static void ctx_sync(void *ud)  { (void)ud; g3k_caldav_sync_events_async(s_year, s_month); }

static void open_cal_ctx(void)
{
    const g3k_ctx_item_t items[] = {
        { "Today",    "T", ctx_today, NULL, NULL },
        { "Sync Now", "R", ctx_sync,  NULL, NULL },
    };
    ui_shell_open_ctx("CALENDAR", items, 2);
}

static bool cal_key_cb(uint32_t lv_key, uint8_t mod, uint8_t hid, void *ctx)
{
    (void)ctx;
    if (HAL_IS_MENU_KEY(lv_key, mod, hid)) { open_cal_ctx(); return true; }
    if (lv_key == LV_KEY_LEFT)  { hal_audio_play(HAL_SFX_NAV); move_day(-1); return true; }
    if (lv_key == LV_KEY_RIGHT) { hal_audio_play(HAL_SFX_NAV); move_day(1);  return true; }
    if (lv_key == LV_KEY_UP)    { hal_audio_play(HAL_SFX_NAV); move_day(-7); return true; }
    if (lv_key == LV_KEY_DOWN)  { hal_audio_play(HAL_SFX_NAV); move_day(7);  return true; }
    if (lv_key == '[' || hid == 0x4B) { hal_audio_play(HAL_SFX_NAV); change_month(-1); return true; }
    if (lv_key == ']' || hid == 0x4E) { hal_audio_play(HAL_SFX_NAV); change_month(1);  return true; }
    if (lv_key == 't' || lv_key == 'T') { hal_audio_play(HAL_SFX_CONFIRM); jump_today(); return true; }
    if (lv_key == 'r' || lv_key == 'R') { g3k_caldav_sync_events_async(s_year, s_month); return true; }
    if (lv_key == '\t' || lv_key == LV_KEY_NEXT || lv_key == LV_KEY_PREV) return true;
    return false;
}

static void cal_poll_cb(lv_timer_t *t)
{
    (void)t;
    uint32_t g = g3k_caldav_generation();
    if (g != s_last_gen) {
        s_last_gen = g;
        refresh_events_snapshot();
        render_calendar();
    }
}

void app_calendar_create(lv_obj_t *parent)
{
    const g3k_fonts_t *f = g3k_fonts_get();
    time_t now = time(NULL);
    struct tm tm_now = {0};
    localtime_r(&now, &tm_now);
    s_today_y = s_year  = tm_now.tm_year + 1900;
    s_today_m = s_month = tm_now.tm_mon + 1;
    s_today_d = s_day   = tm_now.tm_mday;

    s_root = g3k_ui_pane(parent, G3K_COL_BG);
    lv_obj_set_size(s_root, LV_PCT(100), LV_PCT(100));
    lv_obj_set_flex_flow(s_root, LV_FLEX_FLOW_ROW);

    /* Left: Gregorian month grid */
    lv_obj_t *left = g3k_ui_pane(s_root, G3K_COL_SURFACE);
    lv_obj_set_size(left, 760, LV_PCT(100));
    lv_obj_set_style_border_side(left, LV_BORDER_SIDE_RIGHT, 0);
    lv_obj_set_style_border_width(left, 1, 0);
    lv_obj_set_style_border_color(left, G3K_COL_BORDER, 0);
    lv_obj_set_flex_flow(left, LV_FLEX_FLOW_COLUMN);

    lv_obj_t *mbar = g3k_ui_subbar(left);
    s_lbl_month = lv_label_create(mbar);
    lv_obj_set_style_text_font(s_lbl_month, f->ui_bold_md, 0);
    lv_obj_set_style_text_color(s_lbl_month, G3K_COL_TEXT, 0);

    lv_obj_t *sp = lv_obj_create(mbar);
    lv_obj_set_flex_grow(sp, 1);
    lv_obj_set_height(sp, 1);
    lv_obj_set_style_bg_opa(sp, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(sp, 0, 0);

    g3k_ui_tab_btn(mbar, "< Prev", false, on_prev_m, NULL);
    g3k_ui_tab_btn(mbar, "Today",  false, on_today_btn, NULL);
    g3k_ui_tab_btn(mbar, "Next >", false, on_next_m, NULL);

    s_grid = g3k_ui_pane(left, G3K_COL_SURFACE);
    lv_obj_set_width(s_grid, LV_PCT(100));
    lv_obj_set_flex_grow(s_grid, 1);
    lv_obj_set_style_pad_all(s_grid, 10, 0);
    lv_obj_set_flex_flow(s_grid, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_grid, 4, 0);

    /* Right: Selected day agenda (Nextcloud CalDAV VEVENT) */
    lv_obj_t *right = g3k_ui_pane(s_root, G3K_COL_BG);
    lv_obj_set_flex_grow(right, 1);
    lv_obj_set_height(right, LV_PCT(100));
    lv_obj_set_flex_flow(right, LV_FLEX_FLOW_COLUMN);

    g3k_ui_pane_hdr(right, "AGENDA", "", &s_agenda_hdr);

    s_agenda_list = g3k_ui_pane(right, G3K_COL_BG);
    lv_obj_set_width(s_agenda_list, LV_PCT(100));
    lv_obj_set_flex_grow(s_agenda_list, 1);
    lv_obj_set_flex_flow(s_agenda_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scroll_dir(s_agenda_list, LV_DIR_VER);
    s_day_list = g3k_ui_pane(s_agenda_list, G3K_COL_BG);
    s_month_list = g3k_ui_pane(s_agenda_list, G3K_COL_BG);
    lv_obj_set_size(s_day_list, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_size(s_month_list, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(s_day_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_flow(s_month_list, LV_FLEX_FLOW_COLUMN);
    create_grid();

    const g3k_hint_t hints[] = {
        { "Arrows", "Day" },
        { "[/]",    "Month" },
        { "T",      "Today" },
        { "Alt+Z",  "Menu" },
        { "Esc",    "Home" },
    };
    ui_shell_set_hints(hints, sizeof(hints) / sizeof(hints[0]));

    g3k_caldav_load_cache();
    s_last_gen = g3k_caldav_generation();
    refresh_events_snapshot();
    render_calendar();

    ui_shell_set_app_key_cb(cal_key_cb, NULL);
    s_poll_tmr = lv_timer_create(cal_poll_cb, 250, NULL);
    g3k_caldav_sync_events_if_stale_async(s_year, s_month);
}

void app_calendar_destroy(void)
{
    ui_shell_set_app_key_cb(NULL, NULL);
    if (s_poll_tmr) { lv_timer_delete(s_poll_tmr); s_poll_tmr = NULL; }
    s_root = s_lbl_month = s_grid = s_agenda_hdr = s_agenda_list = NULL;
    s_day_list = s_month_list = NULL;
    memset(s_cells, 0, sizeof(s_cells));
    free(s_events);
    s_events  = NULL;
    s_event_n = 0;
}
