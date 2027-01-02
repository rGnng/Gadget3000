#include "apps/app_markdown.h"
#include "ui/ui_shell.h"
#include "ui/ui_editor.h"
#include "core/fonts.h"
#include "core/theme.h"
#include "core/sys_state.h"
#include "core/nextcloud.h"
#include "hal/hal_sdcard.h"
#include "hal/hal_input.h"
#include "hal/hal_audio.h"
#include "app_config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <time.h>
#include <sys/stat.h>
#include "esp_heap_caps.h"
#include "esp_log.h"

static const char *TAG = "app_md";

#define MAX_TBL_ROWS     32
#define MAX_TBL_COLS     10
#define MAX_CELL_LEN     64
#define INIT_DOC_CAP     32768
#define MAX_TBL_PROBE_SZ 32768 /* Pure 32x10x63 table is strictly under 32 KB */

typedef enum {
    MD_MODE_TEXT = 0,
    MD_MODE_TABLE = 1,
} md_mode_t;

static md_mode_t s_mode = MD_MODE_TABLE;
static int       s_next_mode = -1;

void app_markdown_set_next_mode(bool table_mode)
{
    s_next_mode = table_mode ? MD_MODE_TABLE : MD_MODE_TEXT;
}
static lv_obj_t    *s_workspace     = NULL;
static ui_editor_t *s_editor        = NULL;
static lv_obj_t    *s_table         = NULL;
static lv_obj_t    *s_cell_ta       = NULL;
static lv_obj_t    *s_cell_ref      = NULL;

typedef enum {
    UNSAVED_ACT_NONE = 0,
    UNSAVED_ACT_EXIT,
    UNSAVED_ACT_NEW,
    UNSAVED_ACT_OPEN,
} unsaved_act_t;

/* Filename modal (Save / Save As / Rename) */
static lv_obj_t     *s_fn_scrim      = NULL;
static lv_obj_t     *s_fn_ta         = NULL;
static lv_obj_t     *s_fn_err        = NULL;
static bool          s_fn_sel_all    = false;
static bool          s_fn_save_now   = true;
static unsaved_act_t s_fn_after_act  = UNSAVED_ACT_NONE;

/* Unsaved changes confirmation prompt */
static lv_obj_t     *s_unsaved_scrim = NULL;
static lv_obj_t     *s_unsaved_list  = NULL;
static int           s_unsaved_idx   = 0;
static unsaved_act_t s_unsaved_act   = UNSAVED_ACT_NONE;
static char          s_pending_open_path[520] = "";

static char  *s_doc_buf        = NULL;
static size_t s_doc_cap        = 0;
static bool   s_doc_truncated  = false;
static bool   s_stream_open_pending = false;
static char   s_cur_dir[512]   = G3K_DIR_NOTES;
static char   s_cur_fname[256] = "";
static char   s_cur_path[520]  = "";
static bool  s_is_new_file    = true;
static bool  s_doc_dirty      = false;
static bool  s_cursor_at_end  = false;
static bool  s_updating_cell_bar = false;

static char (*s_cells)[MAX_TBL_COLS][MAX_CELL_LEN] = NULL;
static uint16_t s_rows = 5;
static uint16_t s_cols = 4;
static uint16_t s_sel_r = 0;
static uint16_t s_sel_c = 0;

static void trim_inplace(char *s)
{
    char *p = s;
    while (*p && isspace((unsigned char)*p)) p++;
    if (p != s) memmove(s, p, strlen(p) + 1);
    size_t len = strlen(s);
    while (len > 0 && isspace((unsigned char)s[len - 1])) s[--len] = '\0';
}

static bool valid_utf8_cell(const char *s)
{
    if (!s) return false;
    size_t len = strlen(s);
    if (len >= MAX_CELL_LEN) return false;
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        if (*p == '\r' || *p == '\n') return false;
        if (*p < 0x80) {
            p++;
        } else if ((*p & 0xE0) == 0xC0) {
            if ((p[1] & 0xC0) != 0x80 || *p < 0xC2) return false;
            p += 2;
        } else if ((*p & 0xF0) == 0xE0) {
            if ((p[1] & 0xC0) != 0x80 || (p[2] & 0xC0) != 0x80) return false;
            if (*p == 0xE0 && p[1] < 0xA0) return false;
            if (*p == 0xED && p[1] >= 0xA0) return false;
            p += 3;
        } else if ((*p & 0xF8) == 0xF0) {
            if ((p[1] & 0xC0) != 0x80 || (p[2] & 0xC0) != 0x80 || (p[3] & 0xC0) != 0x80) return false;
            if (*p == 0xF0 && p[1] < 0x90) return false;
            if (*p == 0xF4 && p[1] >= 0x90) return false;
            if (*p > 0xF4) return false;
            p += 4;
        } else {
            return false;
        }
    }
    return true;
}

static bool is_separator_row_span(const char *ls, size_t llen)
{
    bool has_dash = false;
    for (size_t i = 0; i < llen; i++) {
        unsigned char ch = (unsigned char)ls[i];
        if (ch == '-') has_dash = true;
        else if (ch != '|' && ch != ':' && !isspace(ch)) return false;
    }
    return has_dash;
}

/* Shared table row parser used by detection and parsing.
 * Recognizes escaped pipes (\|) and escaped backslashes (\\) inside cells. */
static bool parse_table_row_span(const char *ls, size_t llen,
                                 char out_cells[][MAX_CELL_LEN], uint16_t max_cols,
                                 uint16_t *out_ncols)
{
    if (!ls || llen == 0 || ls[0] != '|') return false;
    const char *p = ls + 1;
    const char *end = ls + llen;
    uint16_t c = 0;

    while (p < end) {
        const char *q = p;
        while (q < end) {
            if (*q == '\\' && q + 1 < end && (q[1] == '|' || q[1] == '\\')) {
                q += 2;
                continue;
            }
            if (*q == '|') break;
            q++;
        }
        if (q == end) {
            /* Trailing non-whitespace after final pipe -> not a pure table row */
            while (p < end && isspace((unsigned char)*p)) p++;
            if (p != end) return false;
            break;
        }

        const char *cs = p;
        const char *ce = q;
        while (cs < ce && isspace((unsigned char)*cs)) cs++;
        while (ce > cs && isspace((unsigned char)ce[-1])) ce--;

        char tmp[MAX_CELL_LEN];
        size_t w = 0;
        for (const char *s = cs; s < ce; ) {
            char ch;
            if (*s == '\\' && s + 1 < ce && (s[1] == '|' || s[1] == '\\')) {
                ch = s[1];
                s += 2;
            } else {
                ch = *s++;
            }
            if (w + 1 >= MAX_CELL_LEN) return false;
            tmp[w++] = ch;
        }
        tmp[w] = '\0';
        if (!valid_utf8_cell(tmp)) return false;
        if (c >= max_cols) return false;
        if (out_cells) memcpy(out_cells[c], tmp, w + 1);
        c++;
        p = q + 1;
    }

    if (c == 0) return false;
    if (out_ncols) *out_ncols = c;
    return true;
}

static bool doc_ensure_cap(size_t need_bytes)
{
    size_t target = need_bytes + 1;
    if (target <= s_doc_cap && s_doc_buf) return true;
    size_t ncap = s_doc_cap ? s_doc_cap : INIT_DOC_CAP;
    while (ncap < target) {
        if (ncap > ((size_t)-1) / 2) { ncap = target; break; }
        ncap *= 2;
    }
    char *nb = heap_caps_realloc(s_doc_buf, ncap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!nb) nb = realloc(s_doc_buf, ncap);
    if (!nb) return false;
    if (!s_doc_buf) nb[0] = '\0';
    s_doc_buf = nb;
    s_doc_cap = ncap;
    return true;
}

/* Returns true ONLY when the entire document is a single pure pipe-table that fits
 * losslessly inside MAX_TBL_ROWS x MAX_TBL_COLS x MAX_CELL_LEN (no surrounding prose,
 * no multiple tables, no truncated rows/columns/cells). */
static bool is_pure_markdown_table(const char *md)
{
    if (!md || !md[0]) return false;
    uint16_t data_rows = 0;
    bool seen_table = false;
    bool seen_sep   = false;
    bool seen_blank_after_table = false;

    const char *p = md;
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        const char *ls = p;
        size_t llen = len;
        if (llen > 0 && ls[llen - 1] == '\r') llen--;
        while (llen > 0 && isspace((unsigned char)*ls)) { ls++; llen--; }
        while (llen > 0 && isspace((unsigned char)ls[llen - 1])) llen--;
        p = nl ? (nl + 1) : (p + len);

        if (llen == 0) {
            if (seen_table) seen_blank_after_table = true;
            continue;
        }
        /* Any non-pipe line or a second table block -> mixed Markdown document */
        if (ls[0] != '|' || seen_blank_after_table) return false;
        seen_table = true;

        /* Only the single delimiter row immediately following the header row is a separator */
        if (data_rows == 1 && !seen_sep && is_separator_row_span(ls, llen)) {
            seen_sep = true;
            continue;
        }

        uint16_t c = 0;
        if (!parse_table_row_span(ls, llen, NULL, MAX_TBL_COLS, &c)) return false;
        data_rows++;
        if (data_rows > MAX_TBL_ROWS) return false;
    }
    return data_rows > 0;
}

