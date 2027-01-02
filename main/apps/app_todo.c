#include "apps/app_todo.h"
#include "core/caldav.h"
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
#include "esp_heap_caps.h"

#define TODO_VIS_ROWS  14
#define TODO_ROW_H     42

typedef enum {
    TODO_FILTER_ACTIVE = 0,
    TODO_FILTER_DONE,
    TODO_FILTER_ALL,
} todo_filter_t;

static lv_obj_t   *s_root        = NULL;
static lv_obj_t   *s_flt_lbl[3];
static lv_obj_t   *s_flt_bar[3];
static lv_obj_t   *s_lbl_list    = NULL;
static lv_obj_t   *s_lbl_empty   = NULL;
static lv_obj_t   *s_list_thumb  = NULL;
static lv_obj_t   *s_row_box[TODO_VIS_ROWS];
static lv_obj_t   *s_row_bar[TODO_VIS_ROWS];
static lv_obj_t   *s_row_chk[TODO_VIS_ROWS];
static lv_obj_t   *s_row_sum[TODO_VIS_ROWS];
static lv_obj_t   *s_row_due[TODO_VIS_ROWS];

/* Right full-height detail pane (fixed widgets) */
static lv_obj_t   *s_det_title   = NULL;
static lv_obj_t   *s_det_meta    = NULL;
static lv_obj_t   *s_det_desc    = NULL;

static lv_timer_t *s_poll_tmr    = NULL;

/* New task modal */
static lv_obj_t   *s_modal_scrim = NULL;
static lv_obj_t   *s_modal_ta    = NULL;

static g3k_caldav_task_t          *s_all_tasks = NULL;
static g3k_caldav_task_snap_info_t s_snap_info;
static size_t                      s_all_cap   = 0;
static size_t             s_all_n     = 0;
static size_t            *s_vis_idx   = NULL;
static size_t             s_vis_cap   = 0;
static size_t             s_vis_n     = 0;
static int                s_sel       = 0;
static int                s_list_top  = 0;
static todo_filter_t      s_filter    = TODO_FILTER_ACTIVE;
static uint32_t           s_last_gen  = 0;

static void render_all(void);
static void open_new_modal(void);
static void close_new_modal(void);
static void open_list_picker(void);
static void open_todo_ctx(void);

static void update_hints(void)
{
    const g3k_hint_t h[] = {
        { "Up/Down", "Select" },
        { "Space",   "Toggle" },
        { "N",       "New" },
        { "Tab",     "Filter" },
        { "Alt+Z",   "Menu" },
        { "Esc",     "Home" },
    };
    ui_shell_set_hints(h, sizeof(h) / sizeof(h[0]));
}

static void refresh_snapshot(void)
{
    size_t need = g3k_caldav_get_task_count();
    if (need < 16) need = 16;
    if (need > s_all_cap) {
        g3k_caldav_task_t *nt = heap_caps_realloc(s_all_tasks, need * sizeof(g3k_caldav_task_t),
                                                  MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!nt) nt = realloc(s_all_tasks, need * sizeof(g3k_caldav_task_t));
        if (nt) { s_all_tasks = nt; s_all_cap = need; }
    }
    if (need > s_vis_cap) {
        size_t *nv = heap_caps_realloc(s_vis_idx, need * sizeof(size_t),
                                       MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!nv) nv = realloc(s_vis_idx, need * sizeof(size_t));
        if (nv) { s_vis_idx = nv; s_vis_cap = need; }
    }
    if (!s_all_tasks || !s_vis_idx) { s_all_n = 0; s_vis_n = 0; return; }

    size_t cap = s_all_cap < s_vis_cap ? s_all_cap : s_vis_cap;
    s_all_n = g3k_caldav_get_tasks_snapshot(s_all_tasks, cap, &s_snap_info);
    s_vis_n = 0;
    for (size_t i = 0; i < s_all_n; i++) {
        bool keep = (s_filter == TODO_FILTER_ALL) ||
                    (s_filter == TODO_FILTER_ACTIVE && !s_all_tasks[i].completed) ||
                    (s_filter == TODO_FILTER_DONE   &&  s_all_tasks[i].completed);
        if (keep) s_vis_idx[s_vis_n++] = i;
    }
    if (s_vis_n == 0) {
        s_sel = 0;
        s_list_top = 0;
    } else {
        if (s_sel >= (int)s_vis_n) s_sel = (int)s_vis_n - 1;
        if (s_sel < 0) s_sel = 0;
    }
}

