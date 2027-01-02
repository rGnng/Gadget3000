#include "apps/app_worldclock.h"
#include "core/sys_state.h"
#include "core/fonts.h"
#include "core/theme.h"
#include "ui/ui_shell.h"
#include "hal/hal_audio.h"
#include "hal/hal_input.h"
#include "app_config.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define WC_MAX_VIS_ROWS  6
#define WC_PICKER_VIS    7

static const char *const k_wday_names[7] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };

static const g3k_world_city_t k_city_db[] = {
    { "Tokyo",         "JST",   540 },
    { "Seoul",         "KST",   540 },
    { "Shanghai",      "CST",   480 },
    { "Beijing",       "CST",   480 },
    { "Hong Kong",     "HKT",   480 },
    { "Taipei",        "CST",   480 },
    { "Singapore",     "SGT",   480 },
    { "Sydney",        "AEDT",  660 },
    { "Melbourne",     "AEDT",  660 },
    { "Auckland",      "NZDT",  780 },
    { "Bangkok",       "ICT",   420 },
    { "Jakarta",       "WIB",   420 },
    { "Mumbai",        "IST",   330 },
    { "Dubai",         "GST",   240 },
    { "Moscow",        "MSK",   180 },
    { "Istanbul",      "TRT",   180 },
    { "Cairo",         "EET",   120 },
    { "Berlin",        "CET",    60 },
    { "Paris",         "CET",    60 },
    { "Zurich",        "CET",    60 },
    { "London",        "GMT",     0 },
    { "UTC",           "UTC",     0 },
    { "Sao Paulo",     "BRT",  -180 },
    { "New York",      "EST",  -300 },
    { "Toronto",       "EST",  -300 },
    { "Chicago",       "CST",  -360 },
    { "Denver",        "MST",  -420 },
    { "Los Angeles",   "PST",  -480 },
    { "San Francisco", "PST",  -480 },
    { "Seattle",       "PST",  -480 },
    { "Vancouver",     "PST",  -480 },
    { "Honolulu",      "HST",  -600 },
};
#define CITY_DB_LEN (sizeof(k_city_db) / sizeof(k_city_db[0]))

static lv_obj_t   *s_root          = NULL;
static lv_obj_t   *s_local_time    = NULL;
static lv_obj_t   *s_local_meta    = NULL;
static lv_obj_t   *s_scrub_badge   = NULL;
static lv_obj_t   *s_scrub_lbl     = NULL;
static lv_obj_t   *s_list_box      = NULL;
static lv_obj_t   *s_picker_scrim  = NULL;
static lv_obj_t   *s_picker_q_lbl  = NULL;
static lv_obj_t   *s_picker_list   = NULL;
static lv_font_t  *s_time_font     = NULL;
static lv_timer_t *s_ui_timer      = NULL;

static int  s_sel        = 0;
static int  s_scroll     = 0;
static int  s_scrub_min  = 0; /* Global offset in minutes (Left/Right ±30m, Shift ±1h) */
static bool s_picker_on  = false;
static char s_query[24]  = "";
static int  s_picker_idx = 0;

static void rebuild_list(void);
static void refresh_top(void);
static void update_hints(void);
static void close_picker(void);
static void open_picker(void);
static void rebuild_picker_rows(void);

static int local_utc_offset_min(time_t now)
{
    struct tm lt = {0}, gt = {0};
    localtime_r(&now, &lt);
    gmtime_r(&now, &gt);
    int dday = lt.tm_yday - gt.tm_yday;
    if (dday > 1) dday = -1;
    else if (dday < -1) dday = 1;
    return dday * 1440 + (lt.tm_hour - gt.tm_hour) * 60 + (lt.tm_min - gt.tm_min);
}

static void format_utc_off(int off_min, char *out, size_t sz)
{
    char sign = off_min >= 0 ? '+' : '-';
    int a = abs(off_min);
    if (a % 60 == 0) snprintf(out, sz, "UTC%c%d", sign, a / 60);
    else             snprintf(out, sz, "UTC%c%d:%02d", sign, a / 60, a % 60);
}

static void format_hm(int hh, int mm, bool use_24h, char *out, size_t sz)
{
    if (use_24h) {
        snprintf(out, sz, "%02d:%02d", hh, mm);
    } else {
        int h12 = hh % 12;
        if (h12 == 0) h12 = 12;
        snprintf(out, sz, "%d:%02d %s", h12, mm, hh >= 12 ? "PM" : "AM");
    }
}

static bool ci_contains(const char *hay, const char *needle)
{
    if (!needle || !needle[0]) return true;
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < nlen && p[i] &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            i++;
        }
        if (i == nlen) return true;
    }
    return false;
}

