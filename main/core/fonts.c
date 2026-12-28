#include "core/fonts.h"
#include <string.h>
#include "esp_log.h"

static const char *TAG = "g3k_fonts";

/* Embedded TrueType fonts from assets/fonts/ via CMake EMBED_FILES */
extern const uint8_t inter_regular_ttf_start[] asm("_binary_Inter_Regular_ttf_start");
extern const uint8_t inter_regular_ttf_end[]   asm("_binary_Inter_Regular_ttf_end");

extern const uint8_t inter_semibold_ttf_start[] asm("_binary_Inter_SemiBold_ttf_start");
extern const uint8_t inter_semibold_ttf_end[]   asm("_binary_Inter_SemiBold_ttf_end");

extern const uint8_t jetbrains_mono_ttf_start[] asm("_binary_JetBrainsMono_Regular_ttf_start");
extern const uint8_t jetbrains_mono_ttf_end[]   asm("_binary_JetBrainsMono_Regular_ttf_end");

extern const uint8_t noto_cjk_ttf_start[] asm("_binary_NotoSansSC_Subset_ttf_start");
extern const uint8_t noto_cjk_ttf_end[]   asm("_binary_NotoSansSC_Subset_ttf_end");

static g3k_fonts_t s_fonts;
static g3k_fonts_t s_old_fonts;
static bool s_inited = false;
static bool s_has_old = false;
static int  s_delta_px = 0;

/* ==================== STRICT 1:2 MONOSPACE TERMINAL FONT WRAPPER ==================== */
#define TERM_MISS_CACHE_SZ 512 /* Power-of-2 direct-mapped negative-lookup cache */

typedef struct {
    const lv_font_t *base;
    int32_t          cell_w;
    uint32_t         miss_cp[TERM_MISS_CACHE_SZ];
} term_font_wrap_t;

static term_font_wrap_t s_term_wrap_mono[2];
static term_font_wrap_t s_term_wrap_cjk[2];
static term_font_wrap_t s_term_wrap_miss[2];
static lv_font_t        s_term_font_mono[2];
static lv_font_t        s_term_font_cjk[2];
static lv_font_t        s_term_font_miss[2];
static int              s_term_slot = 0;

int g3k_unicode_cell_width(uint32_t cp)
{
    if (cp < 0x20 || cp == 0x7F) return 0;
    /* Zero-width combining marks, joiners & emoji variation selectors */
    if ((cp >= 0x0300 && cp <= 0x036F) ||
        (cp >= 0x200B && cp <= 0x200F) ||
        (cp >= 0xFE00 && cp <= 0xFE0F) ||
        (cp >= 0xE0100 && cp <= 0xE01EF)) {
        return 0;
    }
    if (cp < 0x1100) return 1;
    if ((cp >= 0x1100 && cp <= 0x115F) ||
        (cp >= 0x2E80 && cp <= 0xA4CF) ||
        (cp >= 0xAC00 && cp <= 0xD7A3) ||
        (cp >= 0xF900 && cp <= 0xFAFF) ||
        (cp >= 0xFE10 && cp <= 0xFE6F) ||
        (cp >= 0xFF00 && cp <= 0xFF60) ||
        (cp >= 0xFFE0 && cp <= 0xFFE6) ||
        (cp >= 0x1F300 && cp <= 0x1FAFF) ||
        (cp >= 0x20000 && cp <= 0x2FFFD)) {
        return 2;
    }
    return 1;
}

static bool term_wrap_get_glyph_dsc(const lv_font_t *font, lv_font_glyph_dsc_t *dsc_out,
                                    uint32_t letter, uint32_t letter_next)
{
    (void)letter_next;
    term_font_wrap_t *w = (term_font_wrap_t *)font->dsc;
    if (!w || !w->base) return false;

    /* Fast negative-lookup hit: avoids re-scanning 1.6MB TTF cmap on missing glyphs (emoji/braille) */
    uint32_t slot = (letter * 2654435761U) & (TERM_MISS_CACHE_SZ - 1);
    if (letter != 0 && w->miss_cp[slot] == letter) {
        return false;
    }

    if (!w->base->get_glyph_dsc(w->base, dsc_out, letter, 0)) {
        if (letter != 0) w->miss_cp[slot] = letter;
        return false;
    }
    if (dsc_out->is_placeholder) {
        if (letter != 0) w->miss_cp[slot] = letter;
        return false;
    }

    int cols = g3k_unicode_cell_width(letter);
    uint16_t target_adv = (uint16_t)(cols * w->cell_w);
    int32_t extra = (int32_t)target_adv - (int32_t)dsc_out->adv_w;
    if (extra > 0) {
        dsc_out->ofs_x = (int16_t)(dsc_out->ofs_x + extra / 2);
    }
    dsc_out->adv_w = target_adv;
    return true;
}