static const g3k_caldav_task_t *selected_task(void)
{
    if (!s_all_tasks || !s_vis_idx || s_vis_n == 0 || s_sel < 0 || (size_t)s_sel >= s_vis_n) return NULL;
    return &s_all_tasks[s_vis_idx[s_sel]];
}

static void do_toggle_selected(void)
{
    if (!s_snap_info.matches_requested) {
        hal_audio_play(HAL_SFX_ERROR);
        ui_shell_toast("Not synced");
        return;
    }
    const g3k_caldav_task_t *t = selected_task();
    if (!t || !t->uid[0] || t->pending) return;
    if (g3k_caldav_toggle_task_async(t->uid) == ESP_OK) {
        hal_audio_play(HAL_SFX_CONFIRM);
    } else {
        hal_audio_play(HAL_SFX_ERROR);
    }
}

static void do_delete_selected(void)
{
    if (!s_snap_info.matches_requested) {
        hal_audio_play(HAL_SFX_ERROR);
        ui_shell_toast("Not synced");
        return;
    }
    const g3k_caldav_task_t *t = selected_task();
    if (!t || !t->uid[0]) return;
    if (g3k_caldav_delete_task_async(t->uid) == ESP_OK) {
        hal_audio_play(HAL_SFX_BACK);
    } else {
        hal_audio_play(HAL_SFX_ERROR);
    }
}

/* ==================== RENDERING (ZERO DYNAMIC ALLOC) ==================== */
static void render_detail(void)
{
    if (!s_det_title || !s_det_meta || !s_det_desc) return;
    const g3k_caldav_task_t *t = selected_task();
    if (!t) {
        lv_label_set_text(s_det_title, "");
        lv_label_set_text(s_det_meta,  "");
        lv_label_set_text(s_det_desc,  "");
        return;
    }

    const char *cal_name = s_snap_info.list_name;

    lv_label_set_text(s_det_title, t->summary[0] ? t->summary : "(Untitled)");

    char meta[160];
    int pos = snprintf(meta, sizeof(meta), "%s",
                       t->pending ? "SAVING..." : (t->completed ? "DONE" : "ACTIVE"));
    if (t->due[0]) {
        pos += snprintf(meta + pos, sizeof(meta) - (size_t)pos, "  |  Due %s", t->due);
    }
    if (t->priority >= 1 && t->priority <= 9) {
        const char *pl = (t->priority <= 4) ? "High" : (t->priority == 5 ? "Med" : "Low");
        pos += snprintf(meta + pos, sizeof(meta) - (size_t)pos, "  |  %s", pl);
    }
    if (cal_name[0]) {
        snprintf(meta + pos, sizeof(meta) - (size_t)pos, "  |  %s", cal_name);
    }
    lv_label_set_text(s_det_meta, meta);
    lv_label_set_text(s_det_desc, t->description[0] ? t->description : "");
}

static void style_task_row(int idx)
{
    int i = idx - s_list_top;
    const g3k_fonts_t *f = g3k_fonts_get();
    const g3k_caldav_task_t *t = &s_all_tasks[s_vis_idx[idx]];
    bool foc = (idx == s_sel);
    bool dim = t->pending || t->completed;

    lv_obj_set_style_bg_color(s_row_box[i], foc ? G3K_COL_FOCUS_BG : G3K_COL_SURFACE, 0);
    lv_obj_set_style_bg_color(s_row_bar[i], foc ? (t->pending ? G3K_COL_FOCUS_MUTED : G3K_COL_FOCUS_FG) : G3K_COL_SURFACE, 0);
    lv_obj_set_style_bg_opa(s_row_bar[i], foc ? LV_OPA_COVER : LV_OPA_TRANSP, 0);

    lv_obj_set_style_text_color(s_row_chk[i], foc ? G3K_COL_FOCUS_MUTED :
        (dim ? G3K_COL_TEXT_DIM : G3K_COL_TEXT_MUTED), 0);

    const lv_font_t *sum_font = foc ? f->ui_bold_sm : f->ui_sm;
    lv_obj_set_style_text_font(s_row_sum[i], sum_font, 0);
    lv_obj_set_height(s_row_sum[i], lv_font_get_line_height(sum_font) + 2);
    lv_obj_set_style_text_color(s_row_sum[i], foc ? (t->pending ? G3K_COL_FOCUS_MUTED : G3K_COL_FOCUS_FG) :
        (dim ? G3K_COL_TEXT_DIM : G3K_COL_TEXT), 0);

    lv_obj_set_style_text_color(s_row_due[i], foc ? G3K_COL_FOCUS_MUTED : G3K_COL_TEXT_DIM, 0);
}