static size_t collect_picker_matches(int *out_idx, size_t max_out)
{
    g3k_world_city_t cur[G3K_MAX_WORLD_CITIES];
    size_t cur_n = 0;
    g3k_state_lock();
    cur_n = g3k_state_get()->world_city_count;
    if (cur_n > G3K_MAX_WORLD_CITIES) cur_n = G3K_MAX_WORLD_CITIES;
    if (cur_n > 0) memcpy(cur, g3k_state_get()->world_cities, cur_n * sizeof(g3k_world_city_t));
    g3k_state_unlock();

    size_t n = 0;
    for (size_t i = 0; i < CITY_DB_LEN && n < max_out; i++) {
        bool dup = false;
        for (size_t j = 0; j < cur_n; j++) {
            if (strcmp(cur[j].city, k_city_db[i].city) == 0) { dup = true; break; }
        }
        if (dup) continue;
        if (!ci_contains(k_city_db[i].city, s_query) && !ci_contains(k_city_db[i].tz, s_query)) {
            continue;
        }
        out_idx[n++] = (int)i;
    }
    return n;
}

static void add_city_from_db(int db_idx)
{
    if (db_idx < 0 || (size_t)db_idx >= CITY_DB_LEN) return;
    bool added = false;
    g3k_state_lock();
    g3k_state_t *st = g3k_state_get();
    if (st->world_city_count < G3K_MAX_WORLD_CITIES) {
        st->world_cities[st->world_city_count] = k_city_db[db_idx];
        s_sel = (int)st->world_city_count;
        st->world_city_count++;
        added = true;
    }
    g3k_state_unlock();
    if (added) {
        g3k_state_save_world_clocks();
        hal_audio_play(HAL_SFX_CONFIRM);
    }
    close_picker();
    rebuild_list();
    update_hints();
}

static void remove_selected_city(void)
{
    bool ok = false;
    g3k_state_lock();
    g3k_state_t *st = g3k_state_get();
    if (s_sel >= 0 && (size_t)s_sel < st->world_city_count) {
        if ((size_t)(s_sel + 1) < st->world_city_count) {
            memmove(&st->world_cities[s_sel], &st->world_cities[s_sel + 1],
                    (st->world_city_count - (size_t)s_sel - 1) * sizeof(g3k_world_city_t));
        }
        st->world_city_count--;
        if (s_sel >= (int)st->world_city_count && s_sel > 0) s_sel--;
        ok = true;
    }
    g3k_state_unlock();
    if (ok) {
        g3k_state_save_world_clocks();
        hal_audio_play(HAL_SFX_BACK);
        rebuild_list();
        update_hints();
    }
}

/* ==================== TOUCH EVENTS ==================== */
static void on_row_click(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    s_sel = idx;
    hal_audio_play(HAL_SFX_NAV);
    rebuild_list();
}

static void on_scrub_click(lv_event_t *e)
{
    (void)e;
    s_scrub_min = 0;
    hal_audio_play(HAL_SFX_BACK);
    refresh_top();
    rebuild_list();
    update_hints();
}

static void on_picker_row_click(lv_event_t *e)
{
    int db_idx = (int)(intptr_t)lv_event_get_user_data(e);
    add_city_from_db(db_idx);
}

/* ==================== CITY PICKER OVERLAY ==================== */
static void close_picker(void)
{
    if (s_picker_scrim) {
        lv_obj_delete(s_picker_scrim);
        s_picker_scrim = NULL;
    }
    s_picker_q_lbl = NULL;
    s_picker_list  = NULL;
    s_picker_on    = false;
    s_query[0]     = '\0';
    update_hints();
}

static void on_picker_scrim_click(lv_event_t *e)
{
    if (lv_event_get_target(e) == s_picker_scrim) {
        hal_audio_play(HAL_SFX_BACK);
        close_picker();
    }
}

static void on_add_btn_click(lv_event_t *e)
{
    (void)e;
    open_picker();
}

