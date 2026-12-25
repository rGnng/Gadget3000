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
    s_fonts.cjk_sm = make_ttf_raw(noto_cjk_ttf_start, noto_cjk_ttf_end, 15 + delta_px, 128 * 1024, &lv_font_montserrat_16);
    s_fonts.cjk_md = make_ttf_raw(noto_cjk_ttf_start, noto_cjk_ttf_end, 18 + delta_px, 192 * 1024, &lv_font_montserrat_20);
    s_fonts.cjk_lg = make_ttf_raw(noto_cjk_ttf_start, noto_cjk_ttf_end, 22 + delta_px,  96 * 1024, &lv_font_montserrat_24);

    s_fonts.ui_xs      = make_ttf_raw(inter_regular_ttf_start,  inter_regular_ttf_end,  13 + delta_px, 32 * 1024, s_fonts.cjk_sm);
    s_fonts.ui_sm      = make_ttf_raw(inter_regular_ttf_start,  inter_regular_ttf_end,  15 + delta_px, 48 * 1024, s_fonts.cjk_sm);
    s_fonts.ui_md      = make_ttf_raw(inter_regular_ttf_start,  inter_regular_ttf_end,  18 + delta_px, 64 * 1024, s_fonts.cjk_md);
    s_fonts.ui_bold_sm = make_ttf_raw(inter_semibold_ttf_start, inter_semibold_ttf_end, 15 + delta_px, 48 * 1024, s_fonts.cjk_sm);
    s_fonts.ui_bold_md = make_ttf_raw(inter_semibold_ttf_start, inter_semibold_ttf_end, 18 + delta_px, 64 * 1024, s_fonts.cjk_md);
    s_fonts.ui_lg      = make_ttf_raw(inter_semibold_ttf_start, inter_semibold_ttf_end, 22 + delta_px, 64 * 1024, s_fonts.cjk_lg);
    s_fonts.ui_xl      = make_ttf_raw(inter_semibold_ttf_start, inter_semibold_ttf_end, 30 + delta_px, 64 * 1024, s_fonts.cjk_lg);

    s_fonts.mono_sm    = make_ttf_raw(jetbrains_mono_ttf_start, jetbrains_mono_ttf_end, 14 + delta_px, 48 * 1024, s_fonts.cjk_sm);
    s_fonts.mono_md    = make_ttf_raw(jetbrains_mono_ttf_start, jetbrains_mono_ttf_end, 16 + delta_px, 64 * 1024, s_fonts.cjk_md);

    s_fonts.sym_md     = &lv_font_montserrat_20;
    s_fonts.sym_lg     = &lv_font_montserrat_24;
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