static void render_all(void)
{
    const g3k_fonts_t *f = g3k_fonts_get();
    if (!s_root) return;

    /* Update filter strip */
    for (int i = 0; i < 3; i++) {
        bool act = ((int)s_filter == i);
        lv_obj_set_style_text_font(s_flt_lbl[i], act ? f->ui_bold_sm : f->ui_sm, 0);
        lv_obj_set_style_text_color(s_flt_lbl[i], act ? G3K_COL_TEXT : G3K_COL_TEXT_DIM, 0);
        lv_obj_set_style_bg_opa(s_flt_bar[i], act ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
    }

    /* Single clean list header label published together with the active snapshot */
    if (s_lbl_list) {
        const char *cal_name = s_snap_info.list_name[0] ? s_snap_info.list_name : "Tasks";
        char hdr[64];
        if (g3k_caldav_is_busy()) {
            snprintf(hdr, sizeof(hdr), "Syncing...");
        } else if (!s_snap_info.matches_requested && s_snap_info.list_href[0]) {
            snprintf(hdr, sizeof(hdr), "%.36s (offline)", cal_name);
        } else {
            snprintf(hdr, sizeof(hdr), "%.40s (%u)", cal_name, (unsigned)s_vis_n);
        }
        lv_label_set_text(s_lbl_list, hdr);
    }

    if (s_vis_n == 0) {
        if (s_lbl_empty) {
            bool nc_cfg = false;
            g3k_state_lock();
            nc_cfg = (g3k_state_get()->nextcloud.url[0] && g3k_state_get()->nextcloud.username[0]);
            g3k_state_unlock();
            lv_label_set_text(s_lbl_empty,
                !nc_cfg ? "Nextcloud not configured" :
                (g3k_caldav_is_busy() ? "" :
                (!s_snap_info.matches_requested && s_snap_info.list_href[0]
                    ? "Not synced" : "No tasks")));
            lv_obj_remove_flag(s_lbl_empty, LV_OBJ_FLAG_HIDDEN);
        }
        for (int i = 0; i < TODO_VIS_ROWS; i++) lv_obj_add_flag(s_row_box[i], LV_OBJ_FLAG_HIDDEN);
        if (s_list_thumb) lv_obj_add_flag(s_list_thumb, LV_OBJ_FLAG_HIDDEN);
        render_detail();
        return;
    }

    if (s_lbl_empty) lv_obj_add_flag(s_lbl_empty, LV_OBJ_FLAG_HIDDEN);

    if (s_sel < s_list_top) s_list_top = s_sel;
    if (s_sel >= s_list_top + TODO_VIS_ROWS) s_list_top = s_sel - TODO_VIS_ROWS + 1;
    if (s_list_top < 0) s_list_top = 0;

    for (int i = 0; i < TODO_VIS_ROWS; i++) {
        int idx = s_list_top + i;
        if (idx >= (int)s_vis_n) {
            lv_obj_add_flag(s_row_box[i], LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        lv_obj_remove_flag(s_row_box[i], LV_OBJ_FLAG_HIDDEN);
        const g3k_caldav_task_t *t = &s_all_tasks[s_vis_idx[idx]];
        lv_label_set_text(s_row_chk[i], t->pending ? "[.]" : (t->completed ? "[x]" : "[ ]"));
        lv_label_set_text(s_row_sum[i], t->summary[0] ? t->summary : "(Untitled)");
        if (t->pending) {
            lv_label_set_text(s_row_due[i], "...");
        } else {
            char dshort[12];
            snprintf(dshort, sizeof(dshort), "%.10s", t->due);
            lv_label_set_text(s_row_due[i], dshort);
        }
        style_task_row(idx);
    }

    if (s_list_thumb) {
        if ((int)s_vis_n > TODO_VIS_ROWS) {
            int track_h = TODO_VIS_ROWS * TODO_ROW_H;
            int th = (track_h * TODO_VIS_ROWS) / (int)s_vis_n;
            if (th < 24) th = 24;
            int max_top = (int)s_vis_n - TODO_VIS_ROWS;
            int ty = (max_top > 0) ? ((track_h - th) * s_list_top) / max_top : 0;
            lv_obj_set_height(s_list_thumb, th);
            lv_obj_set_y(s_list_thumb, ty);
            lv_obj_remove_flag(s_list_thumb, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s_list_thumb, LV_OBJ_FLAG_HIDDEN);
        }
    }

    render_detail();
}

/* ==================== NEW TASK MODAL ==================== */
static void close_new_modal(void)
{
    if (s_modal_scrim) {
        ui_shell_clear_custom_input(s_modal_scrim);
        lv_obj_delete(s_modal_scrim);
        s_modal_scrim = NULL;
        s_modal_ta    = NULL;
    }
    update_hints();
}

static void confirm_new_modal(void)
{
    if (!s_modal_ta) return;
    char txt[128] = "";
    const char *raw = lv_textarea_get_text(s_modal_ta);
    if (raw) snprintf(txt, sizeof(txt), "%s", raw);
    close_new_modal();

    char *p = txt;
    while (*p == ' ' || *p == '\t') p++;
    if (!*p) return;

    if (g3k_caldav_create_task_async(p, NULL) == ESP_OK) {
        hal_audio_play(HAL_SFX_CONFIRM);
    } else {
        hal_audio_play(HAL_SFX_ERROR);
    }
}

static bool new_modal_key_cb(uint32_t lv_key, uint8_t mod, uint8_t hid, void *ctx)
{
    (void)mod; (void)hid; (void)ctx;
    if (!s_modal_ta) return true;
    if (lv_key == LV_KEY_ESC)       { hal_audio_play(HAL_SFX_BACK); close_new_modal(); return true; }
    if (lv_key == LV_KEY_ENTER)     { confirm_new_modal(); return true; }
    if (lv_key == LV_KEY_BACKSPACE) { lv_textarea_delete_char(s_modal_ta); return true; }
    if (lv_key == LV_KEY_DEL)       { lv_textarea_delete_char_forward(s_modal_ta); return true; }
    if (lv_key == LV_KEY_LEFT)      { lv_textarea_cursor_left(s_modal_ta); return true; }
    if (lv_key == LV_KEY_RIGHT)     { lv_textarea_cursor_right(s_modal_ta); return true; }
    if (lv_key >= 0x20 && lv_key < 0x7F) { lv_textarea_add_char(s_modal_ta, lv_key); return true; }
    return true;
}

static void new_modal_commit_cb(const char *utf8, void *ctx)
{
    (void)ctx;
    if (s_modal_ta && utf8 && utf8[0]) lv_textarea_add_text(s_modal_ta, utf8);
}

static void on_new_scrim_click(lv_event_t *e)
{
    if (lv_event_get_target(e) == s_modal_scrim) {
        hal_audio_play(HAL_SFX_BACK);
        close_new_modal();
    }
}
static void on_new_cancel_btn(lv_event_t *e) { (void)e; hal_audio_play(HAL_SFX_BACK); close_new_modal(); }
static void on_new_ok_btn(lv_event_t *e)     { (void)e; confirm_new_modal(); }

static void open_new_modal(void)
{
    if (s_modal_scrim || !s_root) return;
    if (!s_snap_info.matches_requested) {
        hal_audio_play(HAL_SFX_ERROR);
        ui_shell_toast("Not synced");
        return;
    }
    ui_shell_blur_input();
    hal_audio_play(HAL_SFX_MENU);
    const g3k_fonts_t *f = g3k_fonts_get();
    lv_group_t *grp = hal_input_get_group();

    s_modal_scrim = lv_obj_create(lv_layer_top());
    lv_obj_set_size(s_modal_scrim, G3K_SCREEN_W, G3K_CONTENT_H);
    lv_obj_align(s_modal_scrim, LV_ALIGN_TOP_LEFT, 0, G3K_STATUS_BAR_H);
    lv_obj_remove_flag(s_modal_scrim, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(s_modal_scrim, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_modal_scrim, LV_OPA_60, 0);
    lv_obj_set_style_border_width(s_modal_scrim, 0, 0);
    lv_obj_set_style_radius(s_modal_scrim, 0, 0);
    lv_obj_set_style_pad_all(s_modal_scrim, 0, 0);
    lv_obj_add_event_cb(s_modal_scrim, on_new_scrim_click, LV_EVENT_CLICKED, NULL);

    lv_obj_t *dlg = lv_obj_create(s_modal_scrim);
    lv_obj_set_size(dlg, 560, LV_SIZE_CONTENT);
    lv_obj_center(dlg);
    lv_obj_remove_flag(dlg, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(dlg, G3K_COL_CTX_BG, 0);
    lv_obj_set_style_bg_opa(dlg, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(dlg, G3K_COL_CTX_BORDER, 0);
    lv_obj_set_style_border_width(dlg, 1, 0);
    lv_obj_set_style_radius(dlg, 0, 0);
    lv_obj_set_style_pad_all(dlg, 0, 0);
    lv_obj_set_flex_flow(dlg, LV_FLEX_FLOW_COLUMN);

    g3k_ui_pane_hdr(dlg, "NEW TASK", "", NULL);

    lv_obj_t *body = g3k_ui_pane(dlg, G3K_COL_CTX_BG);
    lv_obj_remove_flag(body, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(body, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_pad_all(body, 18, 0);
    lv_obj_set_flex_flow(body, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(body, 14, 0);

    s_modal_ta = g3k_ui_input(body, "Task title", false);
    lv_obj_set_width(s_modal_ta, LV_PCT(100));
    lv_obj_set_style_text_font(s_modal_ta, f->ui_md, 0);
    lv_obj_add_state(s_modal_ta, LV_STATE_FOCUSED);
    if (grp) lv_group_remove_obj(s_modal_ta);

    lv_obj_t *btns = lv_obj_create(body);
    lv_obj_remove_flag(btns, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(btns, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(btns, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(btns, 0, 0);
    lv_obj_set_style_pad_all(btns, 0, 0);
    lv_obj_set_flex_flow(btns, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(btns, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(btns, 10, 0);

    lv_obj_t *bc = g3k_ui_btn_outline(btns, "Cancel", on_new_cancel_btn, NULL);
    lv_obj_t *bo = g3k_ui_btn(btns, "Create", G3K_COL_FOCUS_BG, on_new_ok_btn, NULL);
    if (grp) { lv_group_remove_obj(bc); lv_group_remove_obj(bo); }

    ui_shell_set_custom_input(new_modal_key_cb, new_modal_commit_cb, s_modal_scrim);
    const g3k_hint_t mh[] = { { "Enter", "Create" }, { "Esc", "Cancel" } };
    ui_shell_set_hints(mh, 2);
}

/* ==================== TASK LIST PICKER & ALT+Z MENU ==================== */
static void on_pick_list(void *ud)
{
    size_t idx = (size_t)(uintptr_t)ud;
    if (g3k_caldav_select_task_list(idx) == ESP_OK) {
        refresh_snapshot();
        render_all();
    } else {
        hal_audio_play(HAL_SFX_ERROR);
    }
}

static void open_list_picker(void)
{
    static g3k_caldav_list_t lists[G3K_CALDAV_MAX_LISTS];
    static g3k_ctx_item_t    items[G3K_CALDAV_MAX_LISTS];
    size_t cnt = g3k_caldav_get_vtodo_lists(lists, G3K_CALDAV_MAX_LISTS);
    if (cnt == 0) {
        hal_audio_play(HAL_SFX_ERROR);
        ui_shell_toast("No task lists");
        g3k_caldav_sync_tasks_async();
        return;
    }

    char cur_href[160] = "";
    g3k_state_lock();
    snprintf(cur_href, sizeof(cur_href), "%s", g3k_state_get()->settings.todo_cal_href);
    g3k_state_unlock();

    size_t n = cnt < 12 ? cnt : 12;
    for (size_t i = 0; i < n; i++) {
        bool active = (strcmp(lists[i].href, cur_href) == 0);
        items[i].label  = lists[i].name[0] ? lists[i].name : lists[i].href;
        items[i].right  = active ? "Active" : "";
        items[i].cb     = on_pick_list;
        items[i].user_data = (void *)(uintptr_t)i;
        items[i].adj_cb = NULL;
    }
    ui_shell_open_picker("TASK LISTS", items, n);
}

static void ctx_new(void *ud)    { (void)ud; open_new_modal(); }
static void ctx_toggle(void *ud) { (void)ud; do_toggle_selected(); }
static void ctx_del(void *ud)    { (void)ud; do_delete_selected(); }
static void ctx_list(void *ud)   { (void)ud; open_list_picker(); }
static void ctx_sync(void *ud)   { (void)ud; g3k_caldav_sync_tasks_async(); }

static void open_todo_ctx(void)
{
    const g3k_ctx_item_t items[] = {
        { "New Task",         "N",     ctx_new,    NULL, NULL },
        { "Toggle Complete",  "Space", ctx_toggle, NULL, NULL },
        { "Switch Task List", "L",     ctx_list,   NULL, NULL },
        { "Sync Now",         "R",     ctx_sync,   NULL, NULL },
        { "Delete Task",      "Del",   ctx_del,    NULL, NULL },
    };
    ui_shell_open_ctx("TODO", items, 5);
}

static bool todo_key_cb(uint32_t lv_key, uint8_t mod, uint8_t hid, void *ctx)
{
    (void)ctx;
    if (s_modal_scrim) return true;
    if (HAL_IS_MENU_KEY(lv_key, mod, hid)) {
        open_todo_ctx();
        return true;
    }
    if ((lv_key == LV_KEY_DOWN || lv_key == LV_KEY_UP) && s_vis_n > 0) {
        int old = s_sel;
        int count = (int)s_vis_n;
        s_sel = (old + (lv_key == LV_KEY_DOWN ? 1 : count - 1)) % count;
        hal_audio_play(HAL_SFX_NAV);
        if (s_sel < s_list_top || s_sel >= s_list_top + TODO_VIS_ROWS) {
            render_all();
        } else if (old != s_sel) {
            style_task_row(old);
            style_task_row(s_sel);
            render_detail();
        }
        return true;
    }
    if (lv_key == ' ' || lv_key == LV_KEY_ENTER) {
        do_toggle_selected();
        return true;
    }
    if (lv_key == '\t' || lv_key == LV_KEY_NEXT) {
        s_filter = (todo_filter_t)(((int)s_filter + 1) % 3);
        s_sel = 0;
        s_list_top = 0;
        hal_audio_play(HAL_SFX_NAV);
        refresh_snapshot();
        render_all();
        return true;
    }
    if (lv_key == 'n' || lv_key == 'N') { open_new_modal(); return true; }
    if (lv_key == 'l' || lv_key == 'L') { open_list_picker(); return true; }
    if (lv_key == 'r' || lv_key == 'R') { g3k_caldav_sync_tasks_async(); return true; }
    if (lv_key == LV_KEY_DEL || lv_key == 'd' || lv_key == 'D') { do_delete_selected(); return true; }
    return false;
}

static void todo_poll_cb(lv_timer_t *t)
{
    (void)t;
    uint32_t g = g3k_caldav_generation();
    if (g != s_last_gen) {
        s_last_gen = g;
        refresh_snapshot();
        render_all();
    }
}

void app_todo_create(lv_obj_t *parent)
{
    const g3k_fonts_t *f = g3k_fonts_get();

    /* Full-height 2-column split (right detail pane occupies 100% height) */
    s_root = g3k_ui_pane(parent, G3K_COL_BG);
    lv_obj_set_size(s_root, LV_PCT(100), LV_PCT(100));
    lv_obj_remove_flag(s_root, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_flex_flow(s_root, LV_FLEX_FLOW_ROW);

    /* ---------- Left Pane (660px): Filter Bar + 14 Fixed Virtual Rows ---------- */
    lv_obj_t *left = g3k_ui_pane(s_root, G3K_COL_SURFACE);
    lv_obj_set_size(left, 660, LV_PCT(100));
    lv_obj_remove_flag(left, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_border_side(left, LV_BORDER_SIDE_RIGHT, 0);
    lv_obj_set_style_border_width(left, 1, 0);
    lv_obj_set_style_border_color(left, G3K_COL_BORDER, 0);
    lv_obj_set_flex_flow(left, LV_FLEX_FLOW_COLUMN);

    lv_obj_t *bar = g3k_ui_pane(left, G3K_COL_PANEL);
    lv_obj_set_size(bar, LV_PCT(100), 46);
    lv_obj_remove_flag(bar, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_border_side(bar, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_width(bar, 1, 0);
    lv_obj_set_style_border_color(bar, G3K_COL_BORDER, 0);
    lv_obj_set_style_pad_hor(bar, 16, 0);
    lv_obj_set_flex_flow(bar, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(bar, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(bar, 20, 0);

    static const char *const k_flts[3] = { "Active", "Completed", "All" };
    for (int i = 0; i < 3; i++) {
        lv_obj_t *tab = lv_obj_create(bar);
        lv_obj_remove_flag(tab, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_size(tab, LV_SIZE_CONTENT, 44);
        lv_obj_set_style_bg_opa(tab, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(tab, 0, 0);
        lv_obj_set_style_pad_all(tab, 0, 0);

        lv_obj_t *lbl = lv_label_create(tab);
        lv_label_set_text(lbl, k_flts[i]);
        lv_obj_align(lbl, LV_ALIGN_CENTER, 0, 0);
        lv_obj_set_style_text_font(lbl, f->ui_sm, 0);

        lv_obj_t *ul = lv_obj_create(tab);
        lv_obj_remove_flag(ul, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_size(ul, LV_PCT(100), 2);
        lv_obj_align(ul, LV_ALIGN_BOTTOM_MID, 0, 0);
        lv_obj_set_style_bg_color(ul, G3K_COL_TEXT, 0);
        lv_obj_set_style_bg_opa(ul, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(ul, 0, 0);
        lv_obj_set_style_radius(ul, 0, 0);

        s_flt_lbl[i] = lbl;
        s_flt_bar[i] = ul;
    }

    lv_obj_t *sp = lv_obj_create(bar);
    lv_obj_remove_flag(sp, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_flex_grow(sp, 1);
    lv_obj_set_height(sp, 1);
    lv_obj_set_style_bg_opa(sp, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(sp, 0, 0);

    s_lbl_list = lv_label_create(bar);
    lv_label_set_text(s_lbl_list, "Tasks");
    lv_obj_set_style_text_font(s_lbl_list, f->mono_sm, 0);
    lv_obj_set_style_text_color(s_lbl_list, G3K_COL_TEXT_MUTED, 0);

    /* Non-scrollable viewport holding 14 fixed rows */
    lv_obj_t *list_vp = g3k_ui_pane(left, G3K_COL_SURFACE);
    lv_obj_set_width(list_vp, LV_PCT(100));
    lv_obj_set_flex_grow(list_vp, 1);
    lv_obj_remove_flag(list_vp, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

    s_lbl_empty = lv_label_create(list_vp);
    lv_obj_align(s_lbl_empty, LV_ALIGN_TOP_LEFT, 20, 20);
    lv_obj_set_style_text_font(s_lbl_empty, f->mono_sm, 0);
    lv_obj_set_style_text_color(s_lbl_empty, G3K_COL_TEXT_DIM, 0);

    int32_t chk_w = lv_font_get_glyph_width(f->mono_sm, '[', 0)
                  + lv_font_get_glyph_width(f->mono_sm, 'x', 0)
                  + lv_font_get_glyph_width(f->mono_sm, ']', 0);
    if (chk_w < 30) chk_w = 30;
    int32_t dig_w = lv_font_get_glyph_width(f->mono_sm, '0', 0);
    if (dig_w < 8) dig_w = 8;
    int32_t due_w = dig_w * 10 + 4;
    int32_t sum_x = 14 + chk_w + 14;
    int32_t sum_w = 656 - 14 - due_w - 14 - sum_x;
    if (sum_w < 200) sum_w = 200;

    for (int i = 0; i < TODO_VIS_ROWS; i++) {
        lv_obj_t *row = lv_obj_create(list_vp);
        lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_pos(row, 0, i * TODO_ROW_H);
        lv_obj_set_size(row, 656, TODO_ROW_H);
        lv_obj_set_style_bg_color(row, G3K_COL_SURFACE, 0);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
        lv_obj_set_style_border_side(row, LV_BORDER_SIDE_BOTTOM, 0);
        lv_obj_set_style_border_color(row, G3K_COL_BORDER, 0);
        lv_obj_set_style_border_width(row, 1, 0);
        lv_obj_set_style_radius(row, 0, 0);
        lv_obj_set_style_pad_all(row, 0, 0);

        lv_obj_t *rbar = lv_obj_create(row);
        lv_obj_remove_flag(rbar, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_pos(rbar, 0, 0);
        lv_obj_set_size(rbar, 3, TODO_ROW_H - 1);
        lv_obj_set_style_border_width(rbar, 0, 0);
        lv_obj_set_style_radius(rbar, 0, 0);
        lv_obj_set_style_bg_opa(rbar, LV_OPA_TRANSP, 0);

        lv_obj_t *chk = lv_label_create(row);
        lv_obj_align(chk, LV_ALIGN_LEFT_MID, 14, 0);
        lv_obj_set_style_text_font(chk, f->mono_sm, 0);

        lv_obj_t *sum = lv_label_create(row);
        lv_label_set_long_mode(sum, LV_LABEL_LONG_MODE_DOTS);
        lv_obj_set_size(sum, sum_w, lv_font_get_line_height(f->ui_sm) + 2);
        lv_obj_align(sum, LV_ALIGN_LEFT_MID, sum_x, 0);
        lv_obj_set_style_text_font(sum, f->ui_sm, 0);

        lv_obj_t *due = lv_label_create(row);
        lv_obj_align(due, LV_ALIGN_RIGHT_MID, -14, 0);
        lv_obj_set_style_text_font(due, f->mono_sm, 0);

        lv_obj_add_flag(row, LV_OBJ_FLAG_HIDDEN);
        s_row_box[i] = row;
        s_row_bar[i] = rbar;
        s_row_chk[i] = chk;
        s_row_sum[i] = sum;
        s_row_due[i] = due;
    }

    s_list_thumb = lv_obj_create(list_vp);
    lv_obj_remove_flag(s_list_thumb, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_pos(s_list_thumb, 656, 0);
    lv_obj_set_size(s_list_thumb, 3, 40);
    lv_obj_set_style_bg_color(s_list_thumb, G3K_COL_BORDER_STRONG, 0);
    lv_obj_set_style_bg_opa(s_list_thumb, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_list_thumb, 0, 0);
    lv_obj_set_style_radius(s_list_thumb, 0, 0);
    lv_obj_add_flag(s_list_thumb, LV_OBJ_FLAG_HIDDEN);

    /* ---------- Right Pane (620px, Full 100% Height): Editorial Task Detail ---------- */
    lv_obj_t *right = g3k_ui_pane(s_root, G3K_COL_BG);
    lv_obj_set_flex_grow(right, 1);
    lv_obj_set_height(right, LV_PCT(100));
    lv_obj_remove_flag(right, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_flex_flow(right, LV_FLEX_FLOW_COLUMN);

    lv_obj_t *hero = g3k_ui_pane(right, G3K_COL_SURFACE);
    lv_obj_set_size(hero, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_min_height(hero, 92, 0);
    lv_obj_remove_flag(hero, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_border_side(hero, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_width(hero, 1, 0);
    lv_obj_set_style_border_color(hero, G3K_COL_BORDER, 0);
    lv_obj_set_style_pad_hor(hero, 24, 0);
    lv_obj_set_style_pad_ver(hero, 16, 0);
    lv_obj_set_flex_flow(hero, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(hero, 8, 0);

    s_det_title = lv_label_create(hero);
    lv_obj_set_width(s_det_title, LV_PCT(100));
    lv_label_set_long_mode(s_det_title, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(s_det_title, f->ui_lg, 0);
    lv_obj_set_style_text_color(s_det_title, G3K_COL_TEXT, 0);

    s_det_meta = lv_label_create(hero);
    lv_obj_set_size(s_det_meta, LV_PCT(100), lv_font_get_line_height(f->mono_sm) + 2);
    lv_label_set_long_mode(s_det_meta, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_style_text_font(s_det_meta, f->mono_sm, 0);
    lv_obj_set_style_text_color(s_det_meta, G3K_COL_TEXT_MUTED, 0);

    lv_obj_t *dbody = g3k_ui_pane(right, G3K_COL_BG);
    lv_obj_set_width(dbody, LV_PCT(100));
    lv_obj_set_flex_grow(dbody, 1);
    lv_obj_remove_flag(dbody, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_pad_all(dbody, 24, 0);

    s_det_desc = lv_label_create(dbody);
    lv_obj_set_width(s_det_desc, LV_PCT(100));
    lv_label_set_long_mode(s_det_desc, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(s_det_desc, f->ui_md, 0);
    lv_obj_set_style_text_color(s_det_desc, G3K_COL_TEXT, 0);
    lv_obj_set_style_text_line_space(s_det_desc, 6, 0);

    g3k_caldav_load_cache();
    s_last_gen = g3k_caldav_generation();
    refresh_snapshot();
    render_all();
    update_hints();

    ui_shell_set_app_key_cb(todo_key_cb, NULL);
    s_poll_tmr = lv_timer_create(todo_poll_cb, 250, NULL);

    /* Kick off Nextcloud CalDAV sync only if cache is stale (press R to force) */
    g3k_caldav_sync_tasks_if_stale_async();
}

void app_todo_destroy(void)
{
    close_new_modal();
    ui_shell_set_app_key_cb(NULL, NULL);
    if (s_poll_tmr) { lv_timer_delete(s_poll_tmr); s_poll_tmr = NULL; }
    s_root = s_lbl_list = s_lbl_empty = s_list_thumb = NULL;
    s_det_title = s_det_meta = s_det_desc = NULL;
    memset(s_flt_lbl, 0, sizeof(s_flt_lbl));
    memset(s_flt_bar, 0, sizeof(s_flt_bar));
    memset(s_row_box, 0, sizeof(s_row_box));
    memset(s_row_bar, 0, sizeof(s_row_bar));
    memset(s_row_chk, 0, sizeof(s_row_chk));
    memset(s_row_sum, 0, sizeof(s_row_sum));
    memset(s_row_due, 0, sizeof(s_row_due));
    free(s_all_tasks);
    s_all_tasks = NULL;
    s_all_cap = 0;
    s_all_n = 0;
    free(s_vis_idx);
    s_vis_idx = NULL;
    s_vis_cap = 0;
    s_vis_n = 0;
}
