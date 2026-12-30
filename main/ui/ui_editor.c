#include "ui/ui_editor.h"
#include "ui/ui_shell.h"
#include "core/fonts.h"
#include "core/ime.h"
#include "core/theme.h"
#include "core/sys_state.h"
#include "hal/hal_input.h"
#include "hal/hal_audio.h"

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <ctype.h>
#include "esp_heap_caps.h"

#define MAX_VIS_ROWS   36
#define GUTTER_W       52
#define PAD_X          12
#define PAD_Y           8
#define IO_CHUNK_SZ    16384

/* Persistent in-RAM clipboard shared across editor sessions */
static char *s_clipboard = NULL;

typedef struct {
    char  *buf;
    size_t len;
    size_t cap;
} ed_line_t;

struct ui_editor {
    lv_obj_t *root;
    lv_obj_t *gutter_div;
    lv_obj_t *text_pane;
    lv_obj_t *num_lbl[MAX_VIS_ROWS];
    lv_obj_t *deco[MAX_VIS_ROWS];
    lv_obj_t *sel_bg[MAX_VIS_ROWS];
    lv_obj_t *row_lbl[MAX_VIS_ROWS];
    lv_obj_t *cursor;

    const lv_font_t *font;
    const lv_font_t *gutter_font;
    const lv_font_t *f_mono_sm;
    const lv_font_t *f_ui_md;
    const lv_font_t *f_ui_bold_sm;
    const lv_font_t *f_ui_bold_md;
    const lv_font_t *f_ui_lg;
    g3k_editor_fonts_t zoom_fonts;
    bool               has_zoom_fonts;
    int                zoom_delta;

    int32_t row_h;
    int32_t vis_rows;
    int32_t gutter_w;
    int     gutter_digits;
    int32_t text_x;
    int32_t text_w;
    int32_t scroll_x;

    ed_line_t *lines;
    size_t     line_cnt;
    size_t     line_cap;

    size_t top_line;
    size_t cur_line;
    size_t cur_byte;
    int32_t want_x;
    bool    dirty;
    bool    focused;
    bool    md_render;

    /* Selection anchor */
    bool   sel_active;
    size_t sel_line;
    size_t sel_byte;

    /* Track last IME-committed phrase so Alt+Backspace can delete the whole Chinese word */
    size_t last_ime_line;
    size_t last_ime_end;
    size_t last_ime_bytes;

    /* Touch drag state for crisp discrete line scrolling */
    bool    dragging;
    int32_t drag_start_y;
    int32_t drag_last_y;

    ui_editor_status_cb_t status_cb;
    void                 *status_ctx;
};

/* ---------- UTF-8 Helpers ---------- */
static size_t utf8_char_len(unsigned char c)
{
    if (c < 0x80) return 1;
    if ((c & 0xE0) == 0xC0) return 2;
    if ((c & 0xF0) == 0xE0) return 3;
    if ((c & 0xF8) == 0xF0) return 4;
    return 1;
}

static size_t utf8_prev(const char *s, size_t pos)
{
    if (pos == 0) return 0;
    pos--;
    while (pos > 0 && (((unsigned char)s[pos]) & 0xC0) == 0x80) pos--;
    return pos;
}

static size_t utf8_next(const char *s, size_t len, size_t pos)
{
    if (pos >= len) return len;
    size_t step = utf8_char_len((unsigned char)s[pos]);
    return (pos + step <= len) ? (pos + step) : len;
}

static size_t utf8_col_count(const char *s, size_t byte_pos)
{
    size_t col = 0, i = 0;
    while (i < byte_pos && s[i]) {
        i = utf8_next(s, byte_pos, i);
        col++;
    }
    return col;
}

/* ---------- Line Buffer Helpers ---------- */
static bool line_reserve(ed_line_t *ln, size_t need)
{
    if (need + 1 <= ln->cap) return true;
    size_t ncap = ln->cap ? ln->cap * 2 : 64;
    while (ncap < need + 1) {
        if (ncap > ((size_t)-1) / 2) { ncap = need + 1; break; }
        ncap *= 2;
    }
    char *nb = heap_caps_realloc(ln->buf, ncap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!nb) nb = realloc(ln->buf, ncap);
    if (!nb) return false;
    ln->buf = nb;
    ln->cap = ncap;
    return true;
}

static bool line_set(ed_line_t *ln, const char *s, size_t len)
{
    if (!line_reserve(ln, len)) return false;
    if (len > 0) memcpy(ln->buf, s, len);
    ln->buf[len] = '\0';
    ln->len = len;
    return true;
}

static bool line_append(ed_line_t *ln, const char *s, size_t len)
{
    if (len == 0) return true;
    if (!line_reserve(ln, ln->len + len)) return false;
    memcpy(ln->buf + ln->len, s, len);
    ln->len += len;
    ln->buf[ln->len] = '\0';
    return true;
}

static bool lines_vec_ensure_cap(ed_line_t **vec, size_t *cap, size_t need)
{
    if (need <= *cap) return true;
    size_t ncap = *cap ? *cap * 2 : 64;
    while (ncap < need) {
        if (ncap > ((size_t)-1) / 2) { ncap = need; break; }
        ncap *= 2;
    }
    ed_line_t *nl = heap_caps_realloc(*vec, ncap * sizeof(ed_line_t),
                                      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!nl) nl = realloc(*vec, ncap * sizeof(ed_line_t));
    if (!nl) return false;
    memset(nl + *cap, 0, (ncap - *cap) * sizeof(ed_line_t));
    *vec = nl;
    *cap = ncap;
    return true;
}

static bool lines_ensure_cap(ui_editor_t *ed, size_t need)
{
    return lines_vec_ensure_cap(&ed->lines, &ed->line_cap, need);
}

static void free_line_vec(ed_line_t *vec, size_t cnt)
{
    if (!vec) return;
    for (size_t i = 0; i < cnt; i++) {
        free(vec[i].buf);
    }
    free(vec);
}

static void free_all_lines(ui_editor_t *ed)
{
    if (!ed->lines) return;
    free_line_vec(ed->lines, ed->line_cnt);
    ed->lines = NULL;
    ed->line_cnt = 0;
    ed->line_cap = 0;
}

/* ---------- Single-Line Pixel Measurement (O(line_len), public LVGL 9 API) ---------- */
static uint32_t utf8_decode(const char *s, size_t len, size_t *pos)
{
    unsigned char c = (unsigned char)s[*pos];
    if (c < 0x80) { (*pos)++; return c; }
    if ((c & 0xE0) == 0xC0 && *pos + 1 < len) {
        uint32_t cp = ((uint32_t)(c & 0x1F) << 6) | ((unsigned char)s[*pos + 1] & 0x3F);
        *pos += 2;
        return cp;
    }
    if ((c & 0xF0) == 0xE0 && *pos + 2 < len) {
        uint32_t cp = ((uint32_t)(c & 0x0F) << 12) |
                      (((uint32_t)((unsigned char)s[*pos + 1] & 0x3F)) << 6) |
                      ((unsigned char)s[*pos + 2] & 0x3F);
        *pos += 3;
        return cp;
    }
    if ((c & 0xF8) == 0xF0 && *pos + 3 < len) {
        uint32_t cp = ((uint32_t)(c & 0x07) << 18) |
                      (((uint32_t)((unsigned char)s[*pos + 1] & 0x3F)) << 12) |
                      (((uint32_t)((unsigned char)s[*pos + 2] & 0x3F)) << 6) |
                      ((unsigned char)s[*pos + 3] & 0x3F);
        *pos += 4;
        return cp;
    }
    (*pos)++;
    return c;
}

static int32_t measure_prefix_px(const ui_editor_t *ed, const ed_line_t *ln, size_t byte_pos)
{
    if (!ln->buf || byte_pos == 0) return 0;
    if (byte_pos > ln->len) byte_pos = ln->len;
    int32_t w = 0;
    size_t i = 0;
    while (i < byte_pos) {
        uint32_t cp = utf8_decode(ln->buf, byte_pos, &i);
        uint32_t nxt = 0;
        if (i < byte_pos) {
            size_t peek = i;
            nxt = utf8_decode(ln->buf, byte_pos, &peek);
        }
        w += lv_font_get_glyph_width(ed->font, cp, nxt);
    }
    return w;
}

static size_t byte_for_px(const ui_editor_t *ed, const ed_line_t *ln, int32_t target_px)
{
    if (!ln->buf || ln->len == 0 || target_px <= 0) return 0;
    size_t pos = 0;
    int32_t prev_w = 0;
    while (pos < ln->len) {
        size_t nxt = utf8_next(ln->buf, ln->len, pos);
        int32_t w = measure_prefix_px(ed, ln, nxt);
        if (w >= target_px) {
            return (target_px - prev_w <= w - target_px) ? pos : nxt;
        }
        prev_w = w;
        pos = nxt;
    }
    return ln->len;
}

/* ---------- Dirty Rendering ---------- */
static void notify_status(ui_editor_t *ed)
{
    if (!ed->status_cb || ed->cur_line >= ed->line_cnt) return;
    size_t col = utf8_col_count(ed->lines[ed->cur_line].buf ? ed->lines[ed->cur_line].buf : "", ed->cur_byte);
    ed->status_cb(ed->cur_line + 1, col + 1, ed->dirty, ed->status_ctx);
}

/* ---------- Selection Helpers ---------- */
static bool get_sel_range(const ui_editor_t *ed,
                          size_t *s_line, size_t *s_byte,
                          size_t *e_line, size_t *e_byte)
{
    if (!ed->sel_active) return false;
    if (ed->sel_line == ed->cur_line && ed->sel_byte == ed->cur_byte) return false;
    if (ed->sel_line < ed->cur_line ||
        (ed->sel_line == ed->cur_line && ed->sel_byte < ed->cur_byte)) {
        *s_line = ed->sel_line; *s_byte = ed->sel_byte;
        *e_line = ed->cur_line; *e_byte = ed->cur_byte;
    } else {
        *s_line = ed->cur_line; *s_byte = ed->cur_byte;
        *e_line = ed->sel_line; *e_byte = ed->sel_byte;
    }
    return true;
}

