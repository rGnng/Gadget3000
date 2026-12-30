/* Real dictionary widgets and file reads. Control worker scheduling so a late
 * completion, user input, and a failed start can be tested deterministically. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "app_config.h"
#include "core/theme.c"

#undef G3K_DIR_DICT
#define G3K_DIR_DICT "."
#define ESP_LOGI(...)
#define heap_caps_malloc(n, caps) malloc(n)
#define TINFL_DECOMPRESS_MEM_TO_MEM_FAILED SIZE_MAX
#define tinfl_decompress_mem_to_mem(dst, size, src, len, flags) (memcpy(dst, src, len), (len))
#define pdPASS 1

static bool mounted = true, fail_start, locked;
static int starts, finishes, scans;
static void (*worker)(void *);
static void *argument;
#define xTaskCreatePinnedToCoreWithCaps(fn, name, stack, arg, ...) \
    (starts++, worker = fn, argument = arg, !fail_start)
#define vTaskDeleteWithCaps(task) finishes++
static void bsp_display_lock(unsigned timeout) { assert(!locked); locked = true; }
static void bsp_display_unlock(void);
#include "apps/app_dict.c"

static bool saw_index, saw_blocks, left;
static void bsp_display_unlock(void)
{
    assert(locked);
    if (s_hero_phon && s_load_state == LOAD_RUNNING) {
        const char *step = lv_label_get_text(s_hero_phon);
        if (strstr(step, "Loading index for Example")) saw_index = true;
        if (strstr(step, "Loading block table for Example")) saw_blocks = true;
    }
    locked = false;
}
bool hal_sdcard_is_mounted(void) { assert(!locked); scans++; return mounted; }
void hal_audio_play(hal_sfx_t sfx) {}
void ui_shell_open_app(g3k_app_id_t app) { left = app == G3K_APP_LAUNCHER; }
void ui_shell_open_ctx(const char *title, const g3k_ctx_item_t *items, size_t count) {}
void ui_shell_set_hints(const g3k_hint_t *hints, size_t count) {}
void ui_shell_set_custom_input(hal_key_intercept_cb_t key, g3k_text_commit_cb_t commit, void *ctx) {}
void ui_shell_clear_custom_input(void *ctx) {}
void g3k_state_lock(void) {}
void g3k_state_unlock(void) {}
g3k_state_t *g3k_state_get(void) { static g3k_state_t state; return &state; }
const g3k_fonts_t *g3k_fonts_get(void)
{
    static g3k_fonts_t f;
    f.ui_sm = f.ui_md = f.ui_xl = f.ui_bold_sm = f.mono_sm = f.mono_md = (lv_font_t *)LV_FONT_DEFAULT;
    return &f;
}
bool g3k_fonts_create_jp_set_from_buf(g3k_jp_fonts_t *out, uint8_t *buf, size_t sz)
{
    (void)out; (void)sz;
    free(buf);
    return false;
}
void g3k_fonts_destroy_jp_set(g3k_jp_fonts_t *set)
{
    (void)set;
}

static void make_book(void)
{
    g3k_dict_hdr_t h = {
        .magic = "G3KDICT1", .version = 1, .entry_count = 1, .block_count = 1,
        .short_name = "DEMO", .full_name = "Example", .offsets_off = sizeof(h)
    };
    g3k_dict_rec_hdr_t rec = {.key_len = 3, .title_len = 3, .text_len = 6};
    uint32_t offset = 0;
    h.index_off = h.offsets_off + sizeof(offset);
    h.blocks_tbl_off = h.index_off + sizeof(rec) + 6;
    h.blocks_data_off = h.blocks_tbl_off + sizeof(g3k_dict_blk_t);
    g3k_dict_blk_t block = {.file_off = h.blocks_data_off, .comp_len = 6, .raw_len = 6};
    FILE *fp = fopen("demo.g3kdict", "wb");
    assert(fp && fwrite(&h, sizeof(h), 1, fp) == 1 && fwrite(&offset, sizeof(offset), 1, fp) == 1);
    assert(fwrite(&rec, sizeof(rec), 1, fp) == 1 && fputs("catCat", fp) >= 0);
    assert(fwrite(&block, sizeof(block), 1, fp) == 1 && fputs("Animal", fp) >= 0 && !fclose(fp));
}

static unsigned flushes;

static void flush(lv_display_t *display, const lv_area_t *area, uint8_t *pixels)
{
    flushes++;
    lv_display_flush_ready(display);
}

static void open_dictionary(void)
{
    unsigned before = flushes;
    app_dict_create(lv_screen_active());
    assert(lv_timer_get_paused(s_search_tmr));
    lv_refr_now(NULL);
    assert(flushes > before && !lv_timer_get_paused(s_search_tmr));
}

static void leave(void)
{
    app_dict_destroy();
    lv_obj_clean(lv_screen_active());
}

int main(void)
{
    lv_init();
    lv_display_t *display = lv_display_create(1280, 720);
    static uint32_t pixels[1280 * 720];
    lv_display_set_buffers(display, pixels, NULL, sizeof(pixels), LV_DISPLAY_RENDER_MODE_FULL);
    lv_display_set_flush_cb(display, flush);
    g3k_theme_init(display);
    make_book();
    s_scope = 0;
    open_dictionary();
    assert(!scans && !starts && strstr(lv_label_get_text(s_hero_phon), "Scanning"));
    search_debounce_cb(NULL);
    assert(starts == 1 && !scans);
    dict_commit_cb("cat", NULL);
    dict_key_cb(LV_KEY_ENTER, 0, 0, NULL);
    search_debounce_cb(NULL);
    assert(!s_hit_n && starts == 1 && !strcmp(lv_label_get_text(s_lbl_query), "cat_"));
    worker(argument);
    assert(saw_index && saw_blocks && finishes == 1 && s_dict_n == 1);
    search_debounce_cb(NULL);
    assert(s_hit_n == 1 && !strcmp(lv_label_get_text(s_hero_title), "Cat"));
    /* Clear query -> Ready only on right pane, no left Ready label, no top-right count */
    dict_key_cb(LV_KEY_ESC, 0, 0, NULL);
    assert(!s_hit_n && !strcmp(lv_label_get_text(s_hero_phon), "Ready"));
    assert(!strcmp(lv_label_get_text(s_hero_dict), ""));
    assert(lv_obj_has_flag(s_lbl_empty, LV_OBJ_FLAG_HIDDEN));
    /* Sanitizer maps Wisdom EN-JA/JA-EN tofu symbols to supported glyphs and keeps \x0E/\x0F lang switches */
    char *san = sanitize_dict_text("\x0E" "ap\xEF\xBD\xA5ple \xC3\xA6\xCC\x81 \x0F\xE3\x80\x96\xE3\x80\x97\xE3\x80\x98\xE3\x80\x99\xE2\x87\xA8\xE2\x95\xB3\xE2\x89\x92\xE3\x80\x9C");
    assert(san && !strcmp(san, "\x0E" "ap\xC2\xB7ple \xC3\xA6 \x0F[][]\xE2\x86\x92\xC3\x97\xE2\x89\x88~"));
    free(san);
    leave();

    open_dictionary();
    search_debounce_cb(NULL);
    void *old = argument;
    dict_key_cb(LV_KEY_ESC, 0, 0, NULL);
    assert(left);
    leave();
    open_dictionary();
    search_debounce_cb(NULL);
    worker(old);
    assert(!s_dicts && s_load_state == LOAD_RUNNING);
    worker(argument);
    assert(s_dict_n == 1 && finishes == 3);
    leave();

    assert(!remove("demo.g3kdict"));
    open_dictionary();
    search_debounce_cb(NULL);
    worker(argument);
    search_debounce_cb(NULL);
    assert(!s_dict_n && strstr(lv_label_get_text(s_hero_phon), "No dictionary files"));
    leave();
    fail_start = true;
    open_dictionary();
    search_debounce_cb(NULL);
    assert(strstr(lv_label_get_text(s_hero_phon), "Could not start"));
    leave();
    puts("Dictionary first frame, progress, deferred search, exit, reopen and errors passed");
}