static void parse_markdown_to_table(const char *md)
{
    if (!s_cells) return;
    memset(s_cells, 0, sizeof(char) * MAX_TBL_ROWS * MAX_TBL_COLS * MAX_CELL_LEN);

    uint16_t r = 0, max_c = 0;
    bool seen_sep = false;
    const char *p = md;
    while (*p && r < MAX_TBL_ROWS) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        const char *ls = p;
        size_t llen = len;
        if (llen > 0 && ls[llen - 1] == '\r') llen--;
        while (llen > 0 && isspace((unsigned char)*ls)) { ls++; llen--; }
        while (llen > 0 && isspace((unsigned char)ls[llen - 1])) llen--;
        p = nl ? (nl + 1) : (p + len);

        if (llen == 0 || ls[0] != '|') continue;
        /* Only skip the single header delimiter row; preserve dash-only data rows */
        if (r == 1 && !seen_sep && is_separator_row_span(ls, llen)) {
            seen_sep = true;
            continue;
        }

        uint16_t c = 0;
        if (parse_table_row_span(ls, llen, s_cells[r], MAX_TBL_COLS, &c) && c > 0) {
            if (c > max_c) max_c = c;
            r++;
        }
    }

    if (r == 0 || max_c == 0) {
        s_rows = 5;
        s_cols = 4;
        strcpy(s_cells[0][0], "Item");
        strcpy(s_cells[0][1], "Value");
        strcpy(s_cells[0][2], "Unit");
        strcpy(s_cells[0][3], "Notes");
    } else {
        s_rows = r;
        s_cols = max_c;
    }
    if (s_sel_r >= s_rows) s_sel_r = 0;
    if (s_sel_c >= s_cols) s_sel_c = 0;
}

static bool doc_append(size_t *pos, const char *s, size_t n)
{
    if (!doc_ensure_cap(*pos + n)) return false;
    if (n > 0) memcpy(s_doc_buf + *pos, s, n);
    *pos += n;
    s_doc_buf[*pos] = '\0';
    return true;
}

static bool doc_append_escaped_cell(size_t *pos, const char *cell)
{
    for (const char *p = cell; *p; p++) {
        if (*p == '|' || *p == '\\') {
            char esc[2] = { '\\', *p };
            if (!doc_append(pos, esc, 2)) return false;
        } else {
            if (!doc_append(pos, p, 1)) return false;
        }
    }
    return true;
}

static bool serialize_table_to_markdown(void)
{
    if (!s_cells || !doc_ensure_cap(256)) return false;
    size_t pos = 0;
    s_doc_buf[0] = '\0';

    for (uint16_t r = 0; r < s_rows; r++) {
        if (!doc_append(&pos, "|", 1)) return false;
        for (uint16_t c = 0; c < s_cols; c++) {
            const char *cell = s_cells[r][c];
            if (!doc_append(&pos, " ", 1) ||
                !doc_append_escaped_cell(&pos, cell) ||
                !doc_append(&pos, " |", 2)) {
                return false;
            }
        }
        if (!doc_append(&pos, "\n", 1)) return false;

        if (r == 0) {
            if (!doc_append(&pos, "|", 1)) return false;
            for (uint16_t c = 0; c < s_cols; c++) {
                if (!doc_append(&pos, " --- |", 6)) return false;
            }
            if (!doc_append(&pos, "\n", 1)) return false;
        }
    }
    return true;
}

static bool sync_doc_from_active_view(void)
{
    if (s_mode == MD_MODE_TEXT && s_editor) {
        size_t need = ui_editor_get_text_len(s_editor);
        if (!doc_ensure_cap(need)) return false;
        ui_editor_get_text(s_editor, s_doc_buf, s_doc_cap);
        return true;
    } else if (s_mode == MD_MODE_TABLE) {
        if (s_cells && s_cell_ta && s_sel_r < s_rows && s_sel_c < s_cols) {
            const char *txt = lv_textarea_get_text(s_cell_ta);
            if (!valid_utf8_cell(txt)) return false;
            size_t len = strlen(txt);
            memcpy(s_cells[s_sel_r][s_sel_c], txt, len + 1);
            if (s_table) lv_table_set_cell_value(s_table, s_sel_r, s_sel_c, s_cells[s_sel_r][s_sel_c]);
        }
        return serialize_table_to_markdown();
    }
    return (s_doc_buf != NULL);
}

static void update_top_header(void);

static void mark_dirty(void)
{
    if (!s_doc_dirty) {
        s_doc_dirty = true;
        update_top_header();
    }
}

static void update_cell_bar(void)
{
    if (!s_cell_ta || !s_cell_ref || !s_cells) return;
    char ref[16];
    snprintf(ref, sizeof(ref), "%c%u", (char)('A' + s_sel_c), (unsigned)(s_sel_r + 1));
    lv_label_set_text(s_cell_ref, ref);
    s_updating_cell_bar = true;
    lv_textarea_set_text(s_cell_ta, s_cells[s_sel_r][s_sel_c]);
    s_updating_cell_bar = false;
    if (s_table) lv_obj_invalidate(s_table);
    ui_shell_set_status_right("");
}

static void refresh_table_widget(void)
{
    if (!s_table || !s_cells) return;
    lv_table_set_row_count(s_table, s_rows);
    lv_table_set_column_count(s_table, s_cols);

    int32_t col_w = (G3K_SCREEN_W - 2) / (s_cols > 0 ? s_cols : 1);
    if (col_w < 160) col_w = 160;
    for (uint16_t c = 0; c < s_cols; c++) {
        lv_table_set_column_width(s_table, c, col_w);
    }
    for (uint16_t r = 0; r < s_rows; r++) {
        for (uint16_t c = 0; c < s_cols; c++) {
            lv_table_set_cell_value(s_table, r, c, s_cells[r][c]);
        }
    }
    update_cell_bar();
}

static void on_table_draw(lv_event_t *e)
{
    lv_draw_task_t *draw_task = lv_event_get_draw_task(e);
    lv_draw_dsc_base_t *base = lv_draw_task_get_draw_dsc(draw_task);
    if (!base || base->part != LV_PART_ITEMS) return;

    uint32_t row = base->id1;
    uint32_t col = base->id2;
    bool active = (row == s_sel_r && col == s_sel_c);

    lv_draw_task_type_t dtype = lv_draw_task_get_type(draw_task);
    if (dtype == LV_DRAW_TASK_TYPE_FILL) {
        lv_draw_fill_dsc_t *fill = lv_draw_task_get_fill_dsc(draw_task);
        if (fill) {
            if (active)      fill->color = G3K_COL_FOCUS_BG;
            else if (row==0) fill->color = G3K_COL_SURFACE_ALT;
            else             fill->color = G3K_COL_SURFACE;
        }
    } else if (dtype == LV_DRAW_TASK_TYPE_LABEL) {
        lv_draw_label_dsc_t *lbl = lv_draw_task_get_label_dsc(draw_task);
        if (lbl) {
            const g3k_fonts_t *f = g3k_fonts_get();
            if (active) {
                lbl->color = G3K_COL_FOCUS_FG;
                lbl->font  = f->ui_bold_sm;
            } else if (row == 0) {
                lbl->color = G3K_COL_TEXT;
                lbl->font  = f->ui_bold_sm;
            } else {
                lbl->color = G3K_COL_TEXT;
                lbl->font  = f->mono_sm;
            }
        }
    }
}

static void on_cell_selected(lv_event_t *e)
{
    (void)e;
    uint32_t r = 0, c = 0;
    lv_table_get_selected_cell(s_table, &r, &c);
    if (r < s_rows && c < s_cols) {
        s_sel_r = (uint16_t)r;
        s_sel_c = (uint16_t)c;
        update_cell_bar();
    }
}

static void on_cell_changed(lv_event_t *e)
{
    (void)e;
    if (s_updating_cell_bar || !s_cells || !s_cell_ta) return;
    const char *txt = lv_textarea_get_text(s_cell_ta);
    if (strcmp(txt, s_cells[s_sel_r][s_sel_c]) != 0) {
        mark_dirty();
    }
}

static void on_cell_commit(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (!s_cells || !s_cell_ta || !s_table) return;
    const char *txt = lv_textarea_get_text(s_cell_ta);
    if (!valid_utf8_cell(txt)) {
        hal_audio_play(HAL_SFX_ERROR);
        ui_shell_toast("Cell too long");
        return;
    }
    if (strcmp(txt, s_cells[s_sel_r][s_sel_c]) != 0) {
        size_t len = strlen(txt);
        memcpy(s_cells[s_sel_r][s_sel_c], txt, len + 1);
        lv_table_set_cell_value(s_table, s_sel_r, s_sel_c, s_cells[s_sel_r][s_sel_c]);
        mark_dirty();
    }
    if (code == LV_EVENT_READY) {
        ui_shell_blur_input();
    }
}

static void fmt_short_title(const char *src, char *out, size_t sz)
{
    if (!out || sz == 0) return;
    if (!src) { out[0] = '\0'; return; }
    size_t slen = strlen(src);
    if (slen < sz) {
        memcpy(out, src, slen + 1);
        return;
    }
    if (sz <= 4) { out[0] = '\0'; return; }
    size_t cut = sz - 4;
    while (cut > 0 && (((unsigned char)src[cut] & 0xC0) == 0x80)) cut--;
    memcpy(out, src, cut);
    memcpy(out + cut, "...", 4);
}

static void update_top_header(void)
{
    const char *mode_str = (s_mode == MD_MODE_TABLE) ? "Sheet" : "Markdown";
    if (s_is_new_file) {
        ui_shell_set_top_title(mode_str, s_doc_dirty ? "Untitled*" : "Untitled");
        return;
    }
    char short_name[64];
    fmt_short_title(s_cur_fname, short_name, sizeof(short_name));
    char disp[72];
    snprintf(disp, sizeof(disp), "%s%s", short_name, s_doc_dirty ? "*" : "");
    ui_shell_set_top_title(mode_str, disp);
}