static void update_sel_highlight_row(ui_editor_t *ed, int32_t slot)
{
    if (slot < 0 || slot >= ed->vis_rows || !ed->sel_bg[slot]) return;
    size_t sl, sb, el, eb;
    size_t li = ed->top_line + (size_t)slot;
    if (!get_sel_range(ed, &sl, &sb, &el, &eb) || li < sl || li > el || li >= ed->line_cnt) {
        lv_obj_add_flag(ed->sel_bg[slot], LV_OBJ_FLAG_HIDDEN);
        return;
    }

    const ed_line_t *ln = &ed->lines[li];
    size_t b0 = (li == sl) ? sb : 0;
    size_t b1 = (li == el) ? eb : ln->len;
    int32_t x0 = measure_prefix_px(ed, ln, b0);
    int32_t x1 = measure_prefix_px(ed, ln, b1);
    if (li < el) x1 += 10; /* Visual newline selection tail */
    if (x1 < x0 + 4) x1 = x0 + 4;

    int32_t xoff = (li == ed->cur_line) ? -ed->scroll_x : 0;
    lv_color_t scol = (g3k_theme_get() == G3K_THEME_AQUA) ? G3K_COL_FOCUS_MUTED : lv_color_hex(0x3A3A3A);
    lv_obj_set_style_bg_color(ed->sel_bg[slot], scol, 0);
    lv_obj_set_pos(ed->sel_bg[slot], PAD_X + xoff + x0, PAD_Y + slot * ed->row_h);
    lv_obj_set_size(ed->sel_bg[slot], x1 - x0, ed->row_h - 2);
    lv_obj_remove_flag(ed->sel_bg[slot], LV_OBJ_FLAG_HIDDEN);
}

/* ---------- GitHub-Style Per-Line Markdown Renderer ---------- */
static bool is_fence_line(const char *s)
{
    if (!s) return false;
    while (*s == ' ' || *s == '\t') s++;
    return (s[0] == '`' && s[1] == '`' && s[2] == '`') ||
           (s[0] == '~' && s[1] == '~' && s[2] == '~');
}

static bool is_line_in_code_fence(const ui_editor_t *ed, size_t line_idx)
{
    bool in_code = false;
    for (size_t i = 0; i < line_idx && i < ed->line_cnt; i++) {
        if (is_fence_line(ed->lines[i].buf)) in_code = !in_code;
    }
    return in_code;
}

static bool is_hr_line(const char *s)
{
    while (*s == ' ' || *s == '\t') s++;
    char ch = *s;
    if (ch != '-' && ch != '*' && ch != '_') return false;
    int cnt = 0;
    for (; *s; s++) {
        if (*s == ch) cnt++;
        else if (*s != ' ' && *s != '\t') return false;
    }
    return cnt >= 3;
}

static void strip_inline_md(const char *src, char *dst, size_t dst_sz)
{
    if (!dst || dst_sz == 0) return;
    if (!src) { dst[0] = '\0'; return; }
    size_t o = 0;
    const char *p = src;
    while (*p && o + 1 < dst_sz) {
        /* Image ![alt](url) -> [alt] */
        if (p[0] == '!' && p[1] == '[') {
            const char *rb = strchr(p + 2, ']');
            if (rb && rb[1] == '(') {
                const char *rp = strchr(rb + 2, ')');
                if (rp) {
                    const char *a = p + 2;
                    if (o + 1 < dst_sz) dst[o++] = '[';
                    while (a < rb && o + 1 < dst_sz) dst[o++] = *a++;
                    if (o + 1 < dst_sz) dst[o++] = ']';
                    p = rp + 1;
                    continue;
                }
            }
        }
        /* Link [text](url) -> text */
        if (p[0] == '[') {
            const char *rb = strchr(p + 1, ']');
            if (rb && rb[1] == '(') {
                const char *rp = strchr(rb + 2, ')');
                if (rp) {
                    const char *a = p + 1;
                    while (a < rb && o + 1 < dst_sz) dst[o++] = *a++;
                    p = rp + 1;
                    continue;
                }
            }
        }
        /* Inline code `code` */
        if (p[0] == '`') {
            const char *end = strchr(p + 1, '`');
            if (end && end > p + 1) {
                const char *a = p + 1;
                while (a < end && o + 1 < dst_sz) dst[o++] = *a++;
                p = end + 1;
                continue;
            }
        }
        /* Bold **text** or __text__, Strikethrough ~~text~~ */
        if ((p[0] == '*' && p[1] == '*') || (p[0] == '_' && p[1] == '_') || (p[0] == '~' && p[1] == '~')) {
            char m = p[0];
            const char *end = p + 2;
            while (*end && !(end[0] == m && end[1] == m)) end++;
            if (end[0] == m && end[1] == m && end > p + 2) {
                const char *a = p + 2;
                while (a < end && o + 1 < dst_sz) dst[o++] = *a++;
                p = end + 2;
                continue;
            }
        }
        /* Italic *text* */
        if (p[0] == '*' && p[1] && p[1] != ' ' && p[1] != '*') {
            const char *end = strchr(p + 1, '*');
            if (end && end > p + 1 && end[-1] != ' ') {
                const char *a = p + 1;
                while (a < end && o + 1 < dst_sz) dst[o++] = *a++;
                p = end + 1;
                continue;
            }
        }
        dst[o++] = *p++;
    }
    dst[o] = '\0';
}

static void render_row(ui_editor_t *ed, int32_t slot, const bool *fence_state)
{
    if (slot < 0 || slot >= ed->vis_rows) return;
    size_t li = ed->top_line + (size_t)slot;
    int32_t y = PAD_Y + slot * ed->row_h;

    if (ed->deco[slot]) lv_obj_add_flag(ed->deco[slot], LV_OBJ_FLAG_HIDDEN);

    if (li >= ed->line_cnt) {
        lv_label_set_text(ed->num_lbl[slot], "");
        lv_label_set_text(ed->row_lbl[slot], "");
        update_sel_highlight_row(ed, slot);
        return;
    }

    char nbuf[12];
    snprintf(nbuf, sizeof(nbuf), "%u", (unsigned)(li + 1));
    lv_label_set_text(ed->num_lbl[slot], nbuf);
    lv_obj_set_style_text_color(ed->num_lbl[slot],
        (li == ed->cur_line) ? G3K_COL_TEXT : G3K_COL_TEXT_DIM, 0);

    const char *raw = ed->lines[li].buf ? ed->lines[li].buf : "";

    size_t sl, sb, el, eb;
    bool has_sel_here = get_sel_range(ed, &sl, &sb, &el, &eb) && (li >= sl && li <= el);
    bool is_editing_row = (li == ed->cur_line && ed->focused);
    bool do_render = ed->md_render && !is_editing_row && !has_sel_here;

    /* Leave Markdown tables untouched as requested */
    const char *trim = raw;
    while (*trim == ' ' || *trim == '\t') trim++;
    if (trim[0] == '|') do_render = false;

    if (!do_render) {
        lv_obj_set_style_text_font(ed->row_lbl[slot], ed->font, 0);
        lv_obj_set_style_text_color(ed->row_lbl[slot], G3K_COL_TERM_FG, 0);
        lv_label_set_text(ed->row_lbl[slot], raw);
        int32_t xoff = (li == ed->cur_line) ? -ed->scroll_x : 0;
        lv_obj_set_pos(ed->row_lbl[slot], PAD_X + xoff, y);
        update_sel_highlight_row(ed, slot);
        return;
    }

    bool aqua = (g3k_theme_get() == G3K_THEME_AQUA);
    bool fence = is_fence_line(raw);
    bool in_code = fence_state ? *fence_state : is_line_in_code_fence(ed, li);

    /* 1. Fenced code block delimiter or body */
    if (fence || in_code) {
        if (ed->deco[slot]) {
            lv_obj_set_style_bg_color(ed->deco[slot],
                aqua ? G3K_COL_SURFACE_ALT : lv_color_hex(0x0E0E0E), 0);
            lv_obj_set_pos(ed->deco[slot], PAD_X - 4, y);
            lv_obj_set_size(ed->deco[slot], ed->text_w + 8, ed->row_h);
            lv_obj_remove_flag(ed->deco[slot], LV_OBJ_FLAG_HIDDEN);
        }
        lv_obj_set_style_text_font(ed->row_lbl[slot], ed->f_mono_sm, 0);
        if (fence) {
            const char *lang = trim + 3;
            while (*lang == ' ') lang++;
            lv_obj_set_style_text_color(ed->row_lbl[slot], G3K_COL_TEXT_DIM, 0);
            lv_label_set_text(ed->row_lbl[slot], lang[0] ? lang : "");
        } else {
            lv_obj_set_style_text_color(ed->row_lbl[slot], G3K_COL_TEXT, 0);
            lv_label_set_text(ed->row_lbl[slot], raw);
        }
        lv_obj_set_pos(ed->row_lbl[slot], PAD_X + 6, y + 2);
        update_sel_highlight_row(ed, slot);
        return;
    }

    /* 2. Horizontal Rule (--- / *** / ___) */
    if (is_hr_line(raw)) {
        lv_label_set_text(ed->row_lbl[slot], "");
        if (ed->deco[slot]) {
            lv_obj_set_style_bg_color(ed->deco[slot], G3K_COL_BORDER_STRONG, 0);
            lv_obj_set_pos(ed->deco[slot], PAD_X, y + ed->row_h / 2);
            lv_obj_set_size(ed->deco[slot], ed->text_w, 2);
            lv_obj_remove_flag(ed->deco[slot], LV_OBJ_FLAG_HIDDEN);
        }
        update_sel_highlight_row(ed, slot);
        return;
    }

    /* 3. GitHub Headings (# .. ######) */
    if (trim[0] == '#') {
        int lvl = 0;
        while (trim[lvl] == '#' && lvl < 6) lvl++;
        if (trim[lvl] == ' ' || trim[lvl] == '\t') {
            const char *htxt = trim + lvl + 1;
            while (*htxt == ' ' || *htxt == '\t') htxt++;
            char clean[256];
            strip_inline_md(htxt, clean, sizeof(clean));

            const lv_font_t *hf = (lvl == 1) ? ed->f_ui_lg :
                                  (lvl == 2) ? ed->f_ui_bold_md : ed->f_ui_bold_sm;
            lv_color_t hc;
            if (aqua) {
                hc = (lvl <= 3) ? G3K_COL_TEXT : G3K_COL_TEXT_MUTED;
            } else {
                hc = (lvl == 1) ? lv_color_hex(0xDCDCDC) :
                     (lvl == 2) ? lv_color_hex(0xCFCFCF) :
                     (lvl == 3) ? lv_color_hex(0xC2C2C2) : G3K_COL_TEXT_MUTED;
            }
            lv_obj_set_style_text_font(ed->row_lbl[slot], hf, 0);
            lv_obj_set_style_text_color(ed->row_lbl[slot], hc, 0);
            lv_label_set_text(ed->row_lbl[slot], clean);
            int32_t y_adj = (lvl == 1) ? (y - 1) : (y + 1);
            lv_obj_set_pos(ed->row_lbl[slot], PAD_X, y_adj);

            /* GitHub H1 & H2 thin bottom divider */
            if (lvl <= 2 && ed->deco[slot]) {
                lv_obj_set_style_bg_color(ed->deco[slot],
                    (lvl == 1) ? G3K_COL_BORDER_STRONG : G3K_COL_BORDER, 0);
                lv_obj_set_pos(ed->deco[slot], PAD_X, y + ed->row_h - 2);
                lv_obj_set_size(ed->deco[slot], ed->text_w, 1);
                lv_obj_remove_flag(ed->deco[slot], LV_OBJ_FLAG_HIDDEN);
            }
            update_sel_highlight_row(ed, slot);
            return;
        }
    }

    /* 4. GitHub Blockquote (> ...) */
    if (trim[0] == '>' && (trim[1] == ' ' || trim[1] == '\t' || trim[1] == '\0' || trim[1] == '>')) {
        const char *q = trim;
        while (*q == '>') {
            q++;
            if (*q == ' ') q++;
        }
        char clean[256];
        strip_inline_md(q, clean, sizeof(clean));
        if (ed->deco[slot]) {
            lv_obj_set_style_bg_color(ed->deco[slot], G3K_COL_BORDER_STRONG, 0);
            lv_obj_set_pos(ed->deco[slot], PAD_X, y + 2);
            lv_obj_set_size(ed->deco[slot], 3, ed->row_h - 4);
            lv_obj_remove_flag(ed->deco[slot], LV_OBJ_FLAG_HIDDEN);
        }
        lv_obj_set_style_text_font(ed->row_lbl[slot], ed->f_ui_md, 0);
        lv_obj_set_style_text_color(ed->row_lbl[slot], G3K_COL_TEXT_MUTED, 0);
        lv_label_set_text(ed->row_lbl[slot], clean);
        lv_obj_set_pos(ed->row_lbl[slot], PAD_X + 14, y);
        update_sel_highlight_row(ed, slot);
        return;
    }

    /* 5. GitHub Task Lists (- [ ] / - [x]) & Unordered Lists (- / * / +) */
    int indent = (int)(trim - raw);
    if ((trim[0] == '-' || trim[0] == '*' || trim[0] == '+') && trim[1] == ' ') {
        const char *body = trim + 2;
        char clean[256];
        char out[280];
        bool is_done_task = false;
        if (body[0] == '[' && (body[1] == ' ' || body[1] == 'x' || body[1] == 'X') &&
            body[2] == ']' && body[3] == ' ') {
            is_done_task = (body[1] == 'x' || body[1] == 'X');
            strip_inline_md(body + 4, clean, sizeof(clean));
            snprintf(out, sizeof(out), "%s %s", is_done_task ? "[x]" : "[ ]", clean);
        } else {
            strip_inline_md(body, clean, sizeof(clean));
            snprintf(out, sizeof(out), "\xE2\x80\xA2  %s", clean);
        }
        lv_obj_set_style_text_font(ed->row_lbl[slot], ed->f_ui_md, 0);
        lv_obj_set_style_text_color(ed->row_lbl[slot],
            is_done_task ? G3K_COL_TEXT_MUTED : G3K_COL_TERM_FG, 0);
        lv_label_set_text(ed->row_lbl[slot], out);
        lv_obj_set_pos(ed->row_lbl[slot], PAD_X + 8 + indent * 8, y);
        update_sel_highlight_row(ed, slot);
        return;
    }

    /* 6. Normal Prose / Ordered List: clean inline Markdown in Inter + CJK */
    char clean[280];
    strip_inline_md(raw, clean, sizeof(clean));
    lv_obj_set_style_text_font(ed->row_lbl[slot], ed->f_ui_md, 0);
    lv_obj_set_style_text_color(ed->row_lbl[slot], G3K_COL_TERM_FG, 0);
    lv_label_set_text(ed->row_lbl[slot], clean);
    lv_obj_set_pos(ed->row_lbl[slot], PAD_X, y);
    update_sel_highlight_row(ed, slot);
}