static const void *term_wrap_get_glyph_bitmap(lv_font_glyph_dsc_t *g_dsc, lv_draw_buf_t *draw_buf)
{
    const lv_font_t *wrapper = g_dsc->resolved_font;
    const term_font_wrap_t *w = wrapper ? (const term_font_wrap_t *)wrapper->dsc : NULL;
    if (!w || !w->base || !w->base->get_glyph_bitmap) return NULL;
    g_dsc->resolved_font = w->base;
    const void *res = w->base->get_glyph_bitmap(g_dsc, draw_buf);
    g_dsc->resolved_font = wrapper;
    return res;
}

static void term_wrap_release_glyph(const lv_font_t *font, lv_font_glyph_dsc_t *g_dsc)
{
    const term_font_wrap_t *w = font ? (const term_font_wrap_t *)font->dsc : NULL;
    if (w && w->base && w->base->release_glyph) {
        w->base->release_glyph(w->base, g_dsc);
    }
}

/* Final fallback for emojis / missing glyphs: never breaks column grid */
static bool term_miss_get_glyph_dsc(const lv_font_t *font, lv_font_glyph_dsc_t *dsc_out,
                                    uint32_t letter, uint32_t letter_next)
{
    (void)letter_next;
    const term_font_wrap_t *w = (const term_font_wrap_t *)font->dsc;
    int32_t cw = w ? w->cell_w : 10;
    int cols = g3k_unicode_cell_width(letter);
    dsc_out->adv_w          = (uint16_t)(cols * cw);
    dsc_out->box_w          = 0;
    dsc_out->box_h          = 0;
    dsc_out->ofs_x          = 0;
    dsc_out->ofs_y          = 0;
    dsc_out->format         = LV_FONT_GLYPH_FORMAT_NONE;
    dsc_out->is_placeholder = false;
    return true;
}

static const void *term_miss_get_glyph_bitmap(lv_font_glyph_dsc_t *g_dsc, lv_draw_buf_t *draw_buf)
{
    (void)g_dsc; (void)draw_buf;
    return NULL;
}

static void build_term_mono_font(const lv_font_t *mono, const lv_font_t *cjk)
{
    s_term_slot ^= 1;
    int k = s_term_slot;

    int32_t cw = lv_font_get_glyph_width(mono, 'M', 0);
    if (cw < 6) cw = 10;

    memset(&s_term_wrap_mono[k], 0, sizeof(s_term_wrap_mono[k]));
    memset(&s_term_wrap_cjk[k],  0, sizeof(s_term_wrap_cjk[k]));
    memset(&s_term_wrap_miss[k], 0, sizeof(s_term_wrap_miss[k]));
    s_term_wrap_mono[k].base   = mono;
    s_term_wrap_mono[k].cell_w = cw;
    s_term_wrap_cjk[k].base    = cjk;
    s_term_wrap_cjk[k].cell_w  = cw;
    s_term_wrap_miss[k].base   = NULL;
    s_term_wrap_miss[k].cell_w = cw;

    s_term_font_miss[k]                  = *mono;
    s_term_font_miss[k].get_glyph_dsc    = term_miss_get_glyph_dsc;
    s_term_font_miss[k].get_glyph_bitmap = term_miss_get_glyph_bitmap;
    s_term_font_miss[k].release_glyph    = NULL;
    s_term_font_miss[k].dsc              = &s_term_wrap_miss[k];
    s_term_font_miss[k].kerning          = LV_FONT_KERNING_NONE;
    s_term_font_miss[k].fallback         = NULL;

    s_term_font_cjk[k]                   = *cjk;
    s_term_font_cjk[k].line_height       = mono->line_height;
    s_term_font_cjk[k].base_line         = mono->base_line;
    s_term_font_cjk[k].get_glyph_dsc     = term_wrap_get_glyph_dsc;
    s_term_font_cjk[k].get_glyph_bitmap  = term_wrap_get_glyph_bitmap;
    s_term_font_cjk[k].release_glyph     = term_wrap_release_glyph;
    s_term_font_cjk[k].dsc               = &s_term_wrap_cjk[k];
    s_term_font_cjk[k].kerning           = LV_FONT_KERNING_NONE;
    s_term_font_cjk[k].fallback          = &s_term_font_miss[k];

    s_term_font_mono[k]                  = *mono;
    s_term_font_mono[k].get_glyph_dsc    = term_wrap_get_glyph_dsc;
    s_term_font_mono[k].get_glyph_bitmap = term_wrap_get_glyph_bitmap;
    s_term_font_mono[k].release_glyph    = term_wrap_release_glyph;
    s_term_font_mono[k].dsc              = &s_term_wrap_mono[k];
    s_term_font_mono[k].kerning          = LV_FONT_KERNING_NONE;
    s_term_font_mono[k].fallback         = &s_term_font_cjk[k];

    s_fonts.term_mono   = &s_term_font_mono[k];
    s_fonts.term_cell_w = cw;
}

