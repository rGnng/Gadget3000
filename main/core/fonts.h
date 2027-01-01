#pragma once

#include "lvgl.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    lv_font_t *ui_xs;      /* Inter Regular 13 + delta */
    lv_font_t *ui_sm;      /* Inter Regular 15 + delta */
    lv_font_t *ui_md;      /* Inter Regular 18 + delta */
    lv_font_t *ui_lg;      /* Inter SemiBold 22 + delta */
    lv_font_t *ui_xl;      /* Inter SemiBold 30 + delta */
    lv_font_t *ui_bold_sm; /* Inter SemiBold 15 + delta */
    lv_font_t *ui_bold_md; /* Inter SemiBold 18 + delta */
    lv_font_t *mono_sm;    /* JetBrainsMono Regular 14 + delta */
    lv_font_t *mono_md;    /* JetBrainsMono Regular 16 + delta */
    lv_font_t *cjk_sm;     /* NotoSansSC Subset fallback (small) */
    lv_font_t *cjk_md;     /* NotoSansSC Subset fallback (medium) */
    lv_font_t *cjk_lg;     /* NotoSansSC Subset fallback (large) */
    const lv_font_t *sym_md; /* Built-in LVGL symbol font */
    const lv_font_t *sym_lg; /* Built-in LVGL symbol font */
    const lv_font_t *term_mono; /* Strict 1:2 cell-snapped monospace font (ASCII=1x, CJK=2x) */
    int32_t          term_cell_w;
} g3k_fonts_t;

int g3k_unicode_cell_width(uint32_t cp);

esp_err_t          g3k_fonts_init(int delta_px);
esp_err_t          g3k_fonts_set_delta(int delta_px);
bool               g3k_fonts_has_sd_ttf(void);
void               g3k_fonts_release_old(void);
const g3k_fonts_t *g3k_fonts_get(void);
int                g3k_fonts_get_delta(void);

/* Dedicated scalable font set for the text editor (Ctrl+= / Ctrl+-) */
typedef struct {
    lv_font_t *cjk_sm;
    lv_font_t *cjk_md;
    lv_font_t *cjk_lg;
    lv_font_t *mono_sm;
    lv_font_t *mono_md;
    lv_font_t *ui_md;
    lv_font_t *ui_bold_sm;
    lv_font_t *ui_bold_md;
    lv_font_t *ui_lg;
    int        mono_px;
} g3k_editor_fonts_t;

bool g3k_fonts_create_editor_set(g3k_editor_fonts_t *out, int zoom_delta);
void g3k_fonts_destroy_editor_set(g3k_editor_fonts_t *set);

/* On-demand Japanese CJK font chain (Inter/JBMono -> NotoSansJP -> NotoSansSC -> Montserrat)
 * backed by a PSRAM-loaded /sdcard/fonts/NotoSansJP-Subset.ttf buffer (zero Flash overhead). */
typedef struct {
    uint8_t   *ttf_buf;
    size_t     ttf_size;
    lv_font_t *cjk_sm;
    lv_font_t *cjk_md;
    lv_font_t *cjk_lg;
    lv_font_t *ui_sm;
    lv_font_t *ui_md;
    lv_font_t *ui_bold_sm;
    lv_font_t *ui_xl;
    lv_font_t *mono_sm;
} g3k_jp_fonts_t;

/* Takes ownership of ttf_buf (freed on failure or in g3k_fonts_destroy_jp_set). */
bool g3k_fonts_create_jp_set_from_buf(g3k_jp_fonts_t *out, uint8_t *ttf_buf, size_t ttf_size);
void g3k_fonts_destroy_jp_set(g3k_jp_fonts_t *set);

/* On-demand large JetBrains Mono display font (e.g. 92px for Timer/Clock hero readout). */
lv_font_t *g3k_fonts_create_mono_px(int px, size_t cache_bytes);
void       g3k_fonts_destroy_font(lv_font_t *font);

#ifdef __cplusplus
}
#endif