static void update_cursor_pos(ui_editor_t *ed)
{
    if (!ed->cursor || ed->cur_line >= ed->line_cnt) return;
    if (ed->cur_line < ed->top_line || ed->cur_line >= ed->top_line + (size_t)ed->vis_rows) {
        lv_obj_add_flag(ed->cursor, LV_OBJ_FLAG_HIDDEN);
        return;
    }

    int32_t cx_px = measure_prefix_px(ed, &ed->lines[ed->cur_line], ed->cur_byte);
    int32_t old_sx = ed->scroll_x;
    if (cx_px - ed->scroll_x > ed->text_w - 16) {
        ed->scroll_x = cx_px - ed->text_w + 48;
    } else if (cx_px < ed->scroll_x) {
        ed->scroll_x = (cx_px > 48) ? (cx_px - 48) : 0;
    }
    if (ed->scroll_x < 0) ed->scroll_x = 0;

    int32_t slot = (int32_t)(ed->cur_line - ed->top_line);
    if (ed->scroll_x != old_sx) {
        lv_obj_set_pos(ed->row_lbl[slot], PAD_X - ed->scroll_x, PAD_Y + slot * ed->row_h);
        update_sel_highlight_row(ed, slot);
    }

    lv_obj_set_pos(ed->cursor, PAD_X + (cx_px - ed->scroll_x), PAD_Y + slot * ed->row_h + 1);
    lv_obj_set_style_bg_color(ed->cursor, ed->focused ? G3K_COL_FOCUS_BG : G3K_COL_BORDER_STRONG, 0);
    lv_obj_remove_flag(ed->cursor, LV_OBJ_FLAG_HIDDEN);
    notify_status(ed);
}

static bool ensure_cursor_visible(ui_editor_t *ed)
{
    size_t old_top = ed->top_line;
    if (ed->cur_line < ed->top_line) {
        ed->top_line = ed->cur_line;
    } else if (ed->cur_line >= ed->top_line + (size_t)ed->vis_rows) {
        ed->top_line = ed->cur_line - (size_t)ed->vis_rows + 1;
    }
    return ed->top_line != old_top;
}

static void sync_gutter_width(ui_editor_t *ed, bool force);

static void update_single_row(ui_editor_t *ed, int32_t slot)
{
    render_row(ed, slot, NULL);
}

static void refresh_from_slot(ui_editor_t *ed, int32_t start_slot)
{
    sync_gutter_width(ed, false);
    if (start_slot < 0) start_slot = 0;
    /* Scan the prefix once. Even a selected or actively edited row can
     * contain a delimiter that affects the rendering of subsequent rows. */
    size_t line = ed->top_line + (size_t)start_slot;
    bool in_code = ed->md_render && is_line_in_code_fence(ed, line);
    for (int32_t s = start_slot; s < ed->vis_rows; s++, line++) {
        render_row(ed, s, &in_code);
        if (ed->md_render && line < ed->line_cnt && is_fence_line(ed->lines[line].buf)) {
            in_code = !in_code;
        }
    }
    update_cursor_pos(ed);
}

void ui_editor_refresh_all(ui_editor_t *ed)
{
    if (ed) refresh_from_slot(ed, 0);
}

/* ---------- Editing Operations ---------- */
static bool insert_newline(ui_editor_t *ed)
{
    if (!ed->lines || ed->cur_line >= ed->line_cnt) return false;
    ed_line_t *cur = &ed->lines[ed->cur_line];
    size_t tail_len = cur->len - ed->cur_byte;

    /* Allocate new line buffer & grow line table BEFORE mutating current line */
    ed_line_t tmp_nxt = {0};
    if (!line_set(&tmp_nxt, cur->buf + ed->cur_byte, tail_len)) {
        free(tmp_nxt.buf);
        ui_shell_toast("Out of memory");
        return false;
    }
    if (!lines_ensure_cap(ed, ed->line_cnt + 1)) {
        free(tmp_nxt.buf);
        ui_shell_toast("Out of memory");
        return false;
    }

    cur = &ed->lines[ed->cur_line];
    memmove(&ed->lines[ed->cur_line + 2], &ed->lines[ed->cur_line + 1],
            (ed->line_cnt - ed->cur_line - 1) * sizeof(ed_line_t));
    ed->line_cnt++;
    ed->lines[ed->cur_line + 1] = tmp_nxt;

    cur->buf[ed->cur_byte] = '\0';
    cur->len = ed->cur_byte;

    ed->cur_line++;
    ed->cur_byte = 0;
    ed->scroll_x = 0;
    ed->want_x = 0;
    ed->dirty = true;
    return true;
}

typedef enum {
    SEL_DEL_NONE = 0,
    SEL_DEL_DONE = 1,
    SEL_DEL_OOM  = 2,
} sel_del_res_t;

static sel_del_res_t delete_selection(ui_editor_t *ed)
{
    size_t sl, sb, el, eb;
    if (!get_sel_range(ed, &sl, &sb, &el, &eb)) {
        ed->sel_active = false;
        return SEL_DEL_NONE;
    }

    ed_line_t *first = &ed->lines[sl];
    ed_line_t *last  = &ed->lines[el];
    if (sl == el) {
        memmove(first->buf + sb, first->buf + eb, first->len - eb + 1);
        first->len -= (eb - sb);
    } else {
        size_t tail_len = last->len - eb;
        if (!line_reserve(first, sb + tail_len)) {
            ui_shell_toast("Out of memory");
            return SEL_DEL_OOM;
        }
        if (tail_len > 0) memcpy(first->buf + sb, last->buf + eb, tail_len);
        first->buf[sb + tail_len] = '\0';
        first->len = sb + tail_len;
        for (size_t i = sl + 1; i <= el; i++) {
            free(ed->lines[i].buf);
        }
        size_t del_cnt = el - sl;
        memmove(&ed->lines[sl + 1], &ed->lines[el + 1],
                (ed->line_cnt - el - 1) * sizeof(ed_line_t));
        ed->line_cnt -= del_cnt;
    }

    ed->cur_line   = sl;
    ed->cur_byte   = sb;
    ed->sel_active = false;
    ed->scroll_x   = 0;
    ed->dirty      = true;
    ed->last_ime_bytes = 0;
    ed->want_x = measure_prefix_px(ed, &ed->lines[ed->cur_line], ed->cur_byte);
    ensure_cursor_visible(ed);
    return SEL_DEL_DONE;
}

static bool clipboard_set(const char *txt, size_t len)
{
    char *nb = heap_caps_realloc(s_clipboard, len + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!nb) nb = realloc(s_clipboard, len + 1);
    if (!nb) return false;
    s_clipboard = nb;
    if (len > 0) memcpy(s_clipboard, txt, len);
    s_clipboard[len] = '\0';
    return true;
}