static int32_t clamp_px(int32_t px)
{
    if (px < 10) return 10;
    if (px > 48) return 48;
    return px;
}

static bool is_fallback_font(const lv_font_t *f)
{
    return !f || f == &lv_font_montserrat_14 || f == &lv_font_montserrat_16 ||
           f == &lv_font_montserrat_20 || f == &lv_font_montserrat_24;
}

static void destroy_ttf(lv_font_t *f)
{
    if (f && !is_fallback_font(f)) {
        lv_tiny_ttf_destroy(f);
    }
}

static lv_font_t *make_ttf_raw(const uint8_t *start, const uint8_t *end, int32_t px,
                               size_t cache_size, const lv_font_t *fallback)
{
    px = clamp_px(px);
    size_t sz = (size_t)(end - start);
    lv_font_t *f = lv_tiny_ttf_create_data_ex(start, sz, px, LV_FONT_KERNING_NORMAL, cache_size);
    if (!f) {
        ESP_LOGW(TAG, "TinyTTF create failed for px=%d, falling back", (int)px);
        return (lv_font_t *)(fallback ? fallback : &lv_font_montserrat_16);
    }
    f->fallback = fallback;
    return f;
}

static void build_fonts(int delta_px)
{
    /* Shared CJK fallback instances -> chain to LVGL Montserrat symbols */
    s_fonts.cjk_sm = make_ttf_raw(noto_cjk_ttf_start, noto_cjk_ttf_end, 15 + delta_px, 256 * 1024, &lv_font_montserrat_16);
    s_fonts.cjk_md = make_ttf_raw(noto_cjk_ttf_start, noto_cjk_ttf_end, 18 + delta_px, 192 * 1024, &lv_font_montserrat_20);
    s_fonts.cjk_lg = make_ttf_raw(noto_cjk_ttf_start, noto_cjk_ttf_end, 22 + delta_px,  96 * 1024, &lv_font_montserrat_24);

    s_fonts.ui_xs      = make_ttf_raw(inter_regular_ttf_start,  inter_regular_ttf_end,  13 + delta_px, 32 * 1024, s_fonts.cjk_sm);
    s_fonts.ui_sm      = make_ttf_raw(inter_regular_ttf_start,  inter_regular_ttf_end,  15 + delta_px, 48 * 1024, s_fonts.cjk_sm);
    s_fonts.ui_md      = make_ttf_raw(inter_regular_ttf_start,  inter_regular_ttf_end,  18 + delta_px, 64 * 1024, s_fonts.cjk_md);
    s_fonts.ui_bold_sm = make_ttf_raw(inter_semibold_ttf_start, inter_semibold_ttf_end, 15 + delta_px, 48 * 1024, s_fonts.cjk_sm);
    s_fonts.ui_bold_md = make_ttf_raw(inter_semibold_ttf_start, inter_semibold_ttf_end, 18 + delta_px, 64 * 1024, s_fonts.cjk_md);
    s_fonts.ui_lg      = make_ttf_raw(inter_semibold_ttf_start, inter_semibold_ttf_end, 22 + delta_px, 64 * 1024, s_fonts.cjk_lg);
    s_fonts.ui_xl      = make_ttf_raw(inter_semibold_ttf_start, inter_semibold_ttf_end, 30 + delta_px, 64 * 1024, s_fonts.cjk_lg);

    s_fonts.mono_sm    = make_ttf_raw(jetbrains_mono_ttf_start, jetbrains_mono_ttf_end, 14 + delta_px, 128 * 1024, s_fonts.cjk_sm);
    s_fonts.mono_md    = make_ttf_raw(jetbrains_mono_ttf_start, jetbrains_mono_ttf_end, 16 + delta_px, 64 * 1024, s_fonts.cjk_md);

    s_fonts.sym_md     = &lv_font_montserrat_20;
    s_fonts.sym_lg     = &lv_font_montserrat_24;
    build_term_mono_font(s_fonts.mono_sm, s_fonts.cjk_sm);
}