static void rebuild_picker_rows(void)
{
    if (!s_picker_list) return;
    lv_obj_clean(s_picker_list);

    if (s_picker_q_lbl) {
        lv_label_set_text(s_picker_q_lbl, s_query[0] ? s_query : "Search city...");
        lv_obj_set_style_text_color(s_picker_q_lbl, s_query[0] ? G3K_COL_TEXT : G3K_COL_TEXT_DIM, 0);
    }

    const g3k_fonts_t *f = g3k_fonts_get();
    int matches[CITY_DB_LEN];
    size_t n = collect_picker_matches(matches, CITY_DB_LEN);
    if (n == 0) {
        s_picker_idx = 0;
        lv_obj_t *r = lv_obj_create(s_picker_list);
        lv_obj_set_size(r, LV_PCT(100), 52);
        lv_obj_remove_flag(r, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_style_bg_opa(r, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(r, 0, 0);
        lv_obj_t *l = lv_label_create(r);
        lv_label_set_text(l, "No match");
        lv_obj_set_style_text_font(l, f->mono_sm, 0);
        lv_obj_set_style_text_color(l, G3K_COL_TEXT_DIM, 0);
        lv_obj_align(l, LV_ALIGN_LEFT_MID, 16, 0);
        return;
    }
    if (s_picker_idx >= (int)n) s_picker_idx = (int)n - 1;
    if (s_picker_idx < 0) s_picker_idx = 0;

    lv_obj_t *foc_row = NULL;
    for (size_t i = 0; i < n; i++) {
        const g3k_world_city_t *c = &k_city_db[matches[i]];
        bool foc = ((int)i == s_picker_idx);
        lv_obj_t *r = lv_obj_create(s_picker_list);
        if (foc) foc_row = r;
        lv_obj_set_size(r, LV_PCT(100), 52);
        lv_obj_remove_flag(r, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(r, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_bg_color(r, foc ? G3K_COL_FOCUS_BG : G3K_COL_BG, 0);
        lv_obj_set_style_bg_opa(r, LV_OPA_COVER, 0);
        lv_obj_set_style_border_side(r, LV_BORDER_SIDE_BOTTOM, 0);
        lv_obj_set_style_border_color(r, G3K_COL_BORDER, 0);
        lv_obj_set_style_border_width(r, 1, 0);
        lv_obj_set_style_radius(r, 0, 0);
        lv_obj_set_style_pad_hor(r, 20, 0);
        lv_obj_set_style_pad_ver(r, 0, 0);
        lv_obj_set_flex_flow(r, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(r, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_add_event_cb(r, on_picker_row_click, LV_EVENT_CLICKED, (void *)(intptr_t)matches[i]);

        lv_obj_t *cl = lv_label_create(r);
        lv_label_set_text(cl, c->city);
        lv_obj_set_style_text_font(cl, f->ui_md, 0);
        lv_obj_set_style_text_color(cl, foc ? G3K_COL_FOCUS_FG : G3K_COL_TEXT, 0);
        lv_obj_add_flag(cl, LV_OBJ_FLAG_EVENT_BUBBLE);

        char obuf[16], rbuf[32];
        format_utc_off(c->utc_offset_min, obuf, sizeof(obuf));
        snprintf(rbuf, sizeof(rbuf), "%s  %s", c->tz, obuf);
        lv_obj_t *rl = lv_label_create(r);
        lv_label_set_text(rl, rbuf);
        lv_obj_set_style_text_font(rl, f->mono_sm, 0);
        lv_obj_set_style_text_color(rl, foc ? G3K_COL_FOCUS_MUTED : G3K_COL_TEXT_MUTED, 0);
        lv_obj_add_flag(rl, LV_OBJ_FLAG_EVENT_BUBBLE);
    }
    if (foc_row) lv_obj_scroll_to_view(foc_row, LV_ANIM_OFF);
}

static void open_picker(void)
{
    g3k_state_lock();
    size_t cnt = g3k_state_get()->world_city_count;
    g3k_state_unlock();
    if (cnt >= G3K_MAX_WORLD_CITIES) {
        hal_audio_play(HAL_SFX_ERROR);
        ui_shell_toast("Max 12 cities");
        return;
    }
    if (s_picker_scrim) close_picker();
    hal_audio_play(HAL_SFX_MENU);
    s_picker_on = true;
    s_query[0] = '\0';
    s_picker_idx = 0;

    const g3k_fonts_t *f = g3k_fonts_get();
    s_picker_scrim = lv_obj_create(lv_layer_top());
    lv_obj_set_size(s_picker_scrim, G3K_SCREEN_W, G3K_CONTENT_H);
    lv_obj_align(s_picker_scrim, LV_ALIGN_TOP_LEFT, 0, G3K_STATUS_BAR_H);
    lv_obj_remove_flag(s_picker_scrim, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(s_picker_scrim, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_picker_scrim, LV_OPA_60, 0);
    lv_obj_set_style_border_width(s_picker_scrim, 0, 0);
    lv_obj_set_style_radius(s_picker_scrim, 0, 0);
    lv_obj_set_style_pad_all(s_picker_scrim, 0, 0);
    lv_obj_add_event_cb(s_picker_scrim, on_picker_scrim_click, LV_EVENT_CLICKED, NULL);

    lv_obj_t *box = lv_obj_create(s_picker_scrim);
    lv_obj_set_size(box, 560, 460);
    lv_obj_center(box);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(box, G3K_COL_CTX_BG, 0);
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(box, G3K_COL_CTX_BORDER, 0);
    lv_obj_set_style_border_width(box, 1, 0);
    lv_obj_set_style_radius(box, 0, 0);
    lv_obj_set_style_pad_all(box, 0, 0);
    lv_obj_set_flex_flow(box, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(box, 0, 0);

    g3k_ui_pane_hdr(box, "ADD CITY", "", NULL);

    lv_obj_t *in_bar = lv_obj_create(box);
    lv_obj_set_size(in_bar, LV_PCT(100), 48);
    lv_obj_remove_flag(in_bar, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(in_bar, G3K_COL_SURFACE_ALT, 0);
    lv_obj_set_style_bg_opa(in_bar, LV_OPA_COVER, 0);
    lv_obj_set_style_border_side(in_bar, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_color(in_bar, G3K_COL_BORDER_STRONG, 0);
    lv_obj_set_style_border_width(in_bar, 1, 0);
    lv_obj_set_style_radius(in_bar, 0, 0);
    lv_obj_set_style_pad_hor(in_bar, 18, 0);
    lv_obj_set_flex_flow(in_bar, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(in_bar, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(in_bar, 10, 0);

    lv_obj_t *sl = lv_label_create(in_bar);
    lv_label_set_text(sl, "/");
    lv_obj_set_style_text_font(sl, f->mono_md, 0);
    lv_obj_set_style_text_color(sl, G3K_COL_TEXT_MUTED, 0);

    s_picker_q_lbl = lv_label_create(in_bar);
    lv_obj_set_style_text_font(s_picker_q_lbl, f->mono_md, 0);

    s_picker_list = lv_obj_create(box);
    lv_obj_set_width(s_picker_list, LV_PCT(100));
    lv_obj_set_flex_grow(s_picker_list, 1);
    lv_obj_set_scroll_dir(s_picker_list, LV_DIR_VER);
    lv_obj_set_style_bg_opa(s_picker_list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_picker_list, 0, 0);
    lv_obj_set_style_pad_all(s_picker_list, 0, 0);
    lv_obj_set_flex_flow(s_picker_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_picker_list, 0, 0);

    rebuild_picker_rows();
    update_hints();
}

/* ==================== MAIN RENDERING ==================== */
static void refresh_top(void)
{
    if (!s_local_time || !s_local_meta) return;
    time_t now = time(NULL) + (time_t)s_scrub_min * 60;
    struct tm lt = {0};
    localtime_r(&now, &lt);

    int loc_off = local_utc_offset_min(now);
    char tbuf[16];
    if (s_scrub_min == 0) snprintf(tbuf, sizeof(tbuf), "%02d:%02d:%02d", lt.tm_hour, lt.tm_min, lt.tm_sec);
    else                  snprintf(tbuf, sizeof(tbuf), "%02d:%02d", lt.tm_hour, lt.tm_min);
    if (strcmp(lv_label_get_text(s_local_time), tbuf) != 0) lv_label_set_text(s_local_time, tbuf);

    char obuf[16], mbuf[48];
    format_utc_off(loc_off, obuf, sizeof(obuf));
    snprintf(mbuf, sizeof(mbuf), "%s %02d-%02d   %s",
             k_wday_names[lt.tm_wday % 7], lt.tm_mon + 1, lt.tm_mday, obuf);
    if (strcmp(lv_label_get_text(s_local_meta), mbuf) != 0) lv_label_set_text(s_local_meta, mbuf);

    if (s_scrub_badge && s_scrub_lbl) {
        if (s_scrub_min != 0) {
            int a = abs(s_scrub_min);
            char sign = s_scrub_min > 0 ? '+' : '-';
            char sbuf[24];
            if (a < 60)          snprintf(sbuf, sizeof(sbuf), "%c%dm", sign, a);
            else if (a % 60 == 0) snprintf(sbuf, sizeof(sbuf), "%c%dh", sign, a / 60);
            else                 snprintf(sbuf, sizeof(sbuf), "%c%dh %02dm", sign, a / 60, a % 60);
            if (strcmp(lv_label_get_text(s_scrub_lbl), sbuf) != 0) lv_label_set_text(s_scrub_lbl, sbuf);
            lv_obj_remove_flag(s_scrub_badge, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s_scrub_badge, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

static void rebuild_list(void)
{
    if (!s_list_box) return;
    lv_obj_clean(s_list_box);

    const g3k_fonts_t *f = g3k_fonts_get();
    g3k_world_city_t cities[G3K_MAX_WORLD_CITIES];
    size_t cnt = 0;
    bool use_24h = true;

    g3k_state_lock();
    const g3k_state_t *st = g3k_state_get();
    cnt = st->world_city_count;
    if (cnt > G3K_MAX_WORLD_CITIES) cnt = G3K_MAX_WORLD_CITIES;
    if (cnt > 0) memcpy(cities, st->world_cities, cnt * sizeof(g3k_world_city_t));
    use_24h = st->settings.use_24h;
    g3k_state_unlock();

    if (cnt == 0) s_sel = 0;
    else if (s_sel >= (int)cnt) s_sel = (int)cnt - 1;
    if (s_sel < 0) s_sel = 0;

    if (s_sel < s_scroll) s_scroll = s_sel;
    if (s_sel >= s_scroll + WC_MAX_VIS_ROWS) s_scroll = s_sel - WC_MAX_VIS_ROWS + 1;
    if (s_scroll < 0) s_scroll = 0;

    time_t now_utc = time(NULL) + (time_t)s_scrub_min * 60;
    int loc_off = local_utc_offset_min(now_utc);
    struct tm lt = {0};
    localtime_r(&now_utc, &lt);
    int loc_day_key = (lt.tm_year + 1900) * 10000 + (lt.tm_mon + 1) * 100 + lt.tm_mday;

    size_t vis_n = 0;
    for (int vi = 0; vi < WC_MAX_VIS_ROWS; vi++) {
        int idx = s_scroll + vi;
        if (idx >= (int)cnt) break;
        vis_n++;
        const g3k_world_city_t *c = &cities[idx];
        bool foc = (idx == s_sel);

        time_t ct_epoch = now_utc + (time_t)c->utc_offset_min * 60;
        struct tm ct = {0};
        gmtime_r(&ct_epoch, &ct);
        int c_day_key = (ct.tm_year + 1900) * 10000 + (ct.tm_mon + 1) * 100 + ct.tm_mday;

        lv_obj_t *row = lv_obj_create(s_list_box);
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
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_add_event_cb(row, on_row_click, LV_EVENT_CLICKED, (void *)(intptr_t)idx);

        /* Col 1: City + TZ/UTC (280px) */
        lv_obj_t *c1 = lv_obj_create(row);
        lv_obj_set_size(c1, 280, LV_SIZE_CONTENT);
        lv_obj_remove_flag(c1, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(c1, LV_OBJ_FLAG_EVENT_BUBBLE);
        lv_obj_set_style_bg_opa(c1, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(c1, 0, 0);
        lv_obj_set_style_pad_all(c1, 0, 0);
        lv_obj_set_flex_flow(c1, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_pad_row(c1, 2, 0);

        lv_obj_t *cn = lv_label_create(c1);
        lv_label_set_text(cn, c->city);
        lv_obj_set_style_text_font(cn, f->ui_lg, 0);
        lv_obj_set_style_text_color(cn, foc ? G3K_COL_FOCUS_FG : G3K_COL_TEXT, 0);
        lv_obj_add_flag(cn, LV_OBJ_FLAG_EVENT_BUBBLE);

        char ubuf[16], tzbuf[32];
        format_utc_off(c->utc_offset_min, ubuf, sizeof(ubuf));
        snprintf(tzbuf, sizeof(tzbuf), "%s  %s", c->tz, ubuf);
        lv_obj_t *tz = lv_label_create(c1);
        lv_label_set_text(tz, tzbuf);
        lv_obj_set_style_text_font(tz, f->mono_sm, 0);
        lv_obj_set_style_text_color(tz, foc ? G3K_COL_FOCUS_MUTED : G3K_COL_TEXT_DIM, 0);
        lv_obj_add_flag(tz, LV_OBJ_FLAG_EVENT_BUBBLE);

        /* Col 2: Diff & +/-1d (150px) */
        int diff_min = (int)c->utc_offset_min - loc_off;
        char dbuf[24];
        const char *drel = (c_day_key > loc_day_key) ? " +1d" : ((c_day_key < loc_day_key) ? " -1d" : "");
        if (diff_min == 0) {
            snprintf(dbuf, sizeof(dbuf), "Same%s", drel);
        } else if (abs(diff_min) % 60 == 0) {
            snprintf(dbuf, sizeof(dbuf), "%+dh%s", diff_min / 60, drel);
        } else {
            snprintf(dbuf, sizeof(dbuf), "%c%d:%02d%s", diff_min > 0 ? '+' : '-',
                     abs(diff_min) / 60, abs(diff_min) % 60, drel);
        }
        lv_obj_t *dl = lv_label_create(row);
        lv_obj_set_width(dl, 150);
        lv_label_set_text(dl, dbuf);
        lv_obj_set_style_text_font(dl, f->mono_md, 0);
        lv_obj_set_style_text_color(dl, foc ? G3K_COL_FOCUS_MUTED : G3K_COL_TEXT_MUTED, 0);
        lv_obj_add_flag(dl, LV_OBJ_FLAG_EVENT_BUBBLE);

        /* Col 3: 24-hour day/night bar (420px centered) */
        lv_obj_t *bar = lv_obj_create(row);
        lv_obj_set_size(bar, 420, 20);
        lv_obj_remove_flag(bar, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(bar, LV_OBJ_FLAG_EVENT_BUBBLE);
        lv_obj_set_style_bg_opa(bar, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(bar, 0, 0);
        lv_obj_set_style_pad_all(bar, 0, 0);
        lv_obj_set_flex_flow(bar, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(bar, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(bar, 3, 0);

        for (int h = 0; h < 24; h++) {
            bool is_now = (h == ct.tm_hour);
            bool is_day = (h >= 7 && h < 19);
            lv_obj_t *seg = lv_obj_create(bar);
            lv_obj_set_height(seg, is_now ? 18 : 8);
            lv_obj_set_flex_grow(seg, 1);
            lv_obj_remove_flag(seg, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_add_flag(seg, LV_OBJ_FLAG_EVENT_BUBBLE);
            lv_obj_set_style_border_width(seg, 0, 0);
            lv_obj_set_style_radius(seg, 0, 0);
            lv_obj_set_style_pad_all(seg, 0, 0);
            if (foc) {
                lv_obj_set_style_bg_color(seg, G3K_COL_FOCUS_FG, 0);
                lv_obj_set_style_bg_opa(seg, is_now ? LV_OPA_COVER : (is_day ? LV_OPA_50 : LV_OPA_20), 0);
            } else {
                lv_obj_set_style_bg_color(seg, is_now ? G3K_COL_TEXT : (is_day ? G3K_COL_BORDER_STRONG : G3K_COL_BORDER), 0);
                lv_obj_set_style_bg_opa(seg, LV_OPA_COVER, 0);
            }
        }

        /* Col 4: Right-aligned digital clock + DAY/NIGHT weekday (220px) */
        lv_obj_t *c4 = lv_obj_create(row);
        lv_obj_set_size(c4, 220, LV_SIZE_CONTENT);
        lv_obj_remove_flag(c4, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(c4, LV_OBJ_FLAG_EVENT_BUBBLE);
        lv_obj_set_style_bg_opa(c4, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(c4, 0, 0);
        lv_obj_set_style_pad_all(c4, 0, 0);
        lv_obj_set_flex_flow(c4, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_flex_align(c4, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_END);
        lv_obj_set_style_pad_row(c4, 2, 0);

        char tbuf[16];
        format_hm(ct.tm_hour, ct.tm_min, use_24h, tbuf, sizeof(tbuf));
        lv_obj_t *tl = lv_label_create(c4);
        lv_label_set_text(tl, tbuf);
        lv_obj_set_style_text_font(tl, s_time_font ? s_time_font : f->ui_xl, 0);
        lv_obj_set_style_text_color(tl, foc ? G3K_COL_FOCUS_FG : G3K_COL_TEXT, 0);
        lv_obj_add_flag(tl, LV_OBJ_FLAG_EVENT_BUBBLE);

        char daybuf[20];
        snprintf(daybuf, sizeof(daybuf), "%s  %s",
                 (ct.tm_hour >= 7 && ct.tm_hour < 19) ? "DAY" : "NIGHT",
                 k_wday_names[ct.tm_wday % 7]);
        lv_obj_t *wl = lv_label_create(c4);
        lv_label_set_text(wl, daybuf);
        lv_obj_set_style_text_font(wl, f->mono_sm, 0);
        lv_obj_set_style_text_color(wl, foc ? G3K_COL_FOCUS_MUTED : G3K_COL_TEXT_MUTED, 0);
        lv_obj_add_flag(wl, LV_OBJ_FLAG_EVENT_BUBBLE);
    }

    if (cnt == 0) {
        lv_obj_t *empty = lv_obj_create(s_list_box);
        lv_obj_set_width(empty, LV_PCT(100));
        lv_obj_set_flex_grow(empty, 1);
        lv_obj_remove_flag(empty, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_style_bg_opa(empty, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(empty, 0, 0);
        lv_obj_t *el = lv_label_create(empty);
        lv_label_set_text(el, "No cities");
        lv_obj_set_style_text_font(el, f->mono_md, 0);
        lv_obj_set_style_text_color(el, G3K_COL_TEXT_DIM, 0);
        lv_obj_center(el);
        ui_shell_set_status_right("");
        return;
    }

    /* Invisible flex spacers so rows keep uniform 1/6 height */
    for (size_t i = vis_n; i < WC_MAX_VIS_ROWS; i++) {
        lv_obj_t *sp = lv_obj_create(s_list_box);
        lv_obj_set_width(sp, LV_PCT(100));
        lv_obj_set_flex_grow(sp, 1);
        lv_obj_remove_flag(sp, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_style_bg_opa(sp, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(sp, 0, 0);
        lv_obj_set_style_pad_all(sp, 0, 0);
    }

    if (cnt > WC_MAX_VIS_ROWS) {
        char sr[16];
        snprintf(sr, sizeof(sr), "%d/%u", s_sel + 1, (unsigned)cnt);
        ui_shell_set_status_right(sr);
    } else {
        ui_shell_set_status_right("");
    }
}

static void update_hints(void)
{
    if (s_picker_on) {
        static const g3k_hint_t hp[] = {
            { "Type", "Filter" }, { "Up/Down", "Select" }, { "Enter", "Add" }, { "Esc", "Close" },
        };
        ui_shell_set_hints(hp, sizeof(hp) / sizeof(hp[0]));
    } else {
        g3k_state_lock();
        size_t cnt = g3k_state_get()->world_city_count;
        g3k_state_unlock();
        g3k_hint_t hw[7];
        size_t n = 0;
        if (cnt > 1) hw[n++] = (g3k_hint_t){ "Up/Down", "City" };
        hw[n++] = (g3k_hint_t){ "Left/Right", "+/-30m" };
        if (s_scrub_min != 0) hw[n++] = (g3k_hint_t){ "0", "Now" };
        if (cnt < G3K_MAX_WORLD_CITIES) hw[n++] = (g3k_hint_t){ "A", "Add" };
        if (cnt > 0) hw[n++] = (g3k_hint_t){ "Del", "Remove" };
        if (cnt > 1) hw[n++] = (g3k_hint_t){ "Shift+Up/Dn", "Move" };
        hw[n++] = (g3k_hint_t){ "Esc", s_scrub_min != 0 ? "Reset" : "Home" };
        ui_shell_set_hints(hw, n);
    }
}

static int s_last_min = -1;
static void ui_timer_cb(lv_timer_t *t)
{
    (void)t;
    refresh_top();
    time_t now = time(NULL);
    struct tm lt = {0};
    localtime_r(&now, &lt);
    if (lt.tm_min != s_last_min) {
        s_last_min = lt.tm_min;
        rebuild_list();
    }
}

/* ==================== KEYBOARD HANDLER ==================== */
static bool world_key_cb(uint32_t lv_key, uint8_t mod, uint8_t hid, void *ctx)
{
    (void)hid; (void)ctx;
    bool ctrl  = (mod & (HAL_MOD_LCTRL  | HAL_MOD_RCTRL))  != 0;
    bool shift = (mod & (HAL_MOD_LSHIFT | HAL_MOD_RSHIFT)) != 0;
    bool alt   = (mod & (HAL_MOD_LALT   | HAL_MOD_RALT))   != 0;

    if (s_picker_on) {
        int matches[CITY_DB_LEN];
        size_t n = collect_picker_matches(matches, CITY_DB_LEN);

        if (lv_key == LV_KEY_ESC) {
            hal_audio_play(HAL_SFX_BACK);
            close_picker();
            return true;
        }
        if (lv_key == LV_KEY_UP && n > 0) {
            s_picker_idx = (s_picker_idx + (int)n - 1) % (int)n;
            hal_audio_play(HAL_SFX_NAV);
            rebuild_picker_rows();
            return true;
        }
        if (lv_key == LV_KEY_DOWN && n > 0) {
            s_picker_idx = (s_picker_idx + 1) % (int)n;
            hal_audio_play(HAL_SFX_NAV);
            rebuild_picker_rows();
            return true;
        }
        if (lv_key == LV_KEY_ENTER && n > 0 && s_picker_idx < (int)n) {
            add_city_from_db(matches[s_picker_idx]);
            return true;
        }
        if (lv_key == LV_KEY_BACKSPACE) {
            size_t len = strlen(s_query);
            if (len > 0) {
                s_query[len - 1] = '\0';
                s_picker_idx = 0;
                hal_audio_play(HAL_SFX_BACK);
                rebuild_picker_rows();
            }
            return true;
        }
        if (!ctrl && !alt && lv_key >= 0x20 && lv_key <= 0x7E) {
            size_t len = strlen(s_query);
            if (len + 1 < sizeof(s_query)) {
                s_query[len] = (char)lv_key;
                s_query[len + 1] = '\0';
                s_picker_idx = 0;
                hal_audio_play(HAL_SFX_NAV);
                rebuild_picker_rows();
            }
            return true;
        }
        return true;
    }

    if (lv_key == LV_KEY_ESC) {
        if (s_scrub_min != 0) {
            s_scrub_min = 0;
            hal_audio_play(HAL_SFX_BACK);
            refresh_top();
            rebuild_list();
            update_hints();
            return true;
        }
        hal_audio_play(HAL_SFX_BACK);
        ui_shell_open_app(G3K_APP_LAUNCHER);
        return true;
    }

    g3k_state_lock();
    size_t cnt = g3k_state_get()->world_city_count;
    g3k_state_unlock();

    if (lv_key == LV_KEY_UP && cnt > 0) {
        if (shift && s_sel > 0) {
            g3k_state_lock();
            g3k_world_city_t *wc = g3k_state_get()->world_cities;
            g3k_world_city_t tmp = wc[s_sel - 1];
            wc[s_sel - 1] = wc[s_sel];
            wc[s_sel] = tmp;
            g3k_state_unlock();
            s_sel--;
            g3k_state_save_world_clocks();
            hal_audio_play(HAL_SFX_CONFIRM);
        } else {
            s_sel = (s_sel + (int)cnt - 1) % (int)cnt;
            hal_audio_play(HAL_SFX_NAV);
        }
        rebuild_list();
        return true;
    }
    if (lv_key == LV_KEY_DOWN && cnt > 0) {
        if (shift && s_sel + 1 < (int)cnt) {
            g3k_state_lock();
            g3k_world_city_t *wc = g3k_state_get()->world_cities;
            g3k_world_city_t tmp = wc[s_sel + 1];
            wc[s_sel + 1] = wc[s_sel];
            wc[s_sel] = tmp;
            g3k_state_unlock();
            s_sel++;
            g3k_state_save_world_clocks();
            hal_audio_play(HAL_SFX_CONFIRM);
        } else {
            s_sel = (s_sel + 1) % (int)cnt;
            hal_audio_play(HAL_SFX_NAV);
        }
        rebuild_list();
        return true;
    }
    if (lv_key == LV_KEY_LEFT) {
        bool was_zero = (s_scrub_min == 0);
        s_scrub_min -= shift ? 60 : 30;
        hal_audio_play(HAL_SFX_NAV);
        refresh_top();
        rebuild_list();
        if (was_zero != (s_scrub_min == 0)) update_hints();
        return true;
    }
    if (lv_key == LV_KEY_RIGHT) {
        bool was_zero = (s_scrub_min == 0);
        s_scrub_min += shift ? 60 : 30;
        hal_audio_play(HAL_SFX_NAV);
        refresh_top();
        rebuild_list();
        if (was_zero != (s_scrub_min == 0)) update_hints();
        return true;
    }
    if (!ctrl && !alt && (lv_key == '0' || lv_key == 'r' || lv_key == 'R')) {
        if (s_scrub_min != 0) {
            s_scrub_min = 0;
            hal_audio_play(HAL_SFX_BACK);
            refresh_top();
            rebuild_list();
            update_hints();
        }
        return true;
    }
    if (!ctrl && !alt && (lv_key == 'a' || lv_key == 'A' || lv_key == 'n' || lv_key == 'N')) {
        open_picker();
        return true;
    }
    if ((lv_key == LV_KEY_DEL || (!ctrl && !alt && (lv_key == 'd' || lv_key == 'D'))) && cnt > 0) {
        remove_selected_city();
        return true;
    }

    return false;
}

/* ==================== LIFECYCLE ==================== */
void app_worldclock_create(lv_obj_t *parent)
{
    const g3k_fonts_t *f = g3k_fonts_get();
    s_scrub_min = 0;
    s_picker_on = false;
    s_last_min  = -1;

    if (!s_time_font) {
        s_time_font = g3k_fonts_create_mono_px(38, 48 * 1024);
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

    /* Top 84px local clock header */
    lv_obj_t *top = lv_obj_create(s_root);
    lv_obj_set_size(top, LV_PCT(100), 84);
    lv_obj_remove_flag(top, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(top, G3K_COL_SURFACE_ALT, 0);
    lv_obj_set_style_bg_opa(top, LV_OPA_COVER, 0);
    lv_obj_set_style_border_side(top, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_color(top, G3K_COL_BORDER_STRONG, 0);
    lv_obj_set_style_border_width(top, 1, 0);
    lv_obj_set_style_radius(top, 0, 0);
    lv_obj_set_style_pad_hor(top, 32, 0);
    lv_obj_set_style_pad_ver(top, 0, 0);
    lv_obj_set_flex_flow(top, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(top, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    lv_obj_t *tl_grp = lv_obj_create(top);
    lv_obj_set_size(tl_grp, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_remove_flag(tl_grp, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_opa(tl_grp, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(tl_grp, 0, 0);
    lv_obj_set_style_pad_all(tl_grp, 0, 0);
    lv_obj_set_flex_flow(tl_grp, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(tl_grp, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(tl_grp, 22, 0);

    s_local_time = lv_label_create(tl_grp);
    lv_label_set_text(s_local_time, "00:00:00");
    lv_obj_set_style_text_font(s_local_time, s_time_font ? s_time_font : f->ui_xl, 0);
    lv_obj_set_style_text_color(s_local_time, G3K_COL_TEXT, 0);

    s_local_meta = lv_label_create(tl_grp);
    lv_label_set_text(s_local_meta, "");
    lv_obj_set_style_text_font(s_local_meta, f->mono_md, 0);
    lv_obj_set_style_text_color(s_local_meta, G3K_COL_TEXT_MUTED, 0);

    lv_obj_t *tr_grp = lv_obj_create(top);
    lv_obj_set_size(tr_grp, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_remove_flag(tr_grp, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_opa(tr_grp, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(tr_grp, 0, 0);
    lv_obj_set_style_pad_all(tr_grp, 0, 0);
    lv_obj_set_flex_flow(tr_grp, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(tr_grp, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(tr_grp, 12, 0);

    s_scrub_badge = lv_obj_create(tr_grp);
    lv_obj_set_size(s_scrub_badge, LV_SIZE_CONTENT, 36);
    lv_obj_remove_flag(s_scrub_badge, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_scrub_badge, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_style_bg_opa(s_scrub_badge, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_color(s_scrub_badge, G3K_COL_WARN, 0);
    lv_obj_set_style_border_width(s_scrub_badge, 1, 0);
    lv_obj_set_style_radius(s_scrub_badge, 0, 0);
    lv_obj_set_style_pad_hor(s_scrub_badge, 12, 0);
    lv_obj_set_style_pad_ver(s_scrub_badge, 0, 0);
    lv_obj_set_flex_flow(s_scrub_badge, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(s_scrub_badge, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_add_event_cb(s_scrub_badge, on_scrub_click, LV_EVENT_CLICKED, NULL);

    s_scrub_lbl = lv_label_create(s_scrub_badge);
    lv_label_set_text(s_scrub_lbl, "");
    lv_obj_set_style_text_font(s_scrub_lbl, f->mono_sm, 0);
    lv_obj_set_style_text_color(s_scrub_lbl, G3K_COL_WARN, 0);
    lv_obj_add_flag(s_scrub_lbl, LV_OBJ_FLAG_EVENT_BUBBLE);

    lv_obj_t *badd = g3k_ui_btn_outline(tr_grp, "+ Add", on_add_btn_click, NULL);
    lv_obj_set_height(badd, 36);
    if (hal_input_get_group()) lv_group_remove_obj(badd);

    /* 6-row city list */
    s_list_box = lv_obj_create(s_root);
    lv_obj_set_width(s_list_box, LV_PCT(100));
    lv_obj_set_flex_grow(s_list_box, 1);
    lv_obj_remove_flag(s_list_box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_opa(s_list_box, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_list_box, 0, 0);
    lv_obj_set_style_pad_all(s_list_box, 0, 0);
    lv_obj_set_flex_flow(s_list_box, LV_FLEX_FLOW_COLUMN);

    refresh_top();
    rebuild_list();
    update_hints();

    ui_shell_set_app_key_cb(world_key_cb, NULL);
    s_ui_timer = lv_timer_create(ui_timer_cb, 1000, NULL);
}

void app_worldclock_destroy(void)
{
    close_picker();
    if (s_ui_timer) {
        lv_timer_delete(s_ui_timer);
        s_ui_timer = NULL;
    }
    if (s_root) {
        lv_obj_delete(s_root);
        s_root = NULL;
    }
    if (s_time_font) {
        g3k_fonts_destroy_font(s_time_font);
        s_time_font = NULL;
    }
    s_local_time = s_local_meta = s_scrub_badge = s_scrub_lbl = s_list_box = NULL;
}