static void copy_selection_or_line(ui_editor_t *ed, bool cut)
{
    size_t sl, sb, el, eb;
    bool has_sel = get_sel_range(ed, &sl, &sb, &el, &eb);

    if (!has_sel) {
        /* Copy current line */
        const ed_line_t *ln = &ed->lines[ed->cur_line];
        if (!clipboard_set(ln->buf ? ln->buf : "", ln->len)) {
            ui_shell_toast("Out of memory");
            return;
        }
        if (cut) {
            if (ed->line_cnt > 1) {
                free(ed->lines[ed->cur_line].buf);
                memmove(&ed->lines[ed->cur_line], &ed->lines[ed->cur_line + 1],
                        (ed->line_cnt - ed->cur_line - 1) * sizeof(ed_line_t));
                ed->line_cnt--;
                if (ed->cur_line >= ed->line_cnt) ed->cur_line = ed->line_cnt - 1;
            } else {
                if (!line_set(&ed->lines[0], "", 0)) {
                    ui_shell_toast("Out of memory");
                    return;
                }
            }
            ed->cur_byte = 0;
            ed->scroll_x = 0;
            ed->want_x   = 0;
            ed->dirty    = true;
            ensure_cursor_visible(ed);
            ui_editor_refresh_all(ed);
            ui_shell_toast("Cut line");
        } else {
            ui_shell_toast("Copied line");
        }
        return;
    }

    /* Calculate exact UTF-8 byte length across selected lines (no artificial 32 KB cap) */
    size_t total = 0;
    if (sl == el) {
        total = eb - sb;
    } else {
        total += (ed->lines[sl].len - sb) + 1;
        for (size_t i = sl + 1; i < el; i++) total += ed->lines[i].len + 1;
        total += eb;
    }

    char *buf = heap_caps_malloc(total + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) buf = malloc(total + 1);
    if (!buf) {
        ui_shell_toast("Out of memory");
        return;
    }
    size_t pos = 0;
    if (sl == el) {
        size_t n = eb - sb;
        memcpy(buf, ed->lines[sl].buf + sb, n);
        pos = n;
    } else {
        size_t n = ed->lines[sl].len - sb;
        memcpy(buf + pos, ed->lines[sl].buf + sb, n); pos += n;
        buf[pos++] = '\n';
        for (size_t i = sl + 1; i < el; i++) {
            n = ed->lines[i].len;
            memcpy(buf + pos, ed->lines[i].buf, n); pos += n;
            buf[pos++] = '\n';
        }
        n = eb;
        memcpy(buf + pos, ed->lines[el].buf, n); pos += n;
    }
    buf[pos] = '\0';
    bool copied = clipboard_set(buf, pos);
    free(buf);
    if (!copied) {
        ui_shell_toast("Out of memory");
        return;
    }

    if (cut) {
        if (delete_selection(ed) == SEL_DEL_OOM) return;
        ui_editor_refresh_all(ed);
        ui_shell_toast("Cut");
    } else {
        ui_shell_toast("Copied");
    }
}