static void update_hints_for_mode(void)
{
    if (s_mode == MD_MODE_TABLE) {
        const g3k_hint_t hints[] = {
            { "Arrows", "Cell" },
            { "Enter",  "Edit" },
            { "Ctrl+S", "Save" },
            { "Alt+Z",  "Menu" },
            { "Alt+Q",  "Exit" },
        };
        ui_shell_set_hints(hints, sizeof(hints) / sizeof(hints[0]));
    } else {
        const g3k_hint_t hints[] = {
            { "Ctrl+S", "Save" },
            { "Alt+Z",  "Menu" },
            { "Alt+Q",  "Exit" },
        };
        ui_shell_set_hints(hints, sizeof(hints) / sizeof(hints[0]));
    }
}

static void on_editor_status(size_t line, size_t col, bool dirty, void *ctx)
{
    (void)ctx;
    char buf[32];
    snprintf(buf, sizeof(buf), "Ln %u, Col %u", (unsigned)line, (unsigned)col);
    ui_shell_set_status_right(buf);
    if (dirty && !s_doc_dirty) {
        s_doc_dirty = true;
        update_top_header();
    }
}

static void render_workspace(void)
{
    const g3k_fonts_t *f = g3k_fonts_get();
    if (s_editor) {
        ui_editor_destroy(s_editor);
        s_editor = NULL;
    }
    lv_obj_clean(s_workspace);
    s_table = NULL;
    s_cell_ta = NULL;
    s_cell_ref = NULL;

    update_top_header();
    update_hints_for_mode();

    if (s_mode == MD_MODE_TEXT) {
        s_editor = ui_editor_create(s_workspace, on_editor_status, NULL);
        if (s_editor) {
            g3k_state_lock();
            bool ren  = g3k_state_get()->settings.md_render;
            int ezoom = g3k_state_get()->settings.editor_zoom;
            g3k_state_unlock();
            ui_editor_set_md_render(s_editor, ren);
            if (ezoom != 0) ui_editor_set_zoom(s_editor, ezoom);
            if (s_stream_open_pending) {
                /* Caller (load_file_path) will populate s_editor atomically */
                s_stream_open_pending = false;
            } else if (!ui_editor_set_text(s_editor, s_doc_buf ? s_doc_buf : "")) {
                s_doc_truncated = true;
                ui_shell_toast("File truncated (read-only)");
            }
            if (s_cursor_at_end) {
                ui_editor_move_to_end(s_editor);
                s_cursor_at_end = false;
            }
            ui_editor_set_focused(s_editor, true);
        }
    } else {
        /* Formula / cell edit strip */
        lv_obj_t *bar = g3k_ui_pane(s_workspace, G3K_COL_PANEL);
        lv_obj_remove_flag(bar, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_size(bar, LV_PCT(100), 40);
        lv_obj_set_style_border_side(bar, LV_BORDER_SIDE_BOTTOM, 0);
        lv_obj_set_style_border_color(bar, G3K_COL_BORDER, 0);
        lv_obj_set_style_border_width(bar, 1, 0);
        lv_obj_set_flex_flow(bar, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(bar, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(bar, 0, 0);

        lv_obj_t *ref_box = g3k_ui_pane(bar, G3K_COL_SURFACE_ALT);
        lv_obj_remove_flag(ref_box, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_size(ref_box, 64, 39);
        lv_obj_set_style_border_side(ref_box, LV_BORDER_SIDE_RIGHT, 0);
        lv_obj_set_style_border_color(ref_box, G3K_COL_BORDER, 0);
        lv_obj_set_style_border_width(ref_box, 1, 0);

        s_cell_ref = lv_label_create(ref_box);
        lv_label_set_text(s_cell_ref, "A1");
        lv_obj_set_style_text_font(s_cell_ref, f->mono_md, 0);
        lv_obj_set_style_text_color(s_cell_ref, G3K_COL_TEXT, 0);
        lv_obj_center(s_cell_ref);

        s_cell_ta = g3k_ui_input(bar, "", false);
        lv_obj_set_flex_grow(s_cell_ta, 1);
        lv_obj_set_height(s_cell_ta, 39);
        lv_obj_set_style_border_width(s_cell_ta, 0, 0);
        lv_obj_set_style_bg_color(s_cell_ta, G3K_COL_PANEL, 0);
        lv_obj_add_event_cb(s_cell_ta, on_cell_changed, LV_EVENT_VALUE_CHANGED, NULL);
        lv_obj_add_event_cb(s_cell_ta, on_cell_commit, LV_EVENT_DEFOCUSED, NULL);
        lv_obj_add_event_cb(s_cell_ta, on_cell_commit, LV_EVENT_READY, NULL);

        /* Edge-to-edge sheet container */
        lv_obj_t *wrap = g3k_ui_pane(s_workspace, G3K_COL_BG);
        lv_obj_set_size(wrap, LV_PCT(100), LV_PCT(100));
        lv_obj_set_flex_grow(wrap, 1);

        s_table = lv_table_create(wrap);
        lv_obj_set_style_bg_color(s_table, G3K_COL_SURFACE, 0);
        lv_obj_set_style_border_width(s_table, 0, 0);
        lv_obj_set_style_radius(s_table, 0, 0);
        lv_obj_set_style_pad_all(s_table, 0, 0);
        lv_obj_set_style_bg_color(s_table, G3K_COL_SURFACE, LV_PART_ITEMS);
        lv_obj_set_style_border_color(s_table, G3K_COL_BORDER, LV_PART_ITEMS);
        lv_obj_set_style_border_width(s_table, 1, LV_PART_ITEMS);
        lv_obj_set_style_radius(s_table, 0, LV_PART_ITEMS);
        lv_obj_set_style_text_font(s_table, f->mono_sm, LV_PART_ITEMS);
        lv_obj_set_style_text_color(s_table, G3K_COL_TEXT, LV_PART_ITEMS);
        lv_obj_set_style_pad_ver(s_table, 11, LV_PART_ITEMS);
        lv_obj_set_style_pad_hor(s_table, 14, LV_PART_ITEMS);
        lv_obj_add_flag(s_table, LV_OBJ_FLAG_SEND_DRAW_TASK_EVENTS);
        lv_obj_add_event_cb(s_table, on_table_draw, LV_EVENT_DRAW_TASK_ADDED, NULL);
        lv_obj_add_event_cb(s_table, on_cell_selected, LV_EVENT_VALUE_CHANGED, NULL);
        lv_group_t *g = hal_input_get_group();
        if (g) lv_group_remove_obj(s_table);

        refresh_table_widget();
        ui_shell_blur_input();
    }
}

/* ---------- Actions ---------- */
static void restore_editor_focus(void)
{
    if (s_mode == MD_MODE_TEXT && s_editor) {
        ui_editor_set_focused(s_editor, true);
    } else {
        ui_shell_blur_input();
    }
}

static void strip_md_ext(char *s)
{
    size_t n = strlen(s);
    if (n >= 3 && s[n - 3] == '.' &&
        (s[n - 2] == 'm' || s[n - 2] == 'M') &&
        (s[n - 1] == 'd' || s[n - 1] == 'D')) {
        s[n - 3] = '\0';
    }
}

static void make_default_stem(char *out, size_t sz)
{
    time_t now = time(NULL);
    struct tm tm_now;
    localtime_r(&now, &tm_now);
    int yr = tm_now.tm_year + 1900;
    int mo = tm_now.tm_mon + 1;
    int dy = tm_now.tm_mday;
    if (yr < 2024 || yr > 9999) {
        yr = 2026;
        mo = 1;
        dy = 1;
    }
    unsigned uyr = (unsigned)(yr % 10000);
    unsigned umo = (unsigned)((mo >= 1 && mo <= 12) ? mo : 1);
    unsigned udy = (unsigned)((dy >= 1 && dy <= 31) ? dy : 1);

    char date_prefix[16];
    snprintf(date_prefix, sizeof(date_prefix), "%04u%02u%02u", uyr, umo, udy);

    for (unsigned ser = 1; ser <= 999; ser++) {
        char cand[32];
        snprintf(cand, sizeof(cand), "%s_%03u", date_prefix, ser);
        char path[sizeof(s_cur_path)];
        int n = snprintf(path, sizeof(path), "%s/%s.md", s_cur_dir, cand);
        if (n < 0 || (size_t)n >= sizeof(path)) break;
        struct stat st;
        if (stat(path, &st) != 0) {
            snprintf(out, sz, "%s", cand);
            return;
        }
    }
    snprintf(out, sz, "%s_999", date_prefix);
}

static bool path_fits_editor(const char *path)
{
    if (!path || !path[0]) return false;
    size_t plen = strlen(path);
    /* Keep room for ".tmp" / ".bak" alongside the full path. */
    if (plen >= sizeof(s_cur_path) - 4) return false;
    const char *base = strrchr(path, '/');
    size_t dlen = (base && base > path) ? (size_t)(base - path) : 0;
    size_t blen = base ? strlen(base + 1) : plen;
    if (dlen >= sizeof(s_cur_dir) || blen >= sizeof(s_cur_fname)) return false;
    return true;
}

static void commit_opened_path(const char *path)
{
    if (!path_fits_editor(path)) return;
    size_t plen = strlen(path);
    memcpy(s_cur_path, path, plen + 1);
    const char *base = strrchr(path, '/');
    if (base && base > path) {
        size_t dlen = (size_t)(base - path);
        memcpy(s_cur_dir, path, dlen);
        s_cur_dir[dlen] = '\0';
    } else {
        strcpy(s_cur_dir, G3K_DIR_NOTES);
    }
    const char *fname = base ? (base + 1) : path;
    size_t blen = strlen(fname);
    memcpy(s_cur_fname, fname, blen + 1);
    s_is_new_file   = false;
    s_doc_dirty     = false;
    s_doc_truncated = false;
}

static bool load_file_path(const char *path)
{
    if (!path || !path[0]) return false;
    if (!path_fits_editor(path)) {
        hal_audio_play(HAL_SFX_ERROR);
        ui_shell_toast("Path too long");
        return false;
    }
    struct stat fst;
    if (stat(path, &fst) != 0 || S_ISDIR(fst.st_mode)) {
        ESP_LOGW(TAG, "Open failed '%s': errno=%d (%s)", path, errno, strerror(errno));
        hal_audio_play(HAL_SFX_ERROR);
        ui_shell_toast("Open failed");
        return false;
    }

    /* Probe small files into a temporary buffer BEFORE touching s_cur_path,
     * s_doc_buf, s_mode, or s_editor so a failed open can NEVER cause Save to
     * overwrite the wrong file. */
    bool looks_table = false;
    char *probe = NULL;
    size_t probe_len = 0;
    if (fst.st_size > 0 && (size_t)fst.st_size <= MAX_TBL_PROBE_SZ) {
        FILE *f = fopen(path, "rb");
        if (!f) {
            ESP_LOGW(TAG, "Open failed '%s': errno=%d (%s)", path, errno, strerror(errno));
            hal_audio_play(HAL_SFX_ERROR);
            ui_shell_toast("Open failed");
            return false;
        }
        size_t to_read = (size_t)fst.st_size;
        probe = heap_caps_malloc(to_read + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!probe) probe = malloc(to_read + 1);
        if (!probe) {
            fclose(f);
            hal_audio_play(HAL_SFX_ERROR);
            ui_shell_toast("Out of memory");
            return false;
        }
        size_t rd = fread(probe, 1, to_read, f);
        bool rerr = (rd < to_read) || (ferror(f) != 0);
        fclose(f);
        if (rerr) {
            free(probe);
            hal_audio_play(HAL_SFX_ERROR);
            ui_shell_toast("Open failed");
            return false;
        }
        /* Reject UTF-16 / binary files containing BOM or embedded NUL bytes so they
         * can never be silently truncated at the first NUL byte on Open/Save. */
        const unsigned char *pu = (const unsigned char *)probe;
        bool is_utf16_or_nul = (rd >= 2 && ((pu[0] == 0xFF && pu[1] == 0xFE) ||
                                            (pu[0] == 0xFE && pu[1] == 0xFF))) ||
                               (memchr(probe, '\0', rd) != NULL);
        if (is_utf16_or_nul) {
            free(probe);
            ESP_LOGW(TAG, "Refused UTF-16/binary file '%s'", path);
            hal_audio_play(HAL_SFX_ERROR);
            ui_shell_toast("Unsupported format");
            return false;
        }
        probe[rd] = '\0';
        probe_len = rd;
        looks_table = is_pure_markdown_table(probe);
    }

    if (looks_table) {
        if (!doc_ensure_cap(probe_len)) {
            free(probe);
            hal_audio_play(HAL_SFX_ERROR);
            ui_shell_toast("Out of memory");
            return false;
        }
        memcpy(s_doc_buf, probe, probe_len + 1);
        free(probe);
        commit_opened_path(path);
        s_stream_open_pending = false;
        s_mode = MD_MODE_TABLE;
        s_cursor_at_end = false;
        parse_markdown_to_table(s_doc_buf);
        render_workspace();
        return true;
    }

    /* Text mode: if an editor already exists, load atomically into it first.
     * On failure, ui_editor preserves the old buffer and s_cur_path stays unchanged. */
    if (s_mode == MD_MODE_TEXT && s_editor) {
        bool ok = probe ? ui_editor_set_text(s_editor, probe)
                        : ui_editor_load_file(s_editor, path);
        free(probe);
        if (!ok) {
            hal_audio_play(HAL_SFX_ERROR);
            ui_shell_toast("Open failed");
            return false;
        }
        free(s_doc_buf);
        s_doc_buf = NULL;
        s_doc_cap = 0;
        commit_opened_path(path);
        ui_editor_move_to_end(s_editor);
        ui_editor_set_focused(s_editor, true);
        update_top_header();
        return true;
    }

    /* Switching from Table mode (or fresh launch): verify readability & encoding before rebuilding UI */
    if (!probe) {
        FILE *tf = fopen(path, "rb");
        if (!tf) {
            ESP_LOGW(TAG, "Open failed '%s': errno=%d (%s)", path, errno, strerror(errno));
            hal_audio_play(HAL_SFX_ERROR);
            ui_shell_toast("Open failed");
            return false;
        }
        unsigned char bom[2] = {0};
        size_t brd = fread(bom, 1, 2, tf);
        fclose(tf);
        if (brd == 2 && ((bom[0] == 0xFF && bom[1] == 0xFE) || (bom[0] == 0xFE && bom[1] == 0xFF))) {
            ESP_LOGW(TAG, "Refused UTF-16 file '%s'", path);
            hal_audio_play(HAL_SFX_ERROR);
            ui_shell_toast("Unsupported format");
            return false;
        }
    }

    bool had_table_view = (s_mode == MD_MODE_TABLE && s_table != NULL);
    md_mode_t prev_mode = s_mode;

    s_mode = MD_MODE_TEXT;
    s_stream_open_pending = true;
    s_cursor_at_end = false;
    render_workspace();

    bool ok = false;
    if (s_editor) {
        ok = probe ? ui_editor_set_text(s_editor, probe)
                   : ui_editor_load_file(s_editor, path);
    }
    free(probe);

    if (!ok) {
        if (had_table_view) {
            /* Restore previous table view & metadata completely untouched */
            s_mode = prev_mode;
            render_workspace();
        }
        hal_audio_play(HAL_SFX_ERROR);
        ui_shell_toast("Open failed");
        return false;
    }

    free(s_doc_buf);
    s_doc_buf = NULL;
    s_doc_cap = 0;
    commit_opened_path(path);
    ui_editor_move_to_end(s_editor);
    ui_editor_set_focused(s_editor, true);
    update_top_header();
    return true;
}

static bool write_document(const char *name)
{
    if (s_doc_truncated) {
        hal_audio_play(HAL_SFX_ERROR);
        ui_shell_toast("Read-only (truncated)");
        return false;
    }
    if (s_mode == MD_MODE_TABLE && !sync_doc_from_active_view()) {
        hal_audio_play(HAL_SFX_ERROR);
        ui_shell_toast("Cell too long");
        return false;
    }
    if (!hal_sdcard_is_mounted()) {
        hal_audio_play(HAL_SFX_ERROR);
        ui_shell_toast("No SD card");
        return false;
    }

    char dst[sizeof(s_cur_path)];
    if (!name && !s_is_new_file && s_cur_path[0]) {
        /* Ordinary Save: use the exact opened path directly instead of rebuilding from basename. */
        if (!path_fits_editor(s_cur_path)) {
            hal_audio_play(HAL_SFX_ERROR);
            ui_shell_toast("Path too long");
            return false;
        }
        memcpy(dst, s_cur_path, strlen(s_cur_path) + 1);
    } else {
        const char *src_name = name ? name : s_cur_fname;
        if (strlen(src_name) >= sizeof(s_cur_fname)) {
            hal_audio_play(HAL_SFX_ERROR);
            ui_shell_toast("Filename too long");
            return false;
        }
        char fname[sizeof(s_cur_fname)] = {0};
        memcpy(fname, src_name, strlen(src_name) + 1);
        trim_inplace(fname);
        if (!fname[0]) {
            char stem[48];
            make_default_stem(stem, sizeof(stem));
            snprintf(fname, sizeof(fname), "%s.md", stem);
        } else if (s_is_new_file && !name) {
            size_t fl = strlen(fname);
            if (fl < 3 || strcasecmp(fname + fl - 3, ".md") != 0) {
                if (fl + 3 >= sizeof(fname)) {
                    hal_audio_play(HAL_SFX_ERROR);
                    ui_shell_toast("Filename too long");
                    return false;
                }
                memcpy(fname + fl, ".md", 4);
            }
        }

        int dn = -1;
        if (strncmp(fname, G3K_SD_MOUNT "/", strlen(G3K_SD_MOUNT) + 1) == 0) {
            dn = snprintf(dst, sizeof(dst), "%s", fname);
        } else if (fname[0] == '/') {
            dn = snprintf(dst, sizeof(dst), "%s%s", G3K_SD_MOUNT, fname);
        } else if (strchr(fname, '/')) {
            dn = snprintf(dst, sizeof(dst), "%s/%s", G3K_SD_MOUNT, fname);
        } else {
            dn = snprintf(dst, sizeof(dst), "%s/%s", s_cur_dir, fname);
        }
        if (dn < 0 || (size_t)dn >= sizeof(dst) || !path_fits_editor(dst)) {
            hal_audio_play(HAL_SFX_ERROR);
            ui_shell_toast("Path too long");
            return false;
        }
    }

    /* Ensure destination directory exists only after destination path is validated */
    mkdir(G3K_DIR_NOTES, 0775);
    mkdir(s_cur_dir, 0775);

    /* Chunked streaming write: exclusive unique tmp -> fsync -> unique backup swap (A22) */
    char tmp_path[sizeof(s_cur_path) + 20];
    int fd = -1;
    for (int seq = 0; seq < 100; seq++) {
        int tn = snprintf(tmp_path, sizeof(tmp_path), "%s.g3k_tmp%d", dst, seq);
        if (tn < 0 || (size_t)tn >= sizeof(tmp_path)) {
            hal_audio_play(HAL_SFX_ERROR);
            ui_shell_toast("Path too long");
            return false;
        }
        fd = open(tmp_path, O_WRONLY | O_CREAT | O_EXCL, 0664);
        if (fd >= 0) break;
        if (errno != EEXIST) break;
    }
    FILE *f = (fd >= 0) ? fdopen(fd, "wb") : NULL;
    if (!f) {
        int err_no = errno;
        if (fd >= 0) { close(fd); unlink(tmp_path); }
        ESP_LOGE(TAG, "Save failed '%s': errno=%d (%s)", tmp_path, err_no, strerror(err_no));
        hal_audio_play(HAL_SFX_ERROR);
        ui_shell_toast(err_no == ENOSPC ? "Disk full" : "Save failed");
        return false;
    }

    size_t len = 0;
    bool io_err = false;
    if (s_mode == MD_MODE_TEXT) {
        io_err = !s_editor || !ui_editor_write_file(s_editor, f, &len);
    } else {
        if (!s_doc_buf) {
            io_err = true;
        } else {
            len = strlen(s_doc_buf);
            size_t wr = (len > 0) ? fwrite(s_doc_buf, 1, len, f) : 0;
            io_err = (wr != len) || (ferror(f) != 0);
        }
    }
    if (!io_err && fflush(f) != 0) io_err = true;
    if (!io_err && fsync(fileno(f)) != 0) io_err = true;
    if (fclose(f) != 0) io_err = true;

    if (io_err) {
        unlink(tmp_path);
        ESP_LOGE(TAG, "Write error '%s' (%u bytes written)", dst, (unsigned)len);
        hal_audio_play(HAL_SFX_ERROR);
        ui_shell_toast("Write error");
        return false;
    }

    /* Safe FATFS-compatible replace: move original to a unique unowned backup path first
     * so pre-existing manual .bak files are never removed or consumed (A22). */
    struct stat st;
    bool had_orig = (stat(dst, &st) == 0);
    char bak_path[sizeof(s_cur_path) + 20] = "";

    if (had_orig) {
        for (int seq = 0; seq < 100; seq++) {
            int bn = snprintf(bak_path, sizeof(bak_path), "%s.g3k_bak%d", dst, seq);
            if (bn < 0 || (size_t)bn >= sizeof(bak_path)) { bak_path[0] = '\0'; break; }
            struct stat bst;
            if (stat(bak_path, &bst) != 0 && errno == ENOENT) break;
            bak_path[0] = '\0';
        }
        if (!bak_path[0] || rename(dst, bak_path) != 0) {
            unlink(tmp_path);
            ESP_LOGE(TAG, "Backup rename failed '%s' -> '%s' (keeping original)", dst, bak_path);
            hal_audio_play(HAL_SFX_ERROR);
            ui_shell_toast("Save failed");
            return false;
        }
    }

    if (rename(tmp_path, dst) != 0) {
        bool restored = had_orig && (rename(bak_path, dst) == 0);
        if (restored) {
            unlink(tmp_path);
            ESP_LOGE(TAG, "Rename failed '%s' -> '%s' (original restored)", tmp_path, dst);
        } else {
            /* Keep tmp_path (and bak_path if present) intact for manual recovery */
            ESP_LOGE(TAG, "Rename failed '%s' -> '%s' (kept recovery file(s))", tmp_path, dst);
        }
        hal_audio_play(HAL_SFX_ERROR);
        ui_shell_toast("Save failed");
        return false;
    }

    if (had_orig) {
        unlink(bak_path);
    }
    ESP_LOGI(TAG, "Saved '%s' (%u bytes)", dst, (unsigned)len);
    commit_opened_path(dst);
    g3k_nextcloud_notify_dirty();
    if (s_editor) ui_editor_clear_dirty(s_editor);
    update_top_header();
    hal_audio_play(HAL_SFX_CONFIRM);
    return true;
}

static void do_new(void);

static bool write_current_file(void)
{
    return write_document(NULL);
}

static void exec_deferred_unsaved_act(unsaved_act_t act)
{
    if (act == UNSAVED_ACT_EXIT) {
        ui_shell_set_exit_guard(NULL, NULL);
        ui_shell_open_app(G3K_APP_LAUNCHER);
    } else if (act == UNSAVED_ACT_NEW) {
        do_new();
    } else if (act == UNSAVED_ACT_OPEN) {
        char path_copy[sizeof(s_pending_open_path)];
        snprintf(path_copy, sizeof(path_copy), "%s", s_pending_open_path);
        s_pending_open_path[0] = '\0';
        if (path_copy[0]) load_file_path(path_copy);
    } else {
        restore_editor_focus();
    }
}

/* ---------- Filename Modal (Pre-selected YYYYMMDD_NNN + fixed .md) ---------- */
static char s_confirm_overwrite[sizeof(s_cur_path)];

static void close_fn_dialog(bool restore_focus)
{
    s_confirm_overwrite[0] = '\0';
    if (s_fn_scrim) {
        ui_shell_clear_custom_input(s_fn_scrim);
        lv_obj_delete(s_fn_scrim);
        s_fn_scrim = NULL;
        s_fn_ta    = NULL;
        s_fn_err   = NULL;
    }
    s_fn_sel_all   = false;
    s_fn_after_act = UNSAVED_ACT_NONE;
    update_hints_for_mode();
    if (restore_focus) {
        restore_editor_focus();
    }
}

static void set_fn_err(const char *msg)
{
    if (s_fn_err) lv_label_set_text(s_fn_err, msg ? msg : "");
}

static void apply_fn_sel_style(void)
{
    if (!s_fn_ta) return;
    if (s_fn_sel_all) {
        lv_obj_set_style_bg_color(s_fn_ta, G3K_COL_FOCUS_BG, 0);
        lv_obj_set_style_text_color(s_fn_ta, G3K_COL_FOCUS_FG, 0);
        lv_obj_set_style_border_color(s_fn_ta, G3K_COL_FOCUS_BG, 0);
        lv_obj_set_style_border_opa(s_fn_ta, LV_OPA_TRANSP, LV_PART_CURSOR | LV_STATE_FOCUSED);
        lv_obj_set_style_bg_opa(s_fn_ta, LV_OPA_TRANSP, LV_PART_CURSOR | LV_STATE_FOCUSED);
    } else {
        lv_obj_set_style_bg_color(s_fn_ta, G3K_COL_BG, 0);
        lv_obj_set_style_text_color(s_fn_ta, G3K_COL_TEXT, 0);
        lv_obj_set_style_border_color(s_fn_ta, G3K_COL_BORDER_STRONG, 0);
        lv_obj_set_style_border_side(s_fn_ta, LV_BORDER_SIDE_LEFT, LV_PART_CURSOR | LV_STATE_FOCUSED);
        lv_obj_set_style_border_width(s_fn_ta, 2, LV_PART_CURSOR | LV_STATE_FOCUSED);
        lv_obj_set_style_border_color(s_fn_ta, G3K_COL_TEXT, LV_PART_CURSOR | LV_STATE_FOCUSED);
        lv_obj_set_style_border_opa(s_fn_ta, LV_OPA_COVER, LV_PART_CURSOR | LV_STATE_FOCUSED);
    }
    lv_obj_invalidate(s_fn_ta);
}

static void set_fn_sel_all(bool sel)
{
    if (s_fn_sel_all == sel) return;
    s_fn_sel_all = sel;
    apply_fn_sel_style();
}

static void confirm_fn_dialog(void)
{
    char stem[100] = {0};
    if (s_fn_ta) {
        const char *text = lv_textarea_get_text(s_fn_ta);
        if (strlen(text) >= sizeof(stem) || strchr(text, '/') || strchr(text, '\\')) {
            hal_audio_play(HAL_SFX_ERROR);
            set_fn_err("Invalid filename");
            return;
        }
        snprintf(stem, sizeof(stem), "%s", text);
    }
    trim_inplace(stem);
    strip_md_ext(stem);
    trim_inplace(stem);
    if (!stem[0]) {
        make_default_stem(stem, sizeof(stem));
    }

    char fname[128], dst[sizeof(s_cur_path)];
    snprintf(fname, sizeof(fname), "%s.md", stem);
    int dn = snprintf(dst, sizeof(dst), "%s/%s", s_cur_dir, fname);
    if (dn < 0 || (size_t)dn >= sizeof(dst) || !path_fits_editor(dst)) {
        hal_audio_play(HAL_SFX_ERROR);
        set_fn_err("Path too long");
        return;
    }
    if (strcasecmp(dst, s_cur_path) != 0) {
        struct stat st;
        if (stat(dst, &st) == 0) {
            if (!S_ISREG(st.st_mode)) {
                hal_audio_play(HAL_SFX_ERROR);
                set_fn_err("Name is a folder");
                return;
            }
            if (strcmp(s_confirm_overwrite, dst) != 0) {
                snprintf(s_confirm_overwrite, sizeof(s_confirm_overwrite), "%s", dst);
                hal_audio_play(HAL_SFX_ERROR);
                set_fn_err("Exists - Enter to replace");
                return;
            }
        } else if (errno != ENOENT) {
            hal_audio_play(HAL_SFX_ERROR);
            set_fn_err("SD read error");
            return;
        }
    }
    bool save_now = s_fn_save_now;
    unsaved_act_t after_act = s_fn_after_act;
    close_fn_dialog(false);
    if (save_now) {
        if (write_document(fname) && after_act != UNSAVED_ACT_NONE) {
            exec_deferred_unsaved_act(after_act);
            return;
        }
    } else {
        snprintf(s_cur_fname, sizeof(s_cur_fname), "%s", fname);
        snprintf(s_cur_path, sizeof(s_cur_path), "%s", dst);
        s_is_new_file = false;
        s_doc_dirty   = true;
        update_top_header();
        hal_audio_play(HAL_SFX_CONFIRM);
    }
    restore_editor_focus();
}

static void fn_dialog_commit_cb(const char *utf8, void *ctx)
{
    (void)ctx;
    if (!s_fn_ta || !utf8 || !utf8[0]) return;
    set_fn_err("");
    if (s_fn_sel_all) {
        lv_textarea_set_text(s_fn_ta, "");
        set_fn_sel_all(false);
    }
    lv_textarea_add_text(s_fn_ta, utf8);
}

static bool is_invalid_fat_char(uint32_t ch)
{
    return ch == '/' || ch == '\\' || ch == ':' || ch == '*' ||
           ch == '?' || ch == '"'  || ch == '<' || ch == '>' || ch == '|';
}

static bool fn_dialog_key_cb(uint32_t lv_key, uint8_t mod, uint8_t hid, void *ctx)
{
    (void)ctx;
    if (!s_fn_ta) return true;

    bool ctrl = (mod & (HAL_MOD_LCTRL | HAL_MOD_RCTRL)) != 0;
    bool alt  = (mod & (HAL_MOD_LALT  | HAL_MOD_RALT))  != 0;
    bool gui  = (mod & (HAL_MOD_LGUI  | HAL_MOD_RGUI))  != 0;

    if (lv_key == LV_KEY_ESC) {
        hal_audio_play(HAL_SFX_BACK);
        close_fn_dialog(true);
        return true;
    }
    if (lv_key == LV_KEY_ENTER) {
        confirm_fn_dialog();
        return true;
    }
    if ((ctrl || gui) && !alt && (hid == 0x04 || lv_key == 0x01)) { /* Ctrl/Cmd+A */
        if (lv_textarea_get_text(s_fn_ta)[0]) set_fn_sel_all(true);
        return true;
    }
    if (lv_key == LV_KEY_BACKSPACE || lv_key == LV_KEY_DEL) {
        set_fn_err("");
        if (s_fn_sel_all) {
            lv_textarea_set_text(s_fn_ta, "");
            set_fn_sel_all(false);
        } else if (lv_key == LV_KEY_BACKSPACE) {
            lv_textarea_delete_char(s_fn_ta);
        } else {
            lv_textarea_delete_char_forward(s_fn_ta);
        }
        return true;
    }
    if (lv_key == LV_KEY_LEFT || lv_key == LV_KEY_HOME || lv_key == LV_KEY_UP) {
        if (s_fn_sel_all) {
            set_fn_sel_all(false);
            lv_textarea_set_cursor_pos(s_fn_ta, 0);
        } else if (lv_key == LV_KEY_HOME) {
            lv_textarea_set_cursor_pos(s_fn_ta, 0);
        } else if (lv_key == LV_KEY_LEFT) {
            lv_textarea_cursor_left(s_fn_ta);
        }
        return true;
    }
    if (lv_key == LV_KEY_RIGHT || lv_key == LV_KEY_END || lv_key == LV_KEY_DOWN) {
        if (s_fn_sel_all) {
            set_fn_sel_all(false);
            lv_textarea_set_cursor_pos(s_fn_ta, LV_TEXTAREA_CURSOR_LAST);
        } else if (lv_key == LV_KEY_END) {
            lv_textarea_set_cursor_pos(s_fn_ta, LV_TEXTAREA_CURSOR_LAST);
        } else if (lv_key == LV_KEY_RIGHT) {
            lv_textarea_cursor_right(s_fn_ta);
        }
        return true;
    }
    if (!ctrl && !alt && !gui && lv_key >= 0x20 && lv_key < 0x7F) {
        if (is_invalid_fat_char(lv_key)) return true;
        set_fn_err("");
        if (s_fn_sel_all) {
            lv_textarea_set_text(s_fn_ta, "");
            set_fn_sel_all(false);
        }
        lv_textarea_add_char(s_fn_ta, lv_key);
        return true;
    }
    return true;
}

static void on_fn_scrim_click(lv_event_t *e)
{
    if (lv_event_get_target(e) == s_fn_scrim) {
        hal_audio_play(HAL_SFX_BACK);
        close_fn_dialog(true);
    }
}

static void on_fn_ta_click(lv_event_t *e)
{
    (void)e;
    if (s_fn_sel_all) {
        set_fn_sel_all(false);
    }
}

static void on_fn_cancel_btn(lv_event_t *e)
{
    (void)e;
    hal_audio_play(HAL_SFX_BACK);
    close_fn_dialog(true);
}

static void on_fn_ok_btn(lv_event_t *e)
{
    (void)e;
    confirm_fn_dialog();
}

static void open_fn_dialog(bool save_now, unsaved_act_t after_act)
{
    close_fn_dialog(false);
    ui_shell_blur_input();
    hal_audio_play(HAL_SFX_MENU);

    s_fn_save_now  = save_now;
    s_fn_after_act = after_act;

    char init_stem[sizeof(s_cur_fname)] = {0};
    if (s_is_new_file || !s_cur_fname[0]) {
        make_default_stem(init_stem, sizeof(init_stem));
    } else {
        snprintf(init_stem, sizeof(init_stem), "%s", s_cur_fname);
        strip_md_ext(init_stem);
        if (!init_stem[0]) make_default_stem(init_stem, sizeof(init_stem));
    }

    const g3k_fonts_t *f = g3k_fonts_get();

    s_fn_scrim = lv_obj_create(lv_layer_top());
    lv_obj_set_size(s_fn_scrim, G3K_SCREEN_W, G3K_CONTENT_H);
    lv_obj_align(s_fn_scrim, LV_ALIGN_TOP_LEFT, 0, G3K_STATUS_BAR_H);
    lv_obj_remove_flag(s_fn_scrim, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(s_fn_scrim, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_fn_scrim, LV_OPA_60, 0);
    lv_obj_set_style_border_width(s_fn_scrim, 0, 0);
    lv_obj_set_style_radius(s_fn_scrim, 0, 0);
    lv_obj_set_style_pad_all(s_fn_scrim, 0, 0);
    lv_obj_add_event_cb(s_fn_scrim, on_fn_scrim_click, LV_EVENT_CLICKED, NULL);

    lv_obj_t *box = lv_obj_create(s_fn_scrim);
    lv_obj_set_size(box, 560, LV_SIZE_CONTENT);
    lv_obj_center(box);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(box, G3K_COL_CTX_BG, 0);
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(box, G3K_COL_CTX_BORDER, 0);
    lv_obj_set_style_border_width(box, 1, 0);
    lv_obj_set_style_radius(box, 0, 0);
    lv_obj_set_style_pad_all(box, 0, 0);
    lv_obj_set_flex_flow(box, LV_FLEX_FLOW_COLUMN);

    g3k_ui_pane_hdr(box, save_now ? "SAVE FILE" : "RENAME", "", NULL);

    lv_obj_t *body = g3k_ui_pane(box, G3K_COL_CTX_BG);
    lv_obj_remove_flag(body, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(body, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_pad_all(body, 14, 0);
    lv_obj_set_flex_flow(body, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(body, 12, 0);

    /* Input row: [ stem input ] [ .md ] */
    lv_obj_t *row = lv_obj_create(body);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(row, LV_PCT(100), 40);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_style_pad_all(row, 0, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(row, 0, 0);

    s_fn_ta = g3k_ui_input(row, "", false);
    lv_obj_set_height(s_fn_ta, 40);
    lv_obj_set_flex_grow(s_fn_ta, 1);
    lv_textarea_set_max_length(s_fn_ta, 96);
    lv_textarea_set_text(s_fn_ta, init_stem);
    lv_textarea_set_cursor_pos(s_fn_ta, LV_TEXTAREA_CURSOR_LAST);
    lv_obj_add_state(s_fn_ta, LV_STATE_FOCUSED);
    lv_obj_add_event_cb(s_fn_ta, on_fn_ta_click, LV_EVENT_CLICKED, NULL);
    lv_group_t *grp = hal_input_get_group();
    if (grp) lv_group_remove_obj(s_fn_ta);

    lv_obj_t *ext_box = lv_obj_create(row);
    lv_obj_remove_flag(ext_box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(ext_box, LV_SIZE_CONTENT, 40);
    lv_obj_set_style_bg_color(ext_box, G3K_COL_SURFACE_ALT, 0);
    lv_obj_set_style_bg_opa(ext_box, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(ext_box, G3K_COL_BORDER_STRONG, 0);
    lv_obj_set_style_border_width(ext_box, 1, 0);
    lv_obj_set_style_border_side(ext_box, LV_BORDER_SIDE_TOP | LV_BORDER_SIDE_RIGHT | LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_radius(ext_box, 0, 0);
    lv_obj_set_style_pad_hor(ext_box, 12, 0);
    lv_obj_set_style_pad_ver(ext_box, 0, 0);

    lv_obj_t *ext_lbl = lv_label_create(ext_box);
    lv_label_set_text(ext_lbl, ".md");
    lv_obj_set_style_text_font(ext_lbl, f->mono_sm, 0);
    lv_obj_set_style_text_color(ext_lbl, G3K_COL_TEXT_MUTED, 0);
    lv_obj_center(ext_lbl);

    /* Action buttons for touch + left-aligned inline error slot (zero extra height/jitter) */
    lv_obj_t *acts = lv_obj_create(body);
    lv_obj_remove_flag(acts, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(acts, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(acts, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(acts, 0, 0);
    lv_obj_set_style_pad_all(acts, 0, 0);
    lv_obj_set_flex_flow(acts, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(acts, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(acts, 8, 0);

    s_fn_err = lv_label_create(acts);
    lv_obj_remove_flag(s_fn_err, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_grow(s_fn_err, 1);
    lv_obj_set_height(s_fn_err, LV_SIZE_CONTENT);
    lv_label_set_long_mode(s_fn_err, LV_LABEL_LONG_CLIP);
    lv_label_set_text(s_fn_err, "");
    lv_obj_set_style_text_font(s_fn_err, f->mono_sm, 0);
    lv_obj_set_style_text_color(s_fn_err, G3K_COL_DANGER, 0);

    lv_obj_t *b_cancel = g3k_ui_btn_outline(acts, "Cancel", on_fn_cancel_btn, NULL);
    lv_obj_t *b_ok     = g3k_ui_btn(acts, save_now ? "Save" : "Rename", G3K_COL_FOCUS_BG, on_fn_ok_btn, NULL);
    if (grp) {
        lv_group_remove_obj(b_cancel);
        lv_group_remove_obj(b_ok);
    }

    s_fn_sel_all = true;
    apply_fn_sel_style();
    ui_shell_set_custom_input(fn_dialog_key_cb, fn_dialog_commit_cb, s_fn_scrim);
    const g3k_hint_t mh[] = {
        { "Enter", save_now ? "Save" : "Rename" },
        { "Esc",   "Cancel" },
    };
    ui_shell_set_hints(mh, sizeof(mh) / sizeof(mh[0]));
}

static void do_save(void)
{
    if (s_is_new_file || !s_cur_fname[0]) {
        open_fn_dialog(true, UNSAVED_ACT_NONE);
        return;
    }
    write_current_file();
    restore_editor_focus();
}

static bool has_unsaved_edits(void)
{
    if (s_mode == MD_MODE_TABLE && s_cells && s_cell_ta && s_sel_r < s_rows && s_sel_c < s_cols) {
        if (strcmp(lv_textarea_get_text(s_cell_ta), s_cells[s_sel_r][s_sel_c]) != 0) {
            s_doc_dirty = true;
            update_top_header();
        }
    }
    if (s_mode == MD_MODE_TEXT && s_editor && ui_editor_is_dirty(s_editor)) {
        s_doc_dirty = true;
        update_top_header();
    }
    return s_doc_dirty;
}

/* ---------- Unsaved Changes Confirmation Modal ---------- */
static void close_unsaved_dialog(void)
{
    if (s_unsaved_scrim) {
        lv_obj_delete(s_unsaved_scrim);
        s_unsaved_scrim = NULL;
        s_unsaved_list  = NULL;
        update_hints_for_mode();
    }
}

static void run_unsaved_choice(int idx)
{
    unsaved_act_t act = s_unsaved_act;
    s_unsaved_act = UNSAVED_ACT_NONE;
    close_unsaved_dialog();
    if (idx == 0) {
        /* Save */
        if (s_is_new_file || !s_cur_fname[0]) {
            open_fn_dialog(true, act);
        } else if (write_current_file()) {
            exec_deferred_unsaved_act(act);
        } else {
            s_pending_open_path[0] = '\0';
            restore_editor_focus();
        }
    } else if (idx == 1) {
        /* Don't Save */
        s_is_new_file = false;
        s_doc_dirty   = false;
        if (s_editor) ui_editor_clear_dirty(s_editor);
        hal_audio_play(HAL_SFX_BACK);
        exec_deferred_unsaved_act(act);
    } else {
        /* Cancel */
        s_pending_open_path[0] = '\0';
        hal_audio_play(HAL_SFX_BACK);
        restore_editor_focus();
    }
}

static void on_unsaved_row_click(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    run_unsaved_choice(idx);
}

static void on_unsaved_scrim_click(lv_event_t *e)
{
    if (lv_event_get_target(e) == s_unsaved_scrim) {
        run_unsaved_choice(2);
    }
}

static void render_unsaved_rows(void)
{
    if (!s_unsaved_list) return;
    lv_obj_clean(s_unsaved_list);
    static const char *const k_labels[3] = { "Save", "Don't Save", "Cancel" };
    static const char *const k_rights[3] = { "S",    "N",          "Esc"    };
    for (int i = 0; i < 3; i++) {
        g3k_ui_menu_row(s_unsaved_list, k_labels[i], k_rights[i],
                        i == s_unsaved_idx, false, 46,
                        on_unsaved_row_click, (void *)(intptr_t)i);
    }
}

static void open_unsaved_dialog(unsaved_act_t act)
{
    close_unsaved_dialog();
    ui_shell_blur_input();
    hal_audio_play(HAL_SFX_MENU);
    s_unsaved_idx = 0;
    s_unsaved_act = act;

    s_unsaved_scrim = lv_obj_create(lv_layer_top());
    lv_obj_set_size(s_unsaved_scrim, G3K_SCREEN_W, G3K_CONTENT_H);
    lv_obj_align(s_unsaved_scrim, LV_ALIGN_TOP_LEFT, 0, G3K_STATUS_BAR_H);
    lv_obj_remove_flag(s_unsaved_scrim, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(s_unsaved_scrim, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_unsaved_scrim, LV_OPA_60, 0);
    lv_obj_set_style_border_width(s_unsaved_scrim, 0, 0);
    lv_obj_set_style_radius(s_unsaved_scrim, 0, 0);
    lv_obj_set_style_pad_all(s_unsaved_scrim, 0, 0);
    lv_obj_add_event_cb(s_unsaved_scrim, on_unsaved_scrim_click, LV_EVENT_CLICKED, NULL);

    lv_obj_t *box = lv_obj_create(s_unsaved_scrim);
    lv_obj_set_size(box, 380, LV_SIZE_CONTENT);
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

    g3k_ui_pane_hdr(box, "UNSAVED CHANGES", "", NULL);

    s_unsaved_list = lv_obj_create(box);
    lv_obj_set_size(s_unsaved_list, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_remove_flag(s_unsaved_list, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(s_unsaved_list, G3K_COL_CTX_BG, 0);
    lv_obj_set_style_bg_opa(s_unsaved_list, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_unsaved_list, 0, 0);
    lv_obj_set_style_radius(s_unsaved_list, 0, 0);
    lv_obj_set_style_pad_all(s_unsaved_list, 0, 0);
    lv_obj_set_flex_flow(s_unsaved_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_unsaved_list, 0, 0);

    render_unsaved_rows();
    const g3k_hint_t uh[] = {
        { "Enter", "Confirm" },
        { "Esc",   "Cancel" },
    };
    ui_shell_set_hints(uh, sizeof(uh) / sizeof(uh[0]));
}

bool app_markdown_busy(void)
{
    return s_fn_scrim || s_unsaved_scrim || has_unsaved_edits();
}

bool app_markdown_has_path(const char *path)
{
    return s_workspace && s_cur_path[0] && !strcasecmp(path, s_cur_path);
}

void app_markdown_retarget(const char *from, const char *to)
{
    if (!app_markdown_has_path(from)) return;
    if (!path_fits_editor(to)) return;
    /* Preserve live widgets, dirty state and selection, including edits since the last save. */
    const char *base = strrchr(to, '/');
    if (base && base > to) {
        size_t dlen = (size_t)(base - to);
        memcpy(s_cur_dir, to, dlen);
        s_cur_dir[dlen] = '\0';
    }
    const char *fname = base ? (base + 1) : to;
    memcpy(s_cur_fname, fname, strlen(fname) + 1);
    memcpy(s_cur_path, to, strlen(to) + 1);
    s_confirm_overwrite[0] = '\0';
    update_top_header();
}

static bool md_exit_guard_cb(void *ctx)
{
    (void)ctx;
    if (s_fn_scrim || s_unsaved_scrim) {
        return true;
    }
    if (has_unsaved_edits()) {
        open_unsaved_dialog(UNSAVED_ACT_EXIT);
        return true;
    }
    return false;
}

static void do_new(void)
{
    if (s_doc_buf) s_doc_buf[0] = '\0';
    s_doc_truncated = false;
    s_stream_open_pending = false;
    strcpy(s_cur_dir, G3K_DIR_NOTES);
    s_cur_fname[0] = '\0';
    s_cur_path[0]  = '\0';
    s_is_new_file  = true;
    s_doc_dirty    = false;
    if (s_mode == MD_MODE_TABLE) parse_markdown_to_table("");
    render_workspace();
}

static char s_open_names[12][256];
static char s_open_labels[12][64];
static void ctx_pick_file(void *ud)
{
    const char *name = (const char *)ud;
    if (!name) return;
    char full[sizeof(s_cur_path)];
    int n = snprintf(full, sizeof(full), "%s/%s", G3K_DIR_NOTES, name);
    if (n < 0 || (size_t)n >= sizeof(full) || !path_fits_editor(full)) {
        hal_audio_play(HAL_SFX_ERROR);
        ui_shell_toast("Path too long");
        return;
    }
    if (has_unsaved_edits()) {
        memcpy(s_pending_open_path, full, (size_t)n + 1);
        open_unsaved_dialog(UNSAVED_ACT_OPEN);
        return;
    }
    load_file_path(full);
}

static void open_file_picker_ctx(void *ud)
{
    (void)ud;
    if (!hal_sdcard_is_mounted()) { ui_shell_toast("No SD card"); return; }
    g3k_ctx_item_t items[12] = {0};
    size_t n = 0;
    DIR *d = opendir(G3K_DIR_NOTES);
    if (d) {
        struct dirent *ent;
        while ((ent = readdir(d)) != NULL && n < 12) {
            if (ent->d_name[0] == '.') continue;
            size_t nlen = strlen(ent->d_name);
            if (nlen >= sizeof(s_open_names[n])) continue;
            memcpy(s_open_names[n], ent->d_name, nlen + 1);
            fmt_short_title(s_open_names[n], s_open_labels[n], sizeof(s_open_labels[n]));
            items[n].label = s_open_labels[n];
            items[n].right = "";
            items[n].cb    = ctx_pick_file;
            items[n].user_data = s_open_names[n];
            items[n].adj_cb = NULL;
            n++;
        }
        closedir(d);
    }
    if (n == 0) { ui_shell_toast("No notes"); return; }
    ui_shell_open_picker("OPEN FILE", items, n);
}

static void ctx_toggle_render(void *ud)
{
    (void)ud;
    g3k_state_lock();
    bool next = !g3k_state_get()->settings.md_render;
    g3k_state_get()->settings.md_render = next;
    g3k_state_unlock();
    g3k_state_save_settings();
    if (s_editor) {
        ui_editor_set_md_render(s_editor, next);
        ui_editor_set_focused(s_editor, true);
    }
}

static void ctx_save(void *ud)    { (void)ud; do_save(); }
static void ctx_save_as(void *ud) { (void)ud; open_fn_dialog(true, UNSAVED_ACT_NONE); }
static void ctx_rename(void *ud)  { (void)ud; open_fn_dialog(false, UNSAVED_ACT_NONE); }
static void ctx_new(void *ud)
{
    (void)ud;
    if (has_unsaved_edits()) {
        open_unsaved_dialog(UNSAVED_ACT_NEW);
        return;
    }
    do_new();
}
static void ctx_add_row(void *ud) { (void)ud; if (s_rows < MAX_TBL_ROWS) { s_rows++; mark_dirty(); refresh_table_widget(); } }
static void ctx_del_row(void *ud) { (void)ud; if (s_rows > 1) { s_rows--; if (s_sel_r >= s_rows) s_sel_r = s_rows - 1; mark_dirty(); refresh_table_widget(); } }
static void ctx_add_col(void *ud) { (void)ud; if (s_cols < MAX_TBL_COLS) { s_cols++; mark_dirty(); refresh_table_widget(); } }
static void ctx_del_col(void *ud) { (void)ud; if (s_cols > 1) { s_cols--; if (s_sel_c >= s_cols) s_sel_c = s_cols - 1; mark_dirty(); refresh_table_widget(); } }

static void open_md_ctx(void)
{
    g3k_ctx_item_t items[10];
    size_t n = 0;
    if (s_mode == MD_MODE_TEXT) {
        g3k_state_lock();
        bool ren = g3k_state_get()->settings.md_render;
        g3k_state_unlock();
        items[n++] = (g3k_ctx_item_t){ "Save",            "Ctrl+S",           ctx_save,             NULL, NULL };
        items[n++] = (g3k_ctx_item_t){ "Save As",         "",                 ctx_save_as,          NULL, NULL };
        if (!s_is_new_file) items[n++] = (g3k_ctx_item_t){ "Rename", "", ctx_rename, NULL, NULL };
        items[n++] = (g3k_ctx_item_t){ "Markdown Render", ren ? "On" : "Off", ctx_toggle_render,    NULL, NULL };
        items[n++] = (g3k_ctx_item_t){ "Open File",       "",                 open_file_picker_ctx, NULL, NULL };
        items[n++] = (g3k_ctx_item_t){ "New Document",    "",                 ctx_new,              NULL, NULL };
        ui_shell_open_ctx("MARKDOWN", items, n);
    } else {
        items[n++] = (g3k_ctx_item_t){ "Save",          "Ctrl+S", ctx_save,             NULL, NULL };
        items[n++] = (g3k_ctx_item_t){ "Save As",       "",       ctx_save_as,          NULL, NULL };
        if (!s_is_new_file) items[n++] = (g3k_ctx_item_t){ "Rename", "", ctx_rename, NULL, NULL };
        items[n++] = (g3k_ctx_item_t){ "Open File",     "",       open_file_picker_ctx, NULL, NULL };
        items[n++] = (g3k_ctx_item_t){ "New Sheet",     "",       ctx_new,              NULL, NULL };
        items[n++] = (g3k_ctx_item_t){ "Add Row",       "",       ctx_add_row,          NULL, NULL };
        items[n++] = (g3k_ctx_item_t){ "Delete Row",    "",       ctx_del_row,          NULL, NULL };
        items[n++] = (g3k_ctx_item_t){ "Add Column",    "",       ctx_add_col,          NULL, NULL };
        items[n++] = (g3k_ctx_item_t){ "Delete Column", "",       ctx_del_col,          NULL, NULL };
        ui_shell_open_ctx("SHEET", items, n);
    }
}

static bool md_key_cb(uint32_t lv_key, uint8_t mod, uint8_t hid, void *ctx)
{
    (void)ctx;

    /* Unsaved changes modal captures all keys */
    if (s_unsaved_scrim) {
        if (lv_key == LV_KEY_ESC || lv_key == 'c' || lv_key == 'C') {
            run_unsaved_choice(2);
        } else if (lv_key == LV_KEY_DOWN) {
            s_unsaved_idx = (s_unsaved_idx + 1) % 3;
            hal_audio_play(HAL_SFX_NAV);
            render_unsaved_rows();
        } else if (lv_key == LV_KEY_UP) {
            s_unsaved_idx = (s_unsaved_idx + 2) % 3;
            hal_audio_play(HAL_SFX_NAV);
            render_unsaved_rows();
        } else if (lv_key == LV_KEY_ENTER) {
            run_unsaved_choice(s_unsaved_idx);
        } else if (lv_key == 's' || lv_key == 'S') {
            run_unsaved_choice(0);
        } else if (lv_key == 'n' || lv_key == 'N' || lv_key == 'd' || lv_key == 'D') {
            run_unsaved_choice(1);
        }
        return true;
    }

    /* Filename modal active: Ctrl+S confirms; block Alt+Z underneath */
    if (s_fn_scrim) {
        bool save_mod = (mod & (HAL_MOD_LCTRL | HAL_MOD_RCTRL | HAL_MOD_LGUI | HAL_MOD_RGUI)) != 0;
        if (save_mod && (hid == 0x16 || lv_key == 0x13)) {
            confirm_fn_dialog();
        } else if (lv_key == LV_KEY_ESC) {
            hal_audio_play(HAL_SFX_BACK);
            close_fn_dialog(true);
        }
        return true;
    }

    bool save_mod = (mod & (HAL_MOD_LCTRL | HAL_MOD_RCTRL | HAL_MOD_LGUI | HAL_MOD_RGUI)) != 0;
    if (save_mod && (hid == 0x16 || lv_key == 0x13)) { do_save(); return true; }
    if (HAL_IS_MENU_KEY(lv_key, mod, hid)) { open_md_ctx(); return true; }
    if (s_mode == MD_MODE_TABLE) {
        if (lv_key == LV_KEY_DOWN)  { if (s_sel_r + 1 < s_rows) { s_sel_r++; hal_audio_play(HAL_SFX_NAV); } update_cell_bar(); return true; }
        if (lv_key == LV_KEY_UP)    { if (s_sel_r > 0)          { s_sel_r--; hal_audio_play(HAL_SFX_NAV); } update_cell_bar(); return true; }
        if (lv_key == LV_KEY_RIGHT) { if (s_sel_c + 1 < s_cols) { s_sel_c++; hal_audio_play(HAL_SFX_NAV); } update_cell_bar(); return true; }
        if (lv_key == LV_KEY_LEFT)  { if (s_sel_c > 0)          { s_sel_c--; hal_audio_play(HAL_SFX_NAV); } update_cell_bar(); return true; }
        if (lv_key == LV_KEY_ENTER && s_cell_ta) { hal_audio_play(HAL_SFX_CONFIRM); ui_shell_focus_input(s_cell_ta); return true; }
    } else if (lv_key == LV_KEY_ENTER && s_editor) {
        hal_audio_play(HAL_SFX_CONFIRM);
        ui_editor_set_focused(s_editor, true);
        return true;
    }
    return false;
}

void app_markdown_create(lv_obj_t *parent, const char *open_path)
{
    doc_ensure_cap(INIT_DOC_CAP - 1);
    if (!s_cells)   s_cells   = calloc(MAX_TBL_ROWS, sizeof(*s_cells));
    s_doc_truncated = false;

    /* Full-bleed edge-to-edge workspace (no subbar chrome!) */
    s_workspace = g3k_ui_pane(parent, G3K_COL_BG);
    lv_obj_set_size(s_workspace, LV_PCT(100), LV_PCT(100));
    lv_obj_remove_flag(s_workspace, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(s_workspace, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_workspace, 0, 0);

    bool opened = false;
    if (open_path && open_path[0]) {
        s_next_mode = -1;
        opened = load_file_path(open_path);
    }
    if (!opened) {
        md_mode_t init_m = (s_next_mode >= 0) ? (md_mode_t)s_next_mode : MD_MODE_TABLE;
        s_next_mode = -1;
        s_mode = init_m;
        s_cur_fname[0] = '\0';
        s_cur_path[0]  = '\0';
        s_is_new_file  = true;
        s_doc_dirty    = false;
        if (s_mode == MD_MODE_TABLE) parse_markdown_to_table("");
        render_workspace();
    }
    ui_shell_set_app_key_cb(md_key_cb, NULL);
    ui_shell_set_exit_guard(md_exit_guard_cb, NULL);
}

void app_markdown_destroy(void)
{
    close_fn_dialog(false);
    close_unsaved_dialog();
    s_unsaved_act = UNSAVED_ACT_NONE;
    s_pending_open_path[0] = '\0';
    if (s_editor) {
        ui_editor_destroy(s_editor);
        s_editor = NULL;
    }
    s_workspace = s_table = s_cell_ta = s_cell_ref = NULL;
    free(s_doc_buf); s_doc_buf = NULL;
    s_doc_cap = 0;
    s_doc_truncated = false;
    s_stream_open_pending = false;
    free(s_cells);   s_cells = NULL;
    s_mode = MD_MODE_TABLE;
    s_rows = 5;
    s_cols = 4;
    s_sel_r = 0;
    s_sel_c = 0;
    s_is_new_file   = true;
    s_doc_dirty     = false;
    s_cursor_at_end = false;
    s_updating_cell_bar = false;
    strcpy(s_cur_dir, G3K_DIR_NOTES);
    s_cur_fname[0] = '\0';
    s_cur_path[0]  = '\0';
}