esp_err_t g3k_fonts_init(int delta_px)
{
    s_delta_px = delta_px;
    build_fonts(delta_px);
    s_inited = true;
    ESP_LOGI(TAG, "TrueType fonts initialized (Inter + JetBrainsMono + NotoSansSC, delta=%+d)", delta_px);
    return ESP_OK;
}

void g3k_fonts_release_old(void)
{
    if (!s_has_old) return;
    s_has_old = false;
    destroy_ttf(s_old_fonts.ui_xs);
    destroy_ttf(s_old_fonts.ui_sm);
    destroy_ttf(s_old_fonts.ui_md);
    destroy_ttf(s_old_fonts.ui_bold_sm);
    destroy_ttf(s_old_fonts.ui_bold_md);
    destroy_ttf(s_old_fonts.ui_lg);
    destroy_ttf(s_old_fonts.ui_xl);
    destroy_ttf(s_old_fonts.mono_sm);
    destroy_ttf(s_old_fonts.mono_md);
    destroy_ttf(s_old_fonts.cjk_sm);
    destroy_ttf(s_old_fonts.cjk_md);
    destroy_ttf(s_old_fonts.cjk_lg);
    memset(&s_old_fonts, 0, sizeof(s_old_fonts));
}

esp_err_t g3k_fonts_set_delta(int delta_px)
{
    /* Release any previously staged old fonts first */
    g3k_fonts_release_old();
    if (s_inited) {
        s_old_fonts = s_fonts;
        s_has_old = true;
    }
    s_delta_px = delta_px;
    build_fonts(delta_px);
    s_inited = true;
    ESP_LOGI(TAG, "TrueType font scale updated (delta=%+d)", delta_px);
    return ESP_OK;
}

const g3k_fonts_t *g3k_fonts_get(void)
{
    return &s_fonts;
}

int g3k_fonts_get_delta(void)
{
    return s_delta_px;
}

bool g3k_fonts_create_editor_set(g3k_editor_fonts_t *out, int zoom_delta)
{
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    int d = s_delta_px + zoom_delta;
    out->mono_px = (int)clamp_px(16 + d);

    out->cjk_sm     = make_ttf_raw(noto_cjk_ttf_start, noto_cjk_ttf_end, 15 + d,  64 * 1024, &lv_font_montserrat_16);
    out->cjk_md     = make_ttf_raw(noto_cjk_ttf_start, noto_cjk_ttf_end, 18 + d, 128 * 1024, &lv_font_montserrat_20);
    out->cjk_lg     = make_ttf_raw(noto_cjk_ttf_start, noto_cjk_ttf_end, 22 + d,  64 * 1024, &lv_font_montserrat_24);

    out->mono_sm    = make_ttf_raw(jetbrains_mono_ttf_start, jetbrains_mono_ttf_end, 14 + d, 32 * 1024, out->cjk_sm);
    out->mono_md    = make_ttf_raw(jetbrains_mono_ttf_start, jetbrains_mono_ttf_end, 16 + d, 48 * 1024, out->cjk_md);
    out->ui_md      = make_ttf_raw(inter_regular_ttf_start,  inter_regular_ttf_end,  18 + d, 48 * 1024, out->cjk_md);
    out->ui_bold_sm = make_ttf_raw(inter_semibold_ttf_start, inter_semibold_ttf_end, 15 + d, 32 * 1024, out->cjk_sm);
    out->ui_bold_md = make_ttf_raw(inter_semibold_ttf_start, inter_semibold_ttf_end, 18 + d, 32 * 1024, out->cjk_md);
    out->ui_lg      = make_ttf_raw(inter_semibold_ttf_start, inter_semibold_ttf_end, 22 + d, 32 * 1024, out->cjk_lg);
    return true;
}

void g3k_fonts_destroy_editor_set(g3k_editor_fonts_t *set)
{
    if (!set) return;
    destroy_ttf(set->mono_sm);
    destroy_ttf(set->mono_md);
    destroy_ttf(set->ui_md);
    destroy_ttf(set->ui_bold_sm);
    destroy_ttf(set->ui_bold_md);
    destroy_ttf(set->ui_lg);
    destroy_ttf(set->cjk_sm);
    destroy_ttf(set->cjk_md);
    destroy_ttf(set->cjk_lg);
    memset(set, 0, sizeof(*set));
}