void ui_editor_insert_utf8(ui_editor_t *ed, const char *utf8)
{
    if (!ed || !ed->lines || ed->line_cnt == 0 || !utf8 || !utf8[0]) return;

    size_t sl, sb, el, eb;
    bool had_sel = get_sel_range(ed, &sl, &sb, &el, &eb);
    if (!had_sel) {
        ed->sel_active = false;
        sl = el = ed->cur_line;
        sb = eb = ed->cur_byte;
    }

    size_t nl_cnt = 0;
    for (const char *p = utf8; *p; p++) {
        if (*p == '\n') nl_cnt++;
    }

    if (nl_cnt == 0) {
        /* Single-line atomic replace: pre-reserve target line BEFORE mutating or deleting selection */
        size_t ulen = strlen(utf8);
        if (ulen > 0 && utf8[ulen - 1] == '\r') ulen--;
        ed_line_t *first = &ed->lines[sl];
        ed_line_t *last  = &ed->lines[el];
        size_t tail_len = last->len - eb;
        if (!line_reserve(first, sb + ulen + tail_len)) {
            ui_shell_toast("Out of memory");
            return;
        }
        /* All remaining operations are infallible */
        if (sl == el) {
            memmove(first->buf + sb + ulen, first->buf + eb, tail_len + 1);
            if (ulen > 0) memcpy(first->buf + sb, utf8, ulen);
            first->len = sb + ulen + tail_len;
        } else {
            if (ulen > 0) memcpy(first->buf + sb, utf8, ulen);
            if (tail_len > 0) memcpy(first->buf + sb + ulen, last->buf + eb, tail_len);
            first->buf[sb + ulen + tail_len] = '\0';
            first->len = sb + ulen + tail_len;
            for (size_t i = sl + 1; i <= el; i++) {
                free(ed->lines[i].buf);
            }
            size_t del_cnt = el - sl;
            memmove(&ed->lines[sl + 1], &ed->lines[el + 1],
                    (ed->line_cnt - el - 1) * sizeof(ed_line_t));
            ed->line_cnt -= del_cnt;
        }
        ed->cur_line       = sl;
        ed->cur_byte       = sb + ulen;
        ed->sel_active     = false;
        ed->dirty          = true;
        ed->last_ime_bytes = 0;
        if (had_sel) ed->scroll_x = 0;
        ed->want_x = measure_prefix_px(ed, &ed->lines[ed->cur_line], ed->cur_byte);
        bool fence_changed = ed->md_render && is_fence_line(ed->lines[ed->cur_line].buf);
        if (ensure_cursor_visible(ed) || had_sel || fence_changed) {
            ui_editor_refresh_all(ed);
        } else {
            update_single_row(ed, (int32_t)(ed->cur_line - ed->top_line));
            update_cursor_pos(ed);
        }
        return;
    }

    /* Multi-line atomic replace: pre-allocate every replacement line AND grow ed->lines
     * BEFORE touching or deleting the existing selection. */
    size_t old_span = el - sl + 1;
    size_t new_span = nl_cnt + 1;
    ed_line_t *rep = heap_caps_calloc(new_span, sizeof(ed_line_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!rep) rep = calloc(new_span, sizeof(ed_line_t));
    if (!rep) {
        ui_shell_toast("Out of memory");
        return;
    }

    bool ok = true;
    const ed_line_t *first = &ed->lines[sl];
    const ed_line_t *last  = &ed->lines[el];
    size_t tail_len = last->len - eb;
    size_t idx = 0;
    size_t last_seg_len = 0;
    const char *p = utf8;

    while (ok) {
        const char *nl = strchr(p, '\n');
        size_t seg = nl ? (size_t)(nl - p) : strlen(p);
        if (seg > 0 && p[seg - 1] == '\r') seg--;

        if (idx == 0) {
            if (!line_set(&rep[0], first->buf ? first->buf : "", sb) ||
                !line_append(&rep[0], p, seg)) {
                ok = false;
                break;
            }
        } else {
            if (!line_set(&rep[idx], p, seg)) {
                ok = false;
                break;
            }
        }
        if (!nl) {
            last_seg_len = seg;
            if (tail_len > 0 && !line_append(&rep[idx], last->buf + eb, tail_len)) {
                ok = false;
            }
            break;
        }
        idx++;
        p = nl + 1;
    }

    if (ok && new_span > old_span) {
        if (!lines_ensure_cap(ed, ed->line_cnt + (new_span - old_span))) {
            ok = false;
        }
    }

    if (!ok) {
        free_line_vec(rep, new_span);
        ui_shell_toast("Out of memory");
        return;
    }

    /* All allocations succeeded — commit replacement atomically */
    for (size_t i = sl; i <= el; i++) {
        free(ed->lines[i].buf);
    }
    if (new_span != old_span) {
        memmove(&ed->lines[sl + new_span], &ed->lines[el + 1],
                (ed->line_cnt - el - 1) * sizeof(ed_line_t));
        ed->line_cnt = ed->line_cnt - old_span + new_span;
    }
    memcpy(&ed->lines[sl], rep, new_span * sizeof(ed_line_t));
    free(rep);

    ed->cur_line       = sl + nl_cnt;
    ed->cur_byte       = last_seg_len;
    ed->sel_active     = false;
    ed->scroll_x       = 0;
    ed->dirty          = true;
    ed->last_ime_bytes = 0;
    ed->want_x = measure_prefix_px(ed, &ed->lines[ed->cur_line], ed->cur_byte);
    ensure_cursor_visible(ed);
    ui_editor_refresh_all(ed);
}

static bool is_cjk_punct(uint32_t cp)
{
    return (cp >= 0x3000 && cp <= 0x303F) || (cp >= 0xFF01 && cp <= 0xFF65) ||
           cp == 0x2014 || cp == 0x2018 || cp == 0x2019 ||
           cp == 0x201C || cp == 0x201D || cp == 0x2026 || cp == 0x00B7;
}

static int char_class_at(const char *s, size_t len, size_t pos)
{
    size_t p = pos;
    uint32_t cp = utf8_decode(s, len, &p);
    if (cp == ' ' || cp == '\t') return 0;                         /* whitespace */
    if (cp < 0x80) {
        return (isalnum((int)cp) || cp == '_') ? 1 : 2;            /* 1=ASCII word, 2=ASCII punct */
    }
    if (is_cjk_punct(cp)) return 3;                                /* CJK punct */
    return 4;                                                      /* CJK / UTF-8 word char */
}

static void do_backspace(ui_editor_t *ed);

static void do_delete_prev_word(ui_editor_t *ed)
{
    sel_del_res_t sr = delete_selection(ed);
    if (sr == SEL_DEL_OOM) return;
    if (sr == SEL_DEL_DONE) {
        ui_editor_refresh_all(ed);
        return;
    }
    ed_line_t *cur = &ed->lines[ed->cur_line];
    if (ed->cur_byte == 0) {
        /* Join with previous line */
        do_backspace(ed);
        return;
    }

    /* If cursor is immediately after an IME-committed multi-char Chinese word, delete that exact word */
    if (ed->last_ime_bytes > 0 && ed->cur_line == ed->last_ime_line &&
        ed->cur_byte == ed->last_ime_end && ed->last_ime_bytes <= ed->cur_byte) {
        size_t target = ed->cur_byte - ed->last_ime_bytes;
        ed->last_ime_bytes = 0;
        memmove(cur->buf + target, cur->buf + ed->cur_byte, cur->len - ed->cur_byte + 1);
        cur->len -= (ed->cur_byte - target);
        ed->cur_byte = target;
        ed->dirty = true;
        ed->want_x = measure_prefix_px(ed, cur, ed->cur_byte);
        update_single_row(ed, (int32_t)(ed->cur_line - ed->top_line));
        update_cursor_pos(ed);
        return;
    }

    size_t pos = ed->cur_byte;
    /* 1. Skip any trailing spaces/tabs before cursor */
    while (pos > 0) {
        size_t prev = utf8_prev(cur->buf, pos);
        if (char_class_at(cur->buf, cur->len, prev) != 0) break;
        pos = prev;
    }
    if (pos > 0) {
        size_t prev = utf8_prev(cur->buf, pos);
        int cls = char_class_at(cur->buf, cur->len, prev);
        pos = prev;
        if (cls == 1 || cls == 2) {
            /* Delete full ASCII word or ASCII punctuation run */
            while (pos > 0) {
                size_t p2 = utf8_prev(cur->buf, pos);
                if (char_class_at(cur->buf, cur->len, p2) != cls) break;
                pos = p2;
            }
        } else if (cls == 4) {
            /* For CJK text without spaces, delete up to 2 contiguous CJK chars (1 typical word) */
            if (pos > 0) {
                size_t p2 = utf8_prev(cur->buf, pos);
                if (char_class_at(cur->buf, cur->len, p2) == 4) {
                    pos = p2;
                }
            }
        }
    }

    ed->last_ime_bytes = 0;
    memmove(cur->buf + pos, cur->buf + ed->cur_byte, cur->len - ed->cur_byte + 1);
    cur->len -= (ed->cur_byte - pos);
    ed->cur_byte = pos;
    ed->dirty = true;
    ed->want_x = measure_prefix_px(ed, cur, ed->cur_byte);
    if (ensure_cursor_visible(ed)) {
        ui_editor_refresh_all(ed);
    } else {
        update_single_row(ed, (int32_t)(ed->cur_line - ed->top_line));
        update_cursor_pos(ed);
    }
}

static void do_backspace(ui_editor_t *ed)
{
    sel_del_res_t sr = delete_selection(ed);
    if (sr == SEL_DEL_OOM) return;
    if (sr == SEL_DEL_DONE) {
        ui_editor_refresh_all(ed);
        return;
    }
    ed->last_ime_bytes = 0;
    ed_line_t *cur = &ed->lines[ed->cur_line];
    if (ed->cur_byte > 0) {
        size_t prev = utf8_prev(cur->buf, ed->cur_byte);
        memmove(cur->buf + prev, cur->buf + ed->cur_byte, cur->len - ed->cur_byte + 1);
        cur->len -= (ed->cur_byte - prev);
        ed->cur_byte = prev;
        ed->dirty = true;
        ed->want_x = measure_prefix_px(ed, cur, ed->cur_byte);
        if (ensure_cursor_visible(ed)) {
            ui_editor_refresh_all(ed);
        } else {
            update_single_row(ed, (int32_t)(ed->cur_line - ed->top_line));
            update_cursor_pos(ed);
        }
        return;
    }
    if (ed->cur_line == 0) return;

    /* Join current line onto end of previous line */
    ed_line_t *prev_ln = &ed->lines[ed->cur_line - 1];
    size_t join_byte = prev_ln->len;
    if (cur->len > 0) {
        if (!line_reserve(prev_ln, prev_ln->len + cur->len)) {
            ui_shell_toast("Out of memory");
            return;
        }
        memcpy(prev_ln->buf + prev_ln->len, cur->buf, cur->len + 1);
        prev_ln->len += cur->len;
    }
    free(cur->buf);
    memmove(&ed->lines[ed->cur_line], &ed->lines[ed->cur_line + 1],
            (ed->line_cnt - ed->cur_line - 1) * sizeof(ed_line_t));
    ed->line_cnt--;
    ed->cur_line--;
    ed->cur_byte = join_byte;
    ed->scroll_x = 0;
    ed->dirty = true;
    ed->want_x = measure_prefix_px(ed, &ed->lines[ed->cur_line], ed->cur_byte);
    if (ensure_cursor_visible(ed)) {
        ui_editor_refresh_all(ed);
    } else {
        refresh_from_slot(ed, (int32_t)(ed->cur_line - ed->top_line));
    }
}

static void do_delete(ui_editor_t *ed)
{
    sel_del_res_t sr = delete_selection(ed);
    if (sr == SEL_DEL_OOM) return;
    if (sr == SEL_DEL_DONE) {
        ui_editor_refresh_all(ed);
        return;
    }
    ed->last_ime_bytes = 0;
    ed_line_t *cur = &ed->lines[ed->cur_line];
    if (ed->cur_byte < cur->len) {
        size_t nxt = utf8_next(cur->buf, cur->len, ed->cur_byte);
        memmove(cur->buf + ed->cur_byte, cur->buf + nxt, cur->len - nxt + 1);
        cur->len -= (nxt - ed->cur_byte);
        ed->dirty = true;
        update_single_row(ed, (int32_t)(ed->cur_line - ed->top_line));
        update_cursor_pos(ed);
        return;
    }
    if (ed->cur_line + 1 >= ed->line_cnt) return;

    ed_line_t *nxt_ln = &ed->lines[ed->cur_line + 1];
    if (nxt_ln->len > 0) {
        if (!line_reserve(cur, cur->len + nxt_ln->len)) {
            ui_shell_toast("Out of memory");
            return;
        }
        memcpy(cur->buf + cur->len, nxt_ln->buf, nxt_ln->len + 1);
        cur->len += nxt_ln->len;
    }
    free(nxt_ln->buf);
    memmove(&ed->lines[ed->cur_line + 1], &ed->lines[ed->cur_line + 2],
            (ed->line_cnt - ed->cur_line - 2) * sizeof(ed_line_t));
    ed->line_cnt--;
    ed->dirty = true;
    refresh_from_slot(ed, (int32_t)(ed->cur_line - ed->top_line));
}

static void begin_or_clear_sel(ui_editor_t *ed, bool shift, bool *need_full_redraw)
{
    if (shift) {
        if (!ed->sel_active) {
            ed->sel_active = true;
            ed->sel_line   = ed->cur_line;
            ed->sel_byte   = ed->cur_byte;
        }
        *need_full_redraw = true;
    } else if (ed->sel_active) {
        ed->sel_active = false;
        *need_full_redraw = true;
    }
}

static void move_vertical(ui_editor_t *ed, int32_t delta, bool shift)
{
    bool redraw_all = false;
    begin_or_clear_sel(ed, shift, &redraw_all);

    size_t prev_line = ed->cur_line;
    if (delta < 0) {
        size_t d = (size_t)(-delta);
        ed->cur_line = (ed->cur_line > d) ? (ed->cur_line - d) : 0;
    } else {
        size_t d = (size_t)delta;
        ed->cur_line = (ed->cur_line + d < ed->line_cnt) ? (ed->cur_line + d) : (ed->line_cnt - 1);
    }
    if (ed->cur_line == prev_line && !redraw_all) return;

    ed->scroll_x = 0;
    ed->cur_byte = byte_for_px(ed, &ed->lines[ed->cur_line], ed->want_x);
    if (ensure_cursor_visible(ed) || redraw_all) {
        ui_editor_refresh_all(ed);
    } else {
        update_single_row(ed, (int32_t)(prev_line - ed->top_line));
        update_single_row(ed, (int32_t)(ed->cur_line - ed->top_line));
        update_cursor_pos(ed);
    }
}

static void cancel_ime_if_needed(void)
{
    if (g3k_ime_is_composing()) {
        g3k_ime_reset();
        ui_shell_refresh_ime_ui();
    }
}

bool ui_editor_handle_key(ui_editor_t *ed, uint32_t lv_key, uint8_t mod, uint8_t hid)
{
    if (!ed || !ed->lines) return false;
    bool ctrl  = (mod & (HAL_MOD_LCTRL  | HAL_MOD_RCTRL))  != 0;
    bool alt   = (mod & (HAL_MOD_LALT   | HAL_MOD_RALT))   != 0;
    bool gui   = (mod & (HAL_MOD_LGUI   | HAL_MOD_RGUI))   != 0;
    bool shift = (mod & (HAL_MOD_LSHIFT | HAL_MOD_RSHIFT)) != 0;
    bool cmd   = ctrl || gui;

    /* Alt + Backspace (or Ctrl + Backspace): delete previous word */
    if ((alt || ctrl) && lv_key == LV_KEY_BACKSPACE) {
        cancel_ime_if_needed();
        do_delete_prev_word(ed);
        return true;
    }

    /* Ctrl/Cmd + C / V / X / A / + / - / 0 */
    if (cmd && !alt) {
        if (hid == 0x2E || hid == 0x57 || lv_key == '=' || lv_key == '+') { /* Zoom In */
            cancel_ime_if_needed();
            ui_editor_set_zoom(ed, ed->zoom_delta + 2);
            g3k_state_lock();
            g3k_state_get()->settings.editor_zoom = ed->zoom_delta;
            g3k_state_unlock();
            g3k_state_save_settings();
            hal_audio_play(HAL_SFX_NAV);
            char zmsg[24];
            snprintf(zmsg, sizeof(zmsg), "Font %dpx", 16 + g3k_fonts_get_delta() + ed->zoom_delta);
            ui_shell_toast(zmsg);
            return true;
        }
        if (hid == 0x2D || hid == 0x56 || lv_key == '-' || lv_key == '_') { /* Zoom Out */
            cancel_ime_if_needed();
            ui_editor_set_zoom(ed, ed->zoom_delta - 2);
            g3k_state_lock();
            g3k_state_get()->settings.editor_zoom = ed->zoom_delta;
            g3k_state_unlock();
            g3k_state_save_settings();
            hal_audio_play(HAL_SFX_NAV);
            char zmsg[24];
            snprintf(zmsg, sizeof(zmsg), "Font %dpx", 16 + g3k_fonts_get_delta() + ed->zoom_delta);
            ui_shell_toast(zmsg);
            return true;
        }
        if (hid == 0x27 || hid == 0x62 || lv_key == '0') { /* Reset Zoom */
            cancel_ime_if_needed();
            ui_editor_set_zoom(ed, 0);
            g3k_state_lock();
            g3k_state_get()->settings.editor_zoom = 0;
            g3k_state_unlock();
            g3k_state_save_settings();
            hal_audio_play(HAL_SFX_NAV);
            char zmsg[24];
            snprintf(zmsg, sizeof(zmsg), "Font %dpx", 16 + g3k_fonts_get_delta());
            ui_shell_toast(zmsg);
            return true;
        }
        if (hid == 0x06 || lv_key == 0x03) { /* Copy */
            cancel_ime_if_needed();
            copy_selection_or_line(ed, false);
            hal_audio_play(HAL_SFX_CONFIRM);
            return true;
        }
        if (hid == 0x19 || lv_key == 0x16) { /* Paste */
            cancel_ime_if_needed();
            if (s_clipboard && s_clipboard[0]) {
                ui_editor_insert_utf8(ed, s_clipboard);
            }
            return true;
        }
        if (hid == 0x1B || lv_key == 0x18) { /* Cut */
            cancel_ime_if_needed();
            copy_selection_or_line(ed, true);
            hal_audio_play(HAL_SFX_CONFIRM);
            return true;
        }
        if (hid == 0x04 || lv_key == 0x01) { /* Select All */
            cancel_ime_if_needed();
            ed->sel_active = true;
            ed->sel_line   = 0;
            ed->sel_byte   = 0;
            ed->cur_line   = ed->line_cnt - 1;
            ed->cur_byte   = ed->lines[ed->cur_line].len;
            ed->want_x     = measure_prefix_px(ed, &ed->lines[ed->cur_line], ed->cur_byte);
            ensure_cursor_visible(ed);
            ui_editor_refresh_all(ed);
            return true;
        }
    }

    if (ctrl || alt || gui) return false;

    if (hid == 0x4B || lv_key == HAL_KEY_PGUP) { /* Page Up */
        move_vertical(ed, -(ed->vis_rows > 2 ? ed->vis_rows - 2 : 1), shift);
        return true;
    }
    if (hid == 0x4E || lv_key == HAL_KEY_PGDN) { /* Page Down */
        move_vertical(ed, (ed->vis_rows > 2 ? ed->vis_rows - 2 : 1), shift);
        return true;
    }

    switch (lv_key) {
    case LV_KEY_UP:
        move_vertical(ed, -1, shift);
        return true;
    case LV_KEY_DOWN:
        move_vertical(ed, +1, shift);
        return true;
    case LV_KEY_LEFT: {
        bool redraw_all = false;
        begin_or_clear_sel(ed, shift, &redraw_all);
        if (ed->cur_byte > 0) {
            ed->cur_byte = utf8_prev(ed->lines[ed->cur_line].buf, ed->cur_byte);
            ed->want_x = measure_prefix_px(ed, &ed->lines[ed->cur_line], ed->cur_byte);
            if (redraw_all) ui_editor_refresh_all(ed);
            else update_cursor_pos(ed);
        } else if (ed->cur_line > 0) {
            size_t prev_l = ed->cur_line;
            ed->cur_line--;
            ed->cur_byte = ed->lines[ed->cur_line].len;
            ed->scroll_x = 0;
            ed->want_x = measure_prefix_px(ed, &ed->lines[ed->cur_line], ed->cur_byte);
            if (ensure_cursor_visible(ed) || redraw_all) ui_editor_refresh_all(ed);
            else {
                update_single_row(ed, (int32_t)(prev_l - ed->top_line));
                update_single_row(ed, (int32_t)(ed->cur_line - ed->top_line));
                update_cursor_pos(ed);
            }
        } else if (redraw_all) {
            ui_editor_refresh_all(ed);
        }
        return true;
    }
    case LV_KEY_RIGHT: {
        bool redraw_all = false;
        begin_or_clear_sel(ed, shift, &redraw_all);
        if (ed->cur_byte < ed->lines[ed->cur_line].len) {
            ed->cur_byte = utf8_next(ed->lines[ed->cur_line].buf, ed->lines[ed->cur_line].len, ed->cur_byte);
            ed->want_x = measure_prefix_px(ed, &ed->lines[ed->cur_line], ed->cur_byte);
            if (redraw_all) ui_editor_refresh_all(ed);
            else update_cursor_pos(ed);
        } else if (ed->cur_line + 1 < ed->line_cnt) {
            size_t prev_l = ed->cur_line;
            ed->cur_line++;
            ed->cur_byte = 0;
            ed->scroll_x = 0;
            ed->want_x = 0;
            if (ensure_cursor_visible(ed) || redraw_all) ui_editor_refresh_all(ed);
            else {
                update_single_row(ed, (int32_t)(prev_l - ed->top_line));
                update_single_row(ed, (int32_t)(ed->cur_line - ed->top_line));
                update_cursor_pos(ed);
            }
        } else if (redraw_all) {
            ui_editor_refresh_all(ed);
        }
        return true;
    }
    case LV_KEY_HOME: {
        bool redraw_all = false;
        begin_or_clear_sel(ed, shift, &redraw_all);
        ed->cur_byte = 0;
        ed->scroll_x = 0;
        ed->want_x = 0;
        if (redraw_all) ui_editor_refresh_all(ed);
        else {
            update_single_row(ed, (int32_t)(ed->cur_line - ed->top_line));
            update_cursor_pos(ed);
        }
        return true;
    }
    case LV_KEY_END: {
        bool redraw_all = false;
        begin_or_clear_sel(ed, shift, &redraw_all);
        ed->cur_byte = ed->lines[ed->cur_line].len;
        ed->want_x = measure_prefix_px(ed, &ed->lines[ed->cur_line], ed->cur_byte);
        if (redraw_all) ui_editor_refresh_all(ed);
        else update_cursor_pos(ed);
        return true;
    }
    case LV_KEY_ENTER: {
        size_t sl, sb, el, eb;
        if (get_sel_range(ed, &sl, &sb, &el, &eb)) {
            /* Atomic selection replacement: preserves selection if OOM */
            ui_editor_insert_utf8(ed, "\n");
            return true;
        }
        ed->sel_active = false;
        if (!insert_newline(ed)) return true;
        if (ensure_cursor_visible(ed)) {
            ui_editor_refresh_all(ed);
        } else {
            int32_t slot = (int32_t)(ed->cur_line - ed->top_line) - 1;
            refresh_from_slot(ed, slot);
        }
        return true;
    }
    case LV_KEY_BACKSPACE:
        do_backspace(ed);
        return true;
    case LV_KEY_DEL:
        do_delete(ed);
        return true;
    case LV_KEY_NEXT:
        ui_editor_insert_utf8(ed, "  ");
        return true;
    default:
        break;
    }

    if (lv_key >= 0x20 && lv_key <= 0x7E) {
        char ch[2] = { (char)lv_key, '\0' };
        ui_editor_insert_utf8(ed, ch);
        return true;
    }
    return false;
}

/* ---------- Touch Click & Discrete Line Drag ---------- */
static void on_touch_event(lv_event_t *e)
{
    ui_editor_t *ed = (ui_editor_t *)lv_event_get_user_data(e);
    if (!ed) return;
    lv_event_code_t code = lv_event_get_code(e);
    lv_indev_t *indev = lv_indev_active();
    if (!indev) return;

    lv_point_t pt;
    lv_indev_get_point(indev, &pt);
    lv_area_t area;
    lv_obj_get_coords(ed->root, &area);
    int32_t lx = pt.x - area.x1;
    int32_t ly = pt.y - area.y1;

    if (code == LV_EVENT_PRESSED) {
        ed->dragging = false;
        ed->drag_start_y = ly;
        ed->drag_last_y  = ly;
        if (!ed->focused) {
            ui_editor_set_focused(ed, true);
        }
    } else if (code == LV_EVENT_PRESSING) {
        int32_t dy = ly - ed->drag_last_y;
        if (!ed->dragging && abs(ly - ed->drag_start_y) >= 14) {
            ed->dragging = true;
        }
        if (ed->dragging && abs(dy) >= ed->row_h) {
            int32_t steps = dy / ed->row_h;
            ed->drag_last_y += steps * ed->row_h;
            /* Natural touch drag: drag up -> scroll down */
            if (steps < 0) {
                size_t max_top = (ed->line_cnt > (size_t)ed->vis_rows)
                                 ? (ed->line_cnt - (size_t)ed->vis_rows) : 0;
                size_t add = (size_t)(-steps);
                ed->top_line = (ed->top_line + add <= max_top) ? (ed->top_line + add) : max_top;
            } else {
                size_t sub = (size_t)steps;
                ed->top_line = (ed->top_line > sub) ? (ed->top_line - sub) : 0;
            }
            ui_editor_refresh_all(ed);
        }
    } else if (code == LV_EVENT_RELEASED) {
        if (!ed->dragging) {
            bool had_sel = ed->sel_active;
            ed->sel_active = false;
            int32_t slot = (ly - PAD_Y) / ed->row_h;
            if (slot < 0) slot = 0;
            if (slot >= ed->vis_rows) slot = ed->vis_rows - 1;
            size_t prev_l = ed->cur_line;
            size_t tgt = ed->top_line + (size_t)slot;
            if (tgt >= ed->line_cnt) tgt = ed->line_cnt - 1;
            ed->cur_line = tgt;
            int32_t rel_x = lx - ed->text_x + ((tgt == prev_l) ? ed->scroll_x : 0);
            if (tgt != prev_l) ed->scroll_x = 0;
            ed->cur_byte = byte_for_px(ed, &ed->lines[ed->cur_line], rel_x);
            ed->want_x = measure_prefix_px(ed, &ed->lines[ed->cur_line], ed->cur_byte);
            if (had_sel) {
                ui_editor_refresh_all(ed);
            } else {
                if (prev_l >= ed->top_line && prev_l < ed->top_line + (size_t)ed->vis_rows) {
                    update_single_row(ed, (int32_t)(prev_l - ed->top_line));
                }
                update_single_row(ed, (int32_t)(ed->cur_line - ed->top_line));
                update_cursor_pos(ed);
            }
        }
        ed->dragging = false;
    }
}

/* ---------- Lifecycle & Serialization ---------- */
static void on_shell_commit(const char *utf8, void *ctx)
{
    ui_editor_t *ed = (ui_editor_t *)ctx;
    size_t blen = utf8 ? strlen(utf8) : 0;
    ui_editor_insert_utf8(ed, utf8);
    if (ed && blen > 0 && !strchr(utf8, '\n')) {
        ed->last_ime_line  = ed->cur_line;
        ed->last_ime_end   = ed->cur_byte;
        ed->last_ime_bytes = blen;
    }
}

static bool on_shell_key(uint32_t lv_key, uint8_t mod, uint8_t hid, void *ctx)
{
    return ui_editor_handle_key((ui_editor_t *)ctx, lv_key, mod, hid);
}

static int calc_gutter_digits(size_t line_cnt)
{
    if (line_cnt >= 1000) return 4;
    if (line_cnt >= 100)  return 3;
    return 2;
}

static void sync_gutter_width(ui_editor_t *ed, bool force)
{
    if (!ed || !ed->gutter_font) return;
    int digits = calc_gutter_digits(ed->line_cnt);
    if (!force && digits == ed->gutter_digits) return;
    ed->gutter_digits = digits;

    int32_t digit_w = lv_font_get_glyph_width(ed->gutter_font, '0', 0);
    if (digit_w < 8) digit_w = 10;
    ed->gutter_w = digit_w * digits + 16;
    if (ed->gutter_w < 36) ed->gutter_w = 36;
    ed->text_x = ed->gutter_w + 1 + PAD_X;
    ed->text_w = G3K_SCREEN_W - ed->text_x - PAD_X;

    if (ed->gutter_div) {
        lv_obj_set_pos(ed->gutter_div, ed->gutter_w, 0);
    }
    if (ed->text_pane) {
        lv_obj_set_pos(ed->text_pane, ed->gutter_w + 1, 0);
        lv_obj_set_size(ed->text_pane, G3K_SCREEN_W - ed->gutter_w - 1, LV_PCT(100));
    }
    for (int32_t s = 0; s < ed->vis_rows && s < MAX_VIS_ROWS; s++) {
        if (ed->num_lbl[s]) {
            lv_obj_set_size(ed->num_lbl[s], ed->gutter_w - 10, ed->row_h);
        }
    }
}

static void apply_editor_layout_for_fonts(ui_editor_t *ed)
{
    int32_t lh = lv_font_get_line_height(ed->font);
    ed->row_h = lh + 8;
    if (ed->row_h < 20) ed->row_h = 20;

    int32_t avail_h = G3K_CONTENT_H - PAD_Y * 2;
    ed->vis_rows = avail_h / ed->row_h;
    if (ed->vis_rows < 4) ed->vis_rows = 4;
    if (ed->vis_rows > MAX_VIS_ROWS) ed->vis_rows = MAX_VIS_ROWS;

    sync_gutter_width(ed, true);

    for (int32_t s = 0; s < MAX_VIS_ROWS; s++) {
        int32_t y = PAD_Y + s * ed->row_h;
        if (s < ed->vis_rows) {
            lv_obj_set_pos(ed->num_lbl[s], 4, y + 2);
            lv_obj_set_size(ed->num_lbl[s], ed->gutter_w - 10, ed->row_h);
            lv_obj_set_style_text_font(ed->num_lbl[s], ed->gutter_font, 0);
            lv_obj_remove_flag(ed->num_lbl[s], LV_OBJ_FLAG_HIDDEN);

            lv_obj_set_pos(ed->row_lbl[s], PAD_X, y);
            lv_obj_set_size(ed->row_lbl[s], G3K_SCREEN_W * 2, ed->row_h);
            lv_obj_set_style_text_font(ed->row_lbl[s], ed->font, 0);
            lv_obj_remove_flag(ed->row_lbl[s], LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(ed->num_lbl[s], LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(ed->row_lbl[s], LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(ed->deco[s], LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(ed->sel_bg[s], LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (ed->cursor) {
        lv_obj_set_size(ed->cursor, 2, lh);
    }
}

void ui_editor_set_zoom(ui_editor_t *ed, int zoom_delta)
{
    if (!ed) return;
    if (zoom_delta < -8) zoom_delta = -8;
    if (zoom_delta > 16) zoom_delta = 16;
    if (zoom_delta == ed->zoom_delta && (zoom_delta == 0 || ed->has_zoom_fonts)) return;

    bool had_old = ed->has_zoom_fonts;
    g3k_editor_fonts_t old_set = ed->zoom_fonts;

    ed->zoom_delta = zoom_delta;
    if (zoom_delta == 0) {
        const g3k_fonts_t *f = g3k_fonts_get();
        ed->font           = f->mono_md;
        ed->gutter_font    = f->mono_sm;
        ed->f_mono_sm      = f->mono_sm;
        ed->f_ui_md        = f->ui_md;
        ed->f_ui_bold_sm   = f->ui_bold_sm;
        ed->f_ui_bold_md   = f->ui_bold_md;
        ed->f_ui_lg        = f->ui_lg;
        ed->has_zoom_fonts = false;
        memset(&ed->zoom_fonts, 0, sizeof(ed->zoom_fonts));
    } else {
        g3k_fonts_create_editor_set(&ed->zoom_fonts, zoom_delta);
        ed->font           = ed->zoom_fonts.mono_md;
        ed->gutter_font    = ed->zoom_fonts.mono_sm;
        ed->f_mono_sm      = ed->zoom_fonts.mono_sm;
        ed->f_ui_md        = ed->zoom_fonts.ui_md;
        ed->f_ui_bold_sm   = ed->zoom_fonts.ui_bold_sm;
        ed->f_ui_bold_md   = ed->zoom_fonts.ui_bold_md;
        ed->f_ui_lg        = ed->zoom_fonts.ui_lg;
        ed->has_zoom_fonts = true;
    }

    apply_editor_layout_for_fonts(ed);
    if (ed->lines && ed->cur_line < ed->line_cnt) {
        ed->want_x = measure_prefix_px(ed, &ed->lines[ed->cur_line], ed->cur_byte);
        ensure_cursor_visible(ed);
        ui_editor_refresh_all(ed);
    }

    /* Safe to destroy old TinyTTF instances now that every label uses the new fonts */
    if (had_old) {
        g3k_fonts_destroy_editor_set(&old_set);
    }
}

int ui_editor_get_zoom(const ui_editor_t *ed)
{
    return ed ? ed->zoom_delta : 0;
}

void ui_editor_set_md_render(ui_editor_t *ed, bool enabled)
{
    if (!ed) return;
    ed->md_render = enabled;
    ui_editor_refresh_all(ed);
}

bool ui_editor_get_md_render(const ui_editor_t *ed)
{
    return ed ? ed->md_render : false;
}

void ui_editor_set_focused(ui_editor_t *ed, bool focused)
{
    if (!ed) return;
    ed->focused = focused;
    if (focused) {
        ui_shell_blur_input();
        ui_shell_set_custom_input(on_shell_key, on_shell_commit, ed);
    } else {
        ui_shell_clear_custom_input(ed);
    }
    if (ed->cur_line >= ed->top_line && ed->cur_line < ed->top_line + (size_t)ed->vis_rows) {
        update_single_row(ed, (int32_t)(ed->cur_line - ed->top_line));
    }
    update_cursor_pos(ed);
}

bool ui_editor_is_focused(const ui_editor_t *ed)
{
    return ed ? ed->focused : false;
}

ui_editor_t *ui_editor_create(lv_obj_t *parent, ui_editor_status_cb_t status_cb, void *status_ctx)
{
    ui_editor_t *ed = calloc(1, sizeof(ui_editor_t));
    if (!ed) return NULL;

    const g3k_fonts_t *f = g3k_fonts_get();
    ed->font         = f->mono_md;
    ed->gutter_font  = f->mono_sm;
    ed->f_mono_sm    = f->mono_sm;
    ed->f_ui_md      = f->ui_md;
    ed->f_ui_bold_sm = f->ui_bold_sm;
    ed->f_ui_bold_md = f->ui_bold_md;
    ed->f_ui_lg      = f->ui_lg;
    ed->status_cb    = status_cb;
    ed->status_ctx   = status_ctx;
    ed->md_render    = true;

    ed->root = lv_obj_create(parent);
    lv_obj_set_size(ed->root, LV_PCT(100), LV_PCT(100));
    lv_obj_remove_flag(ed->root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(ed->root, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_bg_color(ed->root, G3K_COL_TERM_BG, 0);
    lv_obj_set_style_bg_opa(ed->root, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(ed->root, 0, 0);
    lv_obj_set_style_radius(ed->root, 0, 0);
    lv_obj_set_style_pad_all(ed->root, 0, 0);

    /* Subtle gutter divider */
    ed->gutter_div = lv_obj_create(ed->root);
    lv_obj_remove_flag(ed->gutter_div, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(ed->gutter_div, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_pos(ed->gutter_div, GUTTER_W, 0);
    lv_obj_set_size(ed->gutter_div, 1, G3K_CONTENT_H);
    lv_obj_set_style_bg_color(ed->gutter_div, G3K_COL_BORDER, 0);
    lv_obj_set_style_bg_opa(ed->gutter_div, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(ed->gutter_div, 0, 0);
    lv_obj_set_style_radius(ed->gutter_div, 0, 0);

    ed->text_x = GUTTER_W + 1 + PAD_X;
    ed->text_w = G3K_SCREEN_W - ed->text_x - PAD_X;

    /* Clipped text viewport pane so horizontal scroll never overlaps the line-number gutter */
    ed->text_pane = lv_obj_create(ed->root);
    lv_obj_remove_flag(ed->text_pane, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(ed->text_pane, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_pos(ed->text_pane, GUTTER_W + 1, 0);
    lv_obj_set_size(ed->text_pane, G3K_SCREEN_W - GUTTER_W - 1, LV_PCT(100));
    lv_obj_set_style_bg_opa(ed->text_pane, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(ed->text_pane, 0, 0);
    lv_obj_set_style_radius(ed->text_pane, 0, 0);
    lv_obj_set_style_pad_all(ed->text_pane, 0, 0);

    /* Pre-allocate MAX_VIS_ROWS slots so zooming out needs zero dynamic widget creation */
    for (int32_t s = 0; s < MAX_VIS_ROWS; s++) {
        lv_obj_t *nl = lv_label_create(ed->root);
        lv_label_set_text(nl, "");
        lv_label_set_long_mode(nl, LV_LABEL_LONG_CLIP);
        lv_obj_set_style_text_font(nl, ed->gutter_font, 0);
        lv_obj_set_style_text_color(nl, G3K_COL_TEXT_DIM, 0);
        lv_obj_set_style_text_align(nl, LV_TEXT_ALIGN_RIGHT, 0);
        lv_obj_remove_flag(nl, LV_OBJ_FLAG_CLICKABLE);
        ed->num_lbl[s] = nl;

        /* Markdown decoration rect (H1/H2 bottom border, blockquote bar, code block bg, HR) */
        lv_obj_t *dc = lv_obj_create(ed->text_pane);
        lv_obj_remove_flag(dc, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(dc, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_bg_opa(dc, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(dc, 0, 0);
        lv_obj_set_style_radius(dc, 0, 0);
        lv_obj_set_style_pad_all(dc, 0, 0);
        lv_obj_add_flag(dc, LV_OBJ_FLAG_HIDDEN);
        ed->deco[s] = dc;

        /* Selection background highlight rect (created BEFORE row_lbl so it stays behind text) */
        lv_obj_t *sb = lv_obj_create(ed->text_pane);
        lv_obj_remove_flag(sb, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(sb, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_bg_opa(sb, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(sb, 0, 0);
        lv_obj_set_style_radius(sb, 0, 0);
        lv_obj_set_style_pad_all(sb, 0, 0);
        lv_obj_add_flag(sb, LV_OBJ_FLAG_HIDDEN);
        ed->sel_bg[s] = sb;

        lv_obj_t *rl = lv_label_create(ed->text_pane);
        lv_label_set_text(rl, "");
        lv_label_set_long_mode(rl, LV_LABEL_LONG_CLIP);
        lv_obj_set_style_text_font(rl, ed->font, 0);
        lv_obj_set_style_text_color(rl, G3K_COL_TERM_FG, 0);
        lv_obj_remove_flag(rl, LV_OBJ_FLAG_CLICKABLE);
        ed->row_lbl[s] = rl;
    }

    ed->cursor = lv_obj_create(ed->text_pane);
    lv_obj_remove_flag(ed->cursor, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(ed->cursor, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_bg_color(ed->cursor, G3K_COL_FOCUS_BG, 0);
    lv_obj_set_style_bg_opa(ed->cursor, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(ed->cursor, 0, 0);
    lv_obj_set_style_radius(ed->cursor, 0, 0);

    apply_editor_layout_for_fonts(ed);

    lv_obj_add_event_cb(ed->root, on_touch_event, LV_EVENT_PRESSED,  ed);
    lv_obj_add_event_cb(ed->root, on_touch_event, LV_EVENT_PRESSING, ed);
    lv_obj_add_event_cb(ed->root, on_touch_event, LV_EVENT_RELEASED, ed);

    if (!ui_editor_set_text(ed, "")) {
        ui_editor_destroy(ed);
        return NULL;
    }
    return ed;
}

void ui_editor_destroy(ui_editor_t *ed)
{
    if (!ed) return;
    ui_shell_clear_custom_input(ed);
    /* Delete LVGL widgets BEFORE destroying any dedicated zoom TinyTTF fonts */
    if (ed->root && lv_obj_is_valid(ed->root)) {
        lv_obj_delete(ed->root);
        ed->root = NULL;
    }
    if (ed->has_zoom_fonts) {
        g3k_fonts_destroy_editor_set(&ed->zoom_fonts);
        ed->has_zoom_fonts = false;
    }
    free_all_lines(ed);
    free(ed);
}

bool ui_editor_set_text(ui_editor_t *ed, const char *utf8)
{
    if (!ed) return false;
    if (!utf8) utf8 = "";

    /* Build into temporary line table so OOM leaves existing document untouched */
    ed_line_t *new_lines = NULL;
    size_t new_cnt = 0;
    size_t new_cap = 0;
    bool complete = true;

    const char *p = utf8;
    while (1) {
        if (!lines_vec_ensure_cap(&new_lines, &new_cap, new_cnt + 1)) {
            complete = false;
            break;
        }
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        if (len > 0 && p[len - 1] == '\r') len--;
        ed_line_t *ln = &new_lines[new_cnt++];
        memset(ln, 0, sizeof(*ln));
        if (!line_set(ln, p, len)) {
            complete = false;
            break;
        }
        if (!nl) break;
        p = nl + 1;
    }
    if (!complete || new_cnt == 0) {
        free_line_vec(new_lines, new_cnt);
        return false;
    }

    free_all_lines(ed);
    ed->lines          = new_lines;
    ed->line_cnt       = new_cnt;
    ed->line_cap       = new_cap;
    ed->top_line       = 0;
    ed->cur_line       = 0;
    ed->cur_byte       = 0;
    ed->scroll_x       = 0;
    ed->want_x         = 0;
    ed->dirty          = false;
    ed->sel_active     = false;
    ed->last_ime_bytes = 0;
    ui_editor_refresh_all(ed);
    return true;
}

bool ui_editor_load_file(ui_editor_t *ed, const char *path)
{
    if (!ed || !path || !path[0]) return false;
    FILE *fp = fopen(path, "rb");
    if (!fp) return false;

    char *chunk = heap_caps_malloc(IO_CHUNK_SZ, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!chunk) chunk = malloc(IO_CHUNK_SZ);
    if (!chunk) {
        fclose(fp);
        return false;
    }

    /* Stream into temporary line table so OOM or I/O error never corrupts current document */
    ed_line_t *new_lines = NULL;
    size_t new_cnt = 0;
    size_t new_cap = 0;
    bool complete = lines_vec_ensure_cap(&new_lines, &new_cap, 1);
    if (complete) {
        ed_line_t *first = &new_lines[new_cnt++];
        memset(first, 0, sizeof(*first));
        if (!line_set(first, "", 0)) complete = false;
    }

    size_t rd;
    bool first_chunk = true;
    while (complete && (rd = fread(chunk, 1, IO_CHUNK_SZ, fp)) > 0) {
        /* Reject UTF-16 BOM or embedded NUL bytes so binary/UTF-16 files are never
         * silently truncated when displayed or saved as UTF-8. */
        if (first_chunk) {
            first_chunk = false;
            const unsigned char *u = (const unsigned char *)chunk;
            if (rd >= 2 && ((u[0] == 0xFF && u[1] == 0xFE) || (u[0] == 0xFE && u[1] == 0xFF))) {
                complete = false;
                break;
            }
        }
        if (memchr(chunk, '\0', rd) != NULL) {
            complete = false;
            break;
        }
        size_t pos = 0;
        while (pos < rd && complete) {
            const char *nl = memchr(chunk + pos, '\n', rd - pos);
            size_t seg = nl ? (size_t)(nl - (chunk + pos)) : (rd - pos);

            ed_line_t *cur = &new_lines[new_cnt - 1];
            if (!line_append(cur, chunk + pos, seg)) {
                complete = false;
                break;
            }
            if (nl) {
                /* Strip CR from CRLF even when \r and \n straddled chunk boundary */
                if (cur->len > 0 && cur->buf[cur->len - 1] == '\r') {
                    cur->buf[--cur->len] = '\0';
                }
                if (!lines_vec_ensure_cap(&new_lines, &new_cap, new_cnt + 1)) {
                    complete = false;
                    break;
                }
                ed_line_t *nxt = &new_lines[new_cnt++];
                memset(nxt, 0, sizeof(*nxt));
                if (!line_set(nxt, "", 0)) {
                    complete = false;
                    break;
                }
                pos += seg + 1;
            } else {
                pos += seg;
            }
        }
    }
    if (ferror(fp)) complete = false;

    free(chunk);
    fclose(fp);

    if (!complete || new_cnt == 0) {
        free_line_vec(new_lines, new_cnt);
        return false;
    }

    free_all_lines(ed);
    ed->lines          = new_lines;
    ed->line_cnt       = new_cnt;
    ed->line_cap       = new_cap;
    ed->top_line       = 0;
    ed->cur_line       = 0;
    ed->cur_byte       = 0;
    ed->scroll_x       = 0;
    ed->want_x         = 0;
    ed->dirty          = false;
    ed->sel_active     = false;
    ed->last_ime_bytes = 0;
    ui_editor_refresh_all(ed);
    return true;
}

static bool write_buf_flush(FILE *fp, const char *buf, size_t len, size_t *total)
{
    if (len == 0) return true;
    size_t wr = fwrite(buf, 1, len, fp);
    if (total) *total += wr;
    return (wr == len) && (ferror(fp) == 0);
}

bool ui_editor_write_file(const ui_editor_t *ed, FILE *fp, size_t *out_bytes)
{
    if (out_bytes) *out_bytes = 0;
    if (!ed || !fp || !ed->lines || ed->line_cnt == 0) return false;

    char *wbuf = heap_caps_malloc(IO_CHUNK_SZ, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!wbuf) wbuf = malloc(IO_CHUNK_SZ);
    if (!wbuf) return false;

    size_t wpos  = 0;
    size_t total = 0;
    bool ok = true;

    for (size_t i = 0; i < ed->line_cnt && ok; i++) {
        if (ed->lines[i].len > 0 && !ed->lines[i].buf) {
            ok = false;
            break;
        }
        const char *s = ed->lines[i].buf ? ed->lines[i].buf : "";
        size_t rem = ed->lines[i].len;
        while (rem > 0 && ok) {
            size_t avail = IO_CHUNK_SZ - wpos;
            size_t cp = rem < avail ? rem : avail;
            memcpy(wbuf + wpos, s, cp);
            wpos += cp;
            s    += cp;
            rem  -= cp;
            if (wpos == IO_CHUNK_SZ) {
                ok = write_buf_flush(fp, wbuf, wpos, &total);
                wpos = 0;
            }
        }
        if (ok && i + 1 < ed->line_cnt) {
            wbuf[wpos++] = '\n';
            if (wpos == IO_CHUNK_SZ) {
                ok = write_buf_flush(fp, wbuf, wpos, &total);
                wpos = 0;
            }
        }
    }
    if (ok && wpos > 0) {
        ok = write_buf_flush(fp, wbuf, wpos, &total);
    }

    free(wbuf);
    if (out_bytes) *out_bytes = total;
    return ok && (ferror(fp) == 0);
}

void ui_editor_move_to_end(ui_editor_t *ed)
{
    if (!ed || !ed->lines || ed->line_cnt == 0) return;
    ed->cur_line       = ed->line_cnt - 1;
    ed->cur_byte       = ed->lines[ed->cur_line].len;
    ed->sel_active     = false;
    ed->scroll_x       = 0;
    ed->last_ime_bytes = 0;
    ed->want_x         = measure_prefix_px(ed, &ed->lines[ed->cur_line], ed->cur_byte);
    ensure_cursor_visible(ed);
    ui_editor_refresh_all(ed);
}

size_t ui_editor_get_text_len(const ui_editor_t *ed)
{
    if (!ed || !ed->lines || ed->line_cnt == 0) return 0;
    size_t total = 0;
    for (size_t i = 0; i < ed->line_cnt; i++) {
        total += ed->lines[i].len;
        if (i + 1 < ed->line_cnt) total++;
    }
    return total;
}

size_t ui_editor_get_text(const ui_editor_t *ed, char *out_buf, size_t out_size)
{
    if (!out_buf || out_size == 0) return 0;
    if (!ed || !ed->lines) { out_buf[0] = '\0'; return 0; }
    size_t pos = 0;
    for (size_t i = 0; i < ed->line_cnt; i++) {
        size_t len = ed->lines[i].len;
        if (pos + len >= out_size) len = out_size - 1 - pos;
        if (len > 0 && ed->lines[i].buf) {
            memcpy(out_buf + pos, ed->lines[i].buf, len);
            pos += len;
        }
        if (i + 1 < ed->line_cnt && pos + 1 < out_size) {
            out_buf[pos++] = '\n';
        }
    }
    out_buf[pos] = '\0';
    return pos;
}

bool ui_editor_is_dirty(const ui_editor_t *ed)  { return ed ? ed->dirty : false; }
void ui_editor_clear_dirty(ui_editor_t *ed)
{
    if (!ed) return;
    ed->dirty = false;
    notify_status(ed);
}
