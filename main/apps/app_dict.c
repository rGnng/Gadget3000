#include "apps/app_dict.h"
#include "core/fonts.h"
#include "core/theme.h"
#include "ui/ui_shell.h"
#include "hal/hal_sdcard.h"
#include "hal/hal_audio.h"
#include "hal/hal_input.h"
#include "app_config.h"

#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "bsp/esp-bsp.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "miniz.h"

static const char *TAG = "app_dict";

#define DICT_MAX_FILES    12
#define DICT_MAX_RESULTS  48
#define DICT_BLOCK_MAX    (64 * 1024)
#define DICT_VIS_ROWS     14
#define DICT_ROW_H        42
#define DICT_DEF_SLOTS    18
#define DICT_MAX_LINES    180
#define DICT_QUERY_MAX    96
#define DICT_SEARCH_COOLDOWN_MS 220
#define DICT_BLK_FLAG_JA  0x80000000U
#define DICT_BLK_IDX_MASK 0x7FFFFFFFU
#define DICT_MARK_JA      '\x0E'
#define DICT_MARK_ZH      '\x0F'
#define DICT_JP_FONT_PATH G3K_DIR_FONTS "/NotoSansJP-Subset.ttf"

typedef struct __attribute__((packed)) {
    char     magic[8];
    uint32_t version;
    uint32_t entry_count;
    uint32_t block_count;
    uint32_t offsets_off;
    uint32_t index_off;
    uint32_t blocks_tbl_off;
    uint32_t blocks_data_off;
    char     short_name[16];
    char     full_name[64];
    uint8_t  reserved[12];
} g3k_dict_hdr_t;

typedef struct __attribute__((packed)) {
    uint32_t file_off;
    uint32_t comp_len;
    uint32_t raw_len;
} g3k_dict_blk_t;

typedef struct __attribute__((packed)) {
    uint32_t block_idx;
    uint32_t text_off;
    uint16_t text_len;
    uint8_t  key_len;
    uint8_t  title_len;
} g3k_dict_rec_hdr_t;

typedef struct {
    char            path[256];
    g3k_dict_hdr_t  hdr;
    uint32_t       *offsets;      /* PSRAM cache of entry_off[entry_count] */
    g3k_dict_blk_t *blocks;       /* PSRAM cache of block descriptors */
    uint32_t        cached_blk_i;
    uint8_t        *cached_blk;   /* Decompressed last block */
    uint32_t        cached_blk_len;
} dict_handle_t;

typedef struct {
    int      dict_idx;
    uint32_t entry_idx;
    uint32_t block_idx;
    uint32_t text_off;
    uint16_t text_len;
    bool     is_ja;
    char     title[96];
} dict_hit_t;

typedef enum {
    LINE_BODY = 0,
    LINE_POS,       /* Part of speech / major section */
    LINE_SENSE,     /* Numbered or bulleted definition */
    LINE_EXAMPLE,   /* Example sentence / quote */
    LINE_META,      /* Origin / Phrases / Usage */
} dict_line_kind_t;

typedef struct {
    char            *text;
    dict_line_kind_t kind;
    bool             start_ja;
} dict_line_t;

typedef struct {
    dict_handle_t *dicts;
    int            count;
    int            refs;
} dict_pack_t;

static dict_pack_t   *s_pack     = NULL;
static dict_handle_t *s_dicts    = NULL;
static int            s_dict_n   = 0;
static int            s_scope    = -1; /* -1 = All, 0..s_dict_n-1 = single dict */

/* Accessed only under the display lock. Each app lifetime owns a distinct load. */
static enum { LOAD_PENDING, LOAD_RUNNING, LOAD_READY } s_load_state;
static uint32_t          s_load_id;
static volatile uint32_t s_search_gen;
static bool              s_search_busy;
static uint32_t          s_search_due_ms;
static const char       *s_load_error;
static int               s_skipped;

static char           s_query[DICT_QUERY_MAX];
static dict_hit_t     s_hits[DICT_MAX_RESULTS];
static int            s_hit_n    = 0;
static int            s_sel      = 0;
static int            s_list_top = 0;

/* Parsed definition buffer (PSRAM) */
static char          *s_def_buf     = NULL;
static char           s_def_phon[256];
static bool           s_def_phon_ja = false;
static dict_line_t    s_lines[DICT_MAX_LINES];
static int            s_line_n      = 0;
static int            s_def_top     = 0;

/* Optional on-demand SD Japanese font set (NotoSansJP-Subset.ttf in PSRAM) */
static g3k_jp_fonts_t s_jp_fonts;
static bool           s_has_jp_fonts = false;

/* Fixed-slot UI widgets (zero dynamic create/delete on scroll/search) */
static lv_obj_t   *s_root           = NULL;
static lv_obj_t   *s_lbl_query      = NULL;
static lv_obj_t   *s_lbl_scope      = NULL;
static lv_obj_t   *s_lbl_empty      = NULL;
static lv_obj_t   *s_list_thumb     = NULL;
static lv_obj_t   *s_row_box[DICT_VIS_ROWS];
static lv_obj_t   *s_row_bar[DICT_VIS_ROWS];
static lv_obj_t   *s_row_title[DICT_VIS_ROWS];
static lv_obj_t   *s_row_tag[DICT_VIS_ROWS];

static lv_obj_t   *s_hero_title     = NULL;
static lv_obj_t   *s_hero_dict      = NULL;
static lv_obj_t   *s_hero_pos       = NULL;
static lv_obj_t   *s_hero_phon      = NULL;
static lv_obj_t   *s_def_body       = NULL;
static lv_obj_t   *s_def_thumb      = NULL;
static lv_obj_t   *s_def_slot[DICT_DEF_SLOTS];

static lv_timer_t *s_search_tmr     = NULL;
static bool        s_search_dirty   = false;

static void *ps_alloc(size_t sz)
{
    void *p = heap_caps_malloc(sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p) p = malloc(sz);
    return p;
}

static void free_dicts(dict_handle_t *dicts, int count)
{
    for (int i = 0; i < count; i++) {
        free(dicts[i].offsets);
        free(dicts[i].blocks);
        free(dicts[i].cached_blk);
    }
    free(dicts);
}

static void pack_release_locked(dict_pack_t *pack)
{
    if (!pack) return;
    if (--pack->refs <= 0) {
        free_dicts(pack->dicts, pack->count);
        free(pack);
    }
}

static int cmp_str(const void *a, const void *b)
{
    return strcmp((const char *)a, (const char *)b);
}

/* Only hold the display lock while publishing progress. A closed or rebuilt
 * Dictionary screen no longer owns this worker, even if it reuses the widgets. */
static bool show_load_step(uint32_t id, int current, int total, const char *step, const char *name)
{
    bsp_display_lock(0);
    bool active = id == s_load_id && s_root;
    if (active) {
        lv_label_set_text_fmt(s_hero_dict, "%d / %d", current, total);
        lv_label_set_text_fmt(s_hero_phon, "%s %s...", step, name);
    }
    bsp_display_unlock();
    return active;
}

static void load_dicts_task(void *arg)
{
    uint32_t id = (uint32_t)(uintptr_t)arg;
    dict_handle_t *dicts = NULL;
    uint8_t *jp_ttf_buf = NULL;
    size_t   jp_ttf_sz  = 0;
    int n = 0, loaded = 0;
    const char *error = "No dictionary files in " G3K_DIR_DICT "/";
    char names[DICT_MAX_FILES][96];

    if (!hal_sdcard_is_mounted()) {
        error = "SD card unavailable";
        goto finish;
    }
    DIR *d = opendir(G3K_DIR_DICT);
    if (!d) {
        error = "Cannot open " G3K_DIR_DICT "/";
        goto finish;
    }
    struct dirent *ent;
    while (n < DICT_MAX_FILES && (ent = readdir(d)) != NULL) {
        size_t l = strlen(ent->d_name);
        if (l > 8 && l < sizeof(names[0]) && strcasecmp(ent->d_name + l - 8, ".g3kdict") == 0) {
            memcpy(names[n++], ent->d_name, l + 1);
        }
    }
    closedir(d);
    if (!n) goto finish;

    qsort(names, (size_t)n, sizeof(names[0]), cmp_str);
    dicts = calloc((size_t)n, sizeof(*dicts));
    if (!dicts) {
        error = "Not enough memory to load dictionaries";
        goto finish;
    }

    error = "Could not read the dictionary files";
    for (int i = 0; i < n; i++) {
        if (!show_load_step(id, i + 1, n, "Opening", names[i])) break;
        char path[256];
        snprintf(path, sizeof(path), G3K_DIR_DICT "/%.*s", (int)sizeof(names[i]) - 1, names[i]);
        FILE *fp = fopen(path, "rb");
        if (!fp) continue;
        g3k_dict_hdr_t hdr;
        if (fread(&hdr, 1, sizeof(hdr), fp) != sizeof(hdr) ||
            memcmp(hdr.magic, "G3KDICT1", 8) != 0 || !hdr.entry_count || !hdr.block_count ||
            hdr.entry_count > SIZE_MAX / sizeof(uint32_t) ||
            hdr.block_count > SIZE_MAX / sizeof(g3k_dict_blk_t)) {
            fclose(fp);
            continue;
        }
        hdr.short_name[sizeof(hdr.short_name) - 1] = '\0';
        hdr.full_name[sizeof(hdr.full_name) - 1] = '\0';
        const char *name = hdr.full_name[0] ? hdr.full_name : names[i];
        if (!show_load_step(id, i + 1, n, "Loading index for", name)) {
            fclose(fp);
            break;
        }
        uint32_t *offs = ps_alloc((size_t)hdr.entry_count * sizeof(*offs));
        g3k_dict_blk_t *blks = ps_alloc((size_t)hdr.block_count * sizeof(*blks));
        if (!offs || !blks) {
            error = "Not enough memory to load dictionaries";
            free(offs); free(blks); fclose(fp);
            continue;
        }
        bool ok = fseek(fp, (long)hdr.offsets_off, SEEK_SET) == 0 &&
                  fread(offs, sizeof(*offs), hdr.entry_count, fp) == hdr.entry_count &&
                  show_load_step(id, i + 1, n, "Loading block table for", name) &&
                  fseek(fp, (long)hdr.blocks_tbl_off, SEEK_SET) == 0 &&
                  fread(blks, sizeof(*blks), hdr.block_count, fp) == hdr.block_count;
        fclose(fp);
        if (!ok) {
            free(offs);
            free(blks);
            continue;
        }

        dict_handle_t *dh = &dicts[loaded++];
        snprintf(dh->path, sizeof(dh->path), "%s", path);
        dh->hdr          = hdr;
        dh->offsets      = offs;
        dh->blocks       = blks;
        dh->cached_blk_i = UINT32_MAX;
        ESP_LOGI(TAG, "Opened dict '%s' (%s): %lu entries",
                 hdr.short_name, hdr.full_name, (unsigned long)hdr.entry_count);
    }

    if (loaded > 0 && hal_sdcard_is_mounted()) {
        FILE *jfp = fopen(DICT_JP_FONT_PATH, "rb");
        if (jfp) {
            if (fseek(jfp, 0, SEEK_END) == 0) {
                long fsz = ftell(jfp);
                if (fsz > 1024 && fsz < 8 * 1024 * 1024 && fseek(jfp, 0, SEEK_SET) == 0) {
                    uint8_t *tb = ps_alloc((size_t)fsz);
                    if (tb) {
                        if (fread(tb, 1, (size_t)fsz, jfp) == (size_t)fsz) {
                            jp_ttf_buf = tb;
                            jp_ttf_sz  = (size_t)fsz;
                        } else {
                            free(tb);
                        }
                    }
                }
            }
            fclose(jfp);
        }
    }

finish: ;
    /* Publish a complete set. Leave searches to the normal UI timer. */
    dict_pack_t *pack = (dicts && loaded > 0) ? calloc(1, sizeof(*pack)) : NULL;
    if (pack) {
        pack->dicts = dicts;
        pack->count = loaded;
        pack->refs  = 1;
    }
    bsp_display_lock(0);
    if (id == s_load_id && s_root) {
        if (s_has_jp_fonts) {
            g3k_fonts_destroy_jp_set(&s_jp_fonts);
            s_has_jp_fonts = false;
        }
        if (jp_ttf_buf && jp_ttf_sz > 0) {
            s_has_jp_fonts = g3k_fonts_create_jp_set_from_buf(&s_jp_fonts, jp_ttf_buf, jp_ttf_sz);
            jp_ttf_buf = NULL;
            jp_ttf_sz  = 0;
        }
        pack_release_locked(s_pack);
        s_pack = pack;
        s_dicts = pack ? pack->dicts : NULL;
        s_dict_n = pack ? pack->count : 0;
        s_skipped = n - s_dict_n;
        if (s_scope >= s_dict_n) s_scope = -1;
        s_load_error = s_dict_n ? NULL : error;
        s_load_state = LOAD_READY;
        s_search_dirty = true;
        s_search_due_ms = lv_tick_get();
        pack = NULL;
        dicts = NULL;
        loaded = 0;
    }
    bsp_display_unlock();
    free(jp_ttf_buf);
    if (pack) {
        free_dicts(pack->dicts, pack->count);
        free(pack);
    } else {
        free_dicts(dicts, loaded);
    }
    vTaskDeleteWithCaps(NULL);
}

/* Normalize query to match sorted search keys */
static void normalize_query(const char *src, char *dst, size_t dst_sz)
{
    size_t w = 0;
    bool prev_sp = true;
    for (const unsigned char *p = (const unsigned char *)src; *p && w + 1 < dst_sz; p++) {
        unsigned char c = *p;
        if (c == '\'' || c == 0x92) continue;
        if (c < 0x80) {
            if (isalnum(c)) {
                dst[w++] = (char)tolower(c);
                prev_sp = false;
            } else if (!prev_sp) {
                dst[w++] = ' ';
                prev_sp = true;
            }
        } else {
            dst[w++] = (char)c;
            prev_sp = false;
        }
    }
    while (w > 0 && dst[w - 1] == ' ') w--;
    dst[w] = '\0';
}

static bool read_entry_meta(FILE *fp, const dict_handle_t *dh, uint32_t idx, g3k_dict_rec_hdr_t *rh,
                            char *key_out, size_t key_sz, char *title_out, size_t title_sz)
{
    if (!fp || !dh || idx >= dh->hdr.entry_count) return false;
    uint32_t pos = dh->hdr.index_off + dh->offsets[idx];
    if (fseek(fp, (long)pos, SEEK_SET) != 0) return false;
    if (fread(rh, 1, sizeof(*rh), fp) != sizeof(*rh)) return false;

    uint8_t buf[512];
    size_t need = (size_t)rh->key_len + (size_t)rh->title_len;
    if (need > sizeof(buf)) return false;
    if (fread(buf, 1, need, fp) != need) return false;

    if (key_out && key_sz > 0) {
        size_t n = rh->key_len < key_sz - 1 ? rh->key_len : key_sz - 1;
        memcpy(key_out, buf, n);
        key_out[n] = '\0';
    }
    if (title_out && title_sz > 0) {
        size_t n = rh->title_len < title_sz - 1 ? rh->title_len : title_sz - 1;
        memcpy(title_out, buf + rh->key_len, n);
        title_out[n] = '\0';
        for (size_t i = 0; i < n; i++) {
            if (title_out[i] == '\r' || title_out[i] == '\n') title_out[i] = ' ';
        }
    }
    return true;
}

static uint32_t lower_bound_key(FILE *fp, const dict_handle_t *dh, const char *q)
{
    uint32_t lo = 0, hi = dh->hdr.entry_count;
    char kbuf[256];
    g3k_dict_rec_hdr_t rh;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (!read_entry_meta(fp, dh, mid, &rh, kbuf, sizeof(kbuf), NULL, 0)) break;
        if (strcmp(kbuf, q) < 0) lo = mid + 1;
        else                     hi = mid;
    }
    return lo;
}

/* Thread-safe uncached block read for background search pre-loading (never mutates dh->cached_blk) */
static char *load_definition_text_uncached(const dict_handle_t *dicts, int dict_n, const dict_hit_t *hit)
{
    if (!dicts || !hit || hit->dict_idx < 0 || hit->dict_idx >= dict_n) return NULL;
    const dict_handle_t *dh = &dicts[hit->dict_idx];
    if (hit->block_idx >= dh->hdr.block_count) return NULL;
    g3k_dict_blk_t b = dh->blocks[hit->block_idx];
    if (b.raw_len == 0 || b.raw_len > DICT_BLOCK_MAX || b.comp_len == 0) return NULL;
    FILE *fp = fopen(dh->path, "rb");
    if (!fp) return NULL;
    uint8_t *comp = ps_alloc(b.comp_len);
    uint8_t *raw  = ps_alloc(b.raw_len);
    if (!comp || !raw) { free(comp); free(raw); fclose(fp); return NULL; }
    fseek(fp, (long)b.file_off, SEEK_SET);
    bool rd_ok = (fread(comp, 1, b.comp_len, fp) == b.comp_len);
    fclose(fp);
    if (!rd_ok) { free(comp); free(raw); return NULL; }
    size_t got = tinfl_decompress_mem_to_mem(raw, b.raw_len, comp, b.comp_len,
                                             TINFL_FLAG_PARSE_ZLIB_HEADER);
    free(comp);
    if (got == TINFL_DECOMPRESS_MEM_TO_MEM_FAILED || hit->text_off + hit->text_len > got) {
        free(raw);
        return NULL;
    }
    char *out = ps_alloc((size_t)hit->text_len + 1);
    if (!out) { free(raw); return NULL; }
    memcpy(out, raw + hit->text_off, hit->text_len);
    out[hit->text_len] = '\0';
    free(raw);
    return out;
}

static char *load_definition_text(const dict_hit_t *hit)
{
    if (!hit || hit->dict_idx < 0 || hit->dict_idx >= s_dict_n) return NULL;
    dict_handle_t *dh = &s_dicts[hit->dict_idx];
    if (hit->block_idx >= dh->hdr.block_count) return NULL;

    if (dh->cached_blk_i != hit->block_idx || !dh->cached_blk) {
        g3k_dict_blk_t b = dh->blocks[hit->block_idx];
        if (b.raw_len == 0 || b.raw_len > DICT_BLOCK_MAX || b.comp_len == 0) return NULL;
        FILE *fp = fopen(dh->path, "rb");
        if (!fp) return NULL;
        uint8_t *comp = ps_alloc(b.comp_len);
        uint8_t *raw  = ps_alloc(b.raw_len);
        if (!comp || !raw) { free(comp); free(raw); fclose(fp); return NULL; }

        fseek(fp, (long)b.file_off, SEEK_SET);
        bool rd_ok = (fread(comp, 1, b.comp_len, fp) == b.comp_len);
        fclose(fp);
        if (!rd_ok) {
            free(comp); free(raw); return NULL;
        }
        size_t got = tinfl_decompress_mem_to_mem(raw, b.raw_len, comp, b.comp_len,
                                                 TINFL_FLAG_PARSE_ZLIB_HEADER);
        free(comp);
        if (got == TINFL_DECOMPRESS_MEM_TO_MEM_FAILED) {
            free(raw);
            return NULL;
        }
        free(dh->cached_blk);
        dh->cached_blk     = raw;
        dh->cached_blk_i   = hit->block_idx;
        dh->cached_blk_len = (uint32_t)got;
    }

    if (hit->text_off + hit->text_len > dh->cached_blk_len) return NULL;
    char *out = ps_alloc((size_t)hit->text_len + 1);
    if (!out) return NULL;
    memcpy(out, dh->cached_blk + hit->text_off, hit->text_len);
    out[hit->text_len] = '\0';
    return out;
}

/* ==================== TYPOGRAPHY LINE CLASSIFIER ==================== */
static bool starts_with_word(const char *s, const char *w)
{
    size_t n = strlen(w);
    if (strncasecmp(s, w, n) != 0) return false;
    char nxt = s[n];
    return nxt == '\0' || nxt == ' ' || nxt == '(' || nxt == '[' || nxt == ',' || nxt == ';';
}

static bool is_circled_num(const char *s)
{
    /* UTF-8 ①..⑳ = E2 91 A0 .. E2 91 B3 */
    const unsigned char *u = (const unsigned char *)s;
    return u[0] == 0xE2 && u[1] == 0x91 && u[2] >= 0xA0 && u[2] <= 0xB3;
}

/* Sanitize UTF-8 dictionary text in-place/into new buffer to eliminate missing-glyph tofu boxes:
 * - Replace ▸ (U+25B8), fullwidth punctuation (．｟｠︱＋－％＝), ─ (U+2500), ⋯ (U+22EF), ≡ (U+2261)
 * - Convert circled numbers ⑩..⑳ (U+2469..2473), ➊..➓ (U+278A..2793), ㊀..㊉ (U+3280..3289)
 * - Normalize special Unicode whitespace (NBSP, thin/hair/ideographic space) to ASCII space
 * - Strip combining tie bars / soft hyphens that TinyTTF draws as boxes */
static char *sanitize_dict_text(const char *src)
{
    size_t slen = strlen(src);
    char *dst = ps_alloc(slen * 2 + 16);
    if (!dst) return NULL;
    size_t w = 0;
    const unsigned char *p = (const unsigned char *)src;
    while (*p) {
        uint32_t cp = 0;
        size_t clen = 1;
        if (*p < 0x80) {
            cp = *p;
        } else if ((*p & 0xE0) == 0xC0 && p[1]) {
            cp = ((uint32_t)(p[0] & 0x1F) << 6) | (p[1] & 0x3F);
            clen = 2;
        } else if ((*p & 0xF0) == 0xE0 && p[1] && p[2]) {
            cp = ((uint32_t)(p[0] & 0x0F) << 12) | ((uint32_t)(p[1] & 0x3F) << 6) | (p[2] & 0x3F);
            clen = 3;
        } else if ((*p & 0xF8) == 0xF0 && p[1] && p[2] && p[3]) {
            cp = ((uint32_t)(p[0] & 0x07) << 18) | ((uint32_t)(p[1] & 0x3F) << 12) |
                 ((uint32_t)(p[2] & 0x3F) << 6) | (p[3] & 0x3F);
            clen = 4;
        } else {
            p++;
            continue;
        }

        if (cp == 0x00AD || cp == 0x0300 || cp == 0x0301 ||
            cp == 0x035D || cp == 0x035E || cp == 0x0361 ||
            cp == 0x0331 || cp == 0x0329 || cp == 0x200B || cp == 0xFEFF) {
            /* Strip invisible / unsupported combining marks (TinyTTF lacks GPOS positioning) */
        } else if (cp == 0x00A0 || (cp >= 0x2000 && cp <= 0x200A) || cp == 0x202F || cp == 0x3000) {
            dst[w++] = ' ';
        } else if (cp == 0x25B8) {
            /* Keep a marker ASCII prefix '>\t' so classify_line sees example, then strip on display */
            dst[w++] = '\x1F';
        } else if (cp == 0xFF65) {
            /* Halfwidth katakana middle dot (･) -> Inter middle dot (·, U+00B7) */
            dst[w++] = (char)0xC2; dst[w++] = (char)0xB7;
        } else if (cp == 0x3016 || cp == 0x3018) {
            /* White lenticular / tortoise shell left brackets (〖 / 〘) -> [ */
            dst[w++] = '[';
        } else if (cp == 0x3017 || cp == 0x3019) {
            /* White lenticular / tortoise shell right brackets (〗 / 〙) -> ] */
            dst[w++] = ']';
        } else if (cp == 0x21E8) {
            /* Rightwards white arrow (⇨) -> Inter arrow (→, U+2192) */
            dst[w++] = (char)0xE2; dst[w++] = (char)0x86; dst[w++] = (char)0x92;
        } else if (cp == 0x2573) {
            /* Box drawings diagonal cross (╳) -> multiplication sign (×, U+00D7) */
            dst[w++] = (char)0xC3; dst[w++] = (char)0x97;
        } else if (cp == 0x2252) {
            /* Approximately equal (≒) -> Inter approx (≈, U+2248) */
            dst[w++] = (char)0xE2; dst[w++] = (char)0x89; dst[w++] = (char)0x88;
        } else if (cp == 0x301C) {
            /* Wave dash (〜) -> ~ */
            dst[w++] = '~';
        } else if (cp == 0xFF0E) {
            dst[w++] = '.';
        } else if (cp == 0xFF5F) {
            dst[w++] = '(';
        } else if (cp == 0xFF60) {
            dst[w++] = ')';
        } else if (cp == 0xFE31) {
            dst[w++] = '|';
        } else if (cp == 0x2500) {
            dst[w++] = '-';
        } else if (cp == 0x22EF) {
            dst[w++] = '.'; dst[w++] = '.'; dst[w++] = '.';
        } else if (cp == 0x2261) {
            dst[w++] = '=';
        } else if (cp >= 0xFF01 && cp <= 0xFF5E && cp != 0xFF0C && cp != 0xFF08 && cp != 0xFF09 &&
                   cp != 0xFF1A && cp != 0xFF1B && cp != 0xFF1F && cp != 0xFF01 && cp != 0xFF5E) {
            /* Fullwidth ASCII digits/letters/operators -> standard ASCII */
            dst[w++] = (char)(cp - 0xFEE0);
        } else if (cp >= 0x2469 && cp <= 0x2473) {
            /* ⑩..⑳ -> (10)..(20) */
            w += (size_t)snprintf(dst + w, 8, "(%u)", (unsigned)(cp - 0x2460 + 1));
        } else if (cp >= 0x3251 && cp <= 0x325F) {
            /* ㉑..㉟ -> (21)..(35) */
            w += (size_t)snprintf(dst + w, 8, "(%u)", (unsigned)(cp - 0x3251 + 21));
        } else if (cp >= 0x278A && cp <= 0x2793) {
            /* ➊..➓ -> (1)..(10) */
            w += (size_t)snprintf(dst + w, 8, "(%u)", (unsigned)(cp - 0x278A + 1));
        } else if (cp >= 0x3280 && cp <= 0x3289) {
            /* ㊀..㊉ -> (1)..(10) */
            w += (size_t)snprintf(dst + w, 8, "(%u)", (unsigned)(cp - 0x3280 + 1));
        } else {
            memcpy(dst + w, p, clen);
            w += clen;
        }
        p += clen;
    }
    dst[w] = '\0';
    return dst;
}

static dict_line_kind_t classify_line(const char *s, bool prev_ended_colon)
{
    while (*s == DICT_MARK_JA || *s == DICT_MARK_ZH || *s == ' ') s++;
    const unsigned char *u = (const unsigned char *)s;
    /* Meta sections */
    if (starts_with_word(s, "ORIGIN") || starts_with_word(s, "PHRASES") ||
        starts_with_word(s, "DERIVATIVES") || starts_with_word(s, "USAGE") ||
        starts_with_word(s, "NOTE") || starts_with_word(s, "SYNONYMS")) {
        return LINE_META;
    }
    /* Part of speech headers */
    if ((s[0] >= 'A' && s[0] <= 'G' && s[1] == '.' && s[2] == ' ') ||
        starts_with_word(s, "noun") || starts_with_word(s, "verb") ||
        starts_with_word(s, "adjective") || starts_with_word(s, "adverb") ||
        starts_with_word(s, "exclamation") || starts_with_word(s, "preposition") ||
        starts_with_word(s, "conjunction") || starts_with_word(s, "pronoun") ||
        starts_with_word(s, "determiner") || starts_with_word(s, "abbreviation") ||
        starts_with_word(s, "prefix") || starts_with_word(s, "suffix") ||
        starts_with_word(s, "idiom")) {
        return LINE_POS;
    }
    /* Example markers: \x1F (sanitized ▸), “quote”, or Chinese examples with " | " */
    if (s[0] == '\x1F' ||
        (u[0] == 0xE2 && u[1] == 0x80 && u[2] == 0x9C) ||
        strstr(s, " | ") != NULL) {
        return LINE_EXAMPLE;
    }
    /* Numbered or bulleted senses: ①.., • (E2 80 A2), "(10)", "1 ", "1." or "1動詞" */
    if (is_circled_num(s) ||
        (u[0] == 0xE2 && u[1] == 0x80 && u[2] == 0xA2) ||
        (s[0] == '(' && isdigit((unsigned char)s[1])) ||
        (isdigit((unsigned char)s[0]) &&
         (s[1] == ' ' || s[1] == '.' || ((unsigned char)s[1] >= 0x80) ||
          (isdigit((unsigned char)s[1]) && (s[2] == ' ' || s[2] == '.' || (unsigned char)s[2] >= 0x80))))) {
        return LINE_SENSE;
    }
    if (prev_ended_colon) {
        return LINE_EXAMPLE;
    }
    return LINE_BODY;
}

static void copy_strip_lang_marks(const char *src, char *dst, size_t dst_sz, bool *io_ja)
{
    size_t w = 0;
    bool ja = io_ja ? *io_ja : false;
    bool saw_text = false;
    bool first_ja = ja;
    for (const char *p = src; *p && w + 1 < dst_sz; p++) {
        if (*p == DICT_MARK_JA) { ja = true; continue; }
        if (*p == DICT_MARK_ZH) { ja = false; continue; }
        if (*p == '\x1F') continue;
        if (!saw_text && *p != ' ' && *p != '\t') {
            first_ja = ja;
            saw_text = true;
        }
        dst[w++] = *p;
    }
    dst[w] = '\0';
    if (io_ja) *io_ja = saw_text ? first_ja : ja;
}

static bool advance_lang_state(const char *s, bool cur_ja)
{
    for (const char *p = s; *p; p++) {
        if (*p == DICT_MARK_JA) cur_ja = true;
        else if (*p == DICT_MARK_ZH) cur_ja = false;
    }
    return cur_ja;
}

static void parse_sanitized_entry(const dict_hit_t *hit, char *sanitized_buf)
{
    free(s_def_buf);
    s_def_buf     = NULL;
    s_line_n      = 0;
    s_def_top     = 0;
    s_def_phon[0] = '\0';
    s_def_phon_ja = false;

    if (!hit || !sanitized_buf) {
        free(sanitized_buf);
        return;
    }
    s_def_buf = sanitized_buf;
    char *raw = sanitized_buf;

    /* Split in-place by '\n' */
    char *raw_lines[DICT_MAX_LINES + 4];
    int rn = 0;
    char *p = raw;
    while (*p && rn < DICT_MAX_LINES + 4) {
        char *nl = strchr(p, '\n');
        if (nl) *nl = '\0';
        while (*p == ' ' || *p == '\t') p++;
        if (*p) raw_lines[rn++] = p;
        if (!nl) break;
        p = nl + 1;
    }

    bool cur_ja = hit->is_ja;
    int start_idx = 0;
    if (rn > 0) {
        /* Line 0 is almost always headword + pronunciation/pinyin/kana */
        const char *l0 = raw_lines[0];
        bool l0_ja = cur_ja;
        while (*l0 == DICT_MARK_JA || *l0 == DICT_MARK_ZH || *l0 == ' ') {
            if (*l0 == DICT_MARK_JA) l0_ja = true;
            else if (*l0 == DICT_MARK_ZH) l0_ja = false;
            l0++;
        }
        size_t tlen = strlen(hit->title);
        if (tlen > 0 && strncasecmp(l0, hit->title, tlen) == 0) {
            const char *rest = l0 + tlen;
            while (*rest == ' ' || *rest == '\t') rest++;
            bool phon_ja = l0_ja;
            copy_strip_lang_marks(rest, s_def_phon, sizeof(s_def_phon), &phon_ja);
            s_def_phon_ja = phon_ja;
            cur_ja = advance_lang_state(raw_lines[0], cur_ja);
            start_idx = 1;
        } else if (strstr(l0, "【") || strstr(l0, "|")) {
            bool phon_ja = l0_ja;
            copy_strip_lang_marks(l0, s_def_phon, sizeof(s_def_phon), &phon_ja);
            s_def_phon_ja = phon_ja;
            cur_ja = advance_lang_state(raw_lines[0], cur_ja);
            start_idx = 1;
        }
    }

    bool prev_colon = false;
    for (int i = start_idx; i < rn && s_line_n < DICT_MAX_LINES; i++) {
        char *ln = raw_lines[i];
        bool line_start_ja = cur_ja;
        /* Merge orphan circled marker line like "①" with the following line */
        const char *ln_vis = ln;
        while (*ln_vis == DICT_MARK_JA || *ln_vis == DICT_MARK_ZH) ln_vis++;
        if (is_circled_num(ln_vis) && ln_vis[3] == '\0' && i + 1 < rn) {
            char *nxt = raw_lines[i + 1];
            if (nxt > ln_vis + 3 && (size_t)(nxt - (ln_vis + 3)) <= 4) {
                memset((char *)(ln_vis + 3), ' ', (size_t)(nxt - (ln_vis + 3)));
                i++;
            }
        }
        dict_line_kind_t k = classify_line(ln, prev_colon);
        /* Strip \x1F example markers in-place while preserving \x0E/\x0F lang switches */
        char *dst_p = ln;
        bool has_visible = false;
        bool seen_vis = false;
        for (char *q = ln; *q; q++) {
            if (*q == '\x1F') {
                if (seen_vis) *dst_p++ = ' ';
                continue;
            }
            if (*q == DICT_MARK_JA) {
                cur_ja = true;
                *dst_p++ = *q;
                continue;
            }
            if (*q == DICT_MARK_ZH) {
                cur_ja = false;
                *dst_p++ = *q;
                continue;
            }
            if (!seen_vis && *q == ' ') continue;
            seen_vis = true;
            has_visible = true;
            *dst_p++ = *q;
        }
        *dst_p = '\0';
        if (!has_visible) continue;

        s_lines[s_line_n].text     = ln;
        s_lines[s_line_n].kind     = k;
        s_lines[s_line_n].start_ja = line_start_ja;
        s_line_n++;

        size_t ll = strlen(ln);
        while (ll > 0 && (ln[ll - 1] == DICT_MARK_JA || ln[ll - 1] == DICT_MARK_ZH)) ll--;
        prev_colon = (ll > 0 && ln[ll - 1] == ':');
    }
}

static void parse_current_entry(void)
{
    if (s_hit_n == 0 || s_sel < 0 || s_sel >= s_hit_n) {
        parse_sanitized_entry(NULL, NULL);
        return;
    }
    const dict_hit_t *hit = &s_hits[s_sel];
    char *raw0 = load_definition_text(hit);
    if (!raw0) {
        parse_sanitized_entry(NULL, NULL);
        return;
    }
    char *raw = sanitize_dict_text(raw0);
    free(raw0);
    parse_sanitized_entry(hit, raw);
}

/* ==================== RENDERING (ZERO DYNAMIC ALLOC) ==================== */
static void update_query_bar(void)
{
    if (s_lbl_query) {
        if (s_query[0]) {
            char disp[DICT_QUERY_MAX + 8];
            snprintf(disp, sizeof(disp), "%s_", s_query);
            lv_label_set_text(s_lbl_query, disp);
            lv_obj_set_style_text_color(s_lbl_query, G3K_COL_TEXT, 0);
        } else {
            lv_label_set_text(s_lbl_query, "Search...");
            lv_obj_set_style_text_color(s_lbl_query, G3K_COL_TEXT_DIM, 0);
        }
    }
    if (s_lbl_scope) {
        if (s_load_state != LOAD_READY) {
            lv_label_set_text(s_lbl_scope, "...");
        } else if (s_scope < 0) {
            char b[24];
            snprintf(b, sizeof(b), "ALL %d", s_dict_n);
            lv_label_set_text(s_lbl_scope, b);
        } else {
            lv_label_set_text(s_lbl_scope, s_dicts[s_scope].hdr.short_name);
        }
    }
}

static void render_list_slots(void)
{
    const g3k_fonts_t *f = g3k_fonts_get();
    update_query_bar();

    if (s_hit_n == 0) {
        if (s_lbl_empty) {
            const char *empty_txt =
                s_load_state != LOAD_READY ? "Loading dictionaries..." :
                s_dict_n == 0 ? "No dictionaries loaded" :
                (s_query[0] ? ((s_search_dirty || s_search_busy) ? "" : "No matches") : "");
            if (empty_txt[0]) {
                lv_label_set_text(s_lbl_empty, empty_txt);
                lv_obj_remove_flag(s_lbl_empty, LV_OBJ_FLAG_HIDDEN);
            } else {
                lv_obj_add_flag(s_lbl_empty, LV_OBJ_FLAG_HIDDEN);
            }
        }
        for (int i = 0; i < DICT_VIS_ROWS; i++) {
            lv_obj_add_flag(s_row_box[i], LV_OBJ_FLAG_HIDDEN);
        }
        if (s_list_thumb) lv_obj_add_flag(s_list_thumb, LV_OBJ_FLAG_HIDDEN);
        return;
    }

    if (s_lbl_empty) lv_obj_add_flag(s_lbl_empty, LV_OBJ_FLAG_HIDDEN);

    if (s_sel < s_list_top) s_list_top = s_sel;
    if (s_sel >= s_list_top + DICT_VIS_ROWS) s_list_top = s_sel - DICT_VIS_ROWS + 1;
    if (s_list_top < 0) s_list_top = 0;

    for (int i = 0; i < DICT_VIS_ROWS; i++) {
        int idx = s_list_top + i;
        if (idx >= s_hit_n) {
            lv_obj_add_flag(s_row_box[i], LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        lv_obj_remove_flag(s_row_box[i], LV_OBJ_FLAG_HIDDEN);
        const dict_hit_t *h = &s_hits[idx];
        bool foc = (idx == s_sel);

        lv_obj_set_style_bg_color(s_row_box[i], foc ? G3K_COL_FOCUS_BG : G3K_COL_SURFACE, 0);
        lv_obj_set_style_bg_color(s_row_bar[i], foc ? G3K_COL_FOCUS_FG : G3K_COL_SURFACE, 0);
        lv_obj_set_style_bg_opa(s_row_bar[i], foc ? LV_OPA_COVER : LV_OPA_TRANSP, 0);

        lv_label_set_text(s_row_title[i], h->title);
        const lv_font_t *row_font = (s_has_jp_fonts && h->is_ja)
            ? (foc ? s_jp_fonts.ui_bold_sm : s_jp_fonts.ui_sm)
            : (foc ? f->ui_bold_sm : f->ui_sm);
        lv_obj_set_style_text_font(s_row_title[i], row_font, 0);
        lv_obj_set_height(s_row_title[i], lv_font_get_line_height(row_font) + 2);
        lv_obj_set_style_text_color(s_row_title[i], foc ? G3K_COL_FOCUS_FG : G3K_COL_TEXT, 0);

        lv_label_set_text(s_row_tag[i], s_dicts[h->dict_idx].hdr.short_name);
        lv_obj_set_style_text_color(s_row_tag[i], foc ? G3K_COL_FOCUS_MUTED : G3K_COL_TEXT_DIM, 0);
    }

    /* Lightweight left-list scroll thumb */
    if (s_list_thumb) {
        if (s_hit_n > DICT_VIS_ROWS) {
            int track_h = DICT_VIS_ROWS * DICT_ROW_H;
            int th = (track_h * DICT_VIS_ROWS) / s_hit_n;
            if (th < 24) th = 24;
            int max_top = s_hit_n - DICT_VIS_ROWS;
            int ty = (max_top > 0) ? ((track_h - th) * s_list_top) / max_top : 0;
            lv_obj_set_height(s_list_thumb, th);
            lv_obj_set_y(s_list_thumb, ty);
            lv_obj_remove_flag(s_list_thumb, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s_list_thumb, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

static void set_spangroup_lang_text(lv_obj_t *sg, const char *text, bool start_ja,
                                    const lv_font_t *sc_font, const lv_font_t *jp_font,
                                    lv_color_t col)
{
    while (lv_spangroup_get_span_count(sg) > 0) {
        lv_spangroup_delete_span(sg, lv_spangroup_get_child(sg, 0));
    }
    const lv_font_t *jf = (s_has_jp_fonts && jp_font) ? jp_font : sc_font;
    bool cur_ja = start_ja;
    const char *p = text;
    while (*p) {
        if (*p == DICT_MARK_JA) { cur_ja = true; p++; continue; }
        if (*p == DICT_MARK_ZH) { cur_ja = false; p++; continue; }
        const char *seg = p;
        while (*p && *p != DICT_MARK_JA && *p != DICT_MARK_ZH) p++;
        size_t len = (size_t)(p - seg);
        if (len == 0) continue;

        lv_span_t *sp = lv_spangroup_add_span(sg);
        if (!sp) break;
        char stack_buf[256];
        char *tmp = (len < sizeof(stack_buf)) ? stack_buf : ps_alloc(len + 1);
        if (!tmp) break;
        memcpy(tmp, seg, len);
        tmp[len] = '\0';
        lv_spangroup_set_span_text(sg, sp, tmp);
        if (tmp != stack_buf) free(tmp);

        lv_style_t st;
        lv_style_init(&st);
        lv_style_set_text_font(&st, cur_ja ? jf : sc_font);
        lv_style_set_text_color(&st, col);
        lv_spangroup_set_span_style(sg, sp, &st);
        lv_style_reset(&st);
    }
    lv_spangroup_refresh(sg);
}

static void render_def_slots(void)
{
    const g3k_fonts_t *f = g3k_fonts_get();
    if (!s_hero_title) return;

    if (s_dict_n == 0) {
        lv_obj_set_style_text_font(s_hero_title, f->ui_xl, 0);
        lv_obj_set_style_text_font(s_hero_dict, f->mono_sm, 0);
        lv_obj_set_style_text_font(s_hero_phon, f->ui_sm, 0);
        lv_label_set_text(s_hero_title, "Dictionary");
        lv_label_set_text(s_hero_dict, "");
        lv_label_set_text(s_hero_pos, "");
        lv_label_set_text(s_hero_phon, s_load_error ? s_load_error : "Scanning " G3K_DIR_DICT "/...");
        for (int i = 0; i < DICT_DEF_SLOTS; i++) lv_obj_add_flag(s_def_slot[i], LV_OBJ_FLAG_HIDDEN);
        if (s_def_thumb) lv_obj_add_flag(s_def_thumb, LV_OBJ_FLAG_HIDDEN);
        return;
    }

    if (s_hit_n == 0 || s_sel < 0 || s_sel >= s_hit_n) {
        lv_obj_set_style_text_font(s_hero_title, f->ui_xl, 0);
        lv_obj_set_style_text_font(s_hero_dict, f->mono_sm, 0);
        lv_obj_set_style_text_font(s_hero_phon, f->ui_sm, 0);
        lv_label_set_text(s_hero_title, "Dictionary");
        lv_label_set_text(s_hero_dict, "");
        lv_label_set_text(s_hero_pos, "");
        lv_label_set_text(s_hero_phon, "Ready");
        for (int i = 0; i < DICT_DEF_SLOTS; i++) lv_obj_add_flag(s_def_slot[i], LV_OBJ_FLAG_HIDDEN);
        if (s_def_thumb) lv_obj_add_flag(s_def_thumb, LV_OBJ_FLAG_HIDDEN);
        return;
    }

    const dict_hit_t *hit = &s_hits[s_sel];
    const dict_handle_t *dh = &s_dicts[hit->dict_idx];
    lv_obj_set_style_text_font(s_hero_title, (s_has_jp_fonts && hit->is_ja) ? s_jp_fonts.ui_xl : f->ui_xl, 0);
    lv_obj_set_style_text_font(s_hero_dict, (s_has_jp_fonts && dh->hdr.reserved[0] != 0) ? s_jp_fonts.mono_sm : f->mono_sm, 0);
    lv_obj_set_style_text_font(s_hero_phon, (s_has_jp_fonts && (s_def_phon[0] ? s_def_phon_ja : hit->is_ja)) ? s_jp_fonts.ui_sm : f->ui_sm, 0);
    lv_label_set_text(s_hero_title, hit->title);
    lv_label_set_text(s_hero_dict, dh->hdr.full_name);
    lv_label_set_text(s_hero_phon, s_def_phon[0] ? s_def_phon : dh->hdr.short_name);

    if (s_def_top < 0) s_def_top = 0;
    if (s_line_n > 0 && s_def_top >= s_line_n) s_def_top = s_line_n - 1;

    if (s_line_n > 0) {
        char pstr[24];
        snprintf(pstr, sizeof(pstr), "%d/%d", s_def_top + 1, s_line_n);
        lv_label_set_text(s_hero_pos, pstr);
    } else {
        lv_label_set_text(s_hero_pos, "");
    }

    for (int slot = 0; slot < DICT_DEF_SLOTS; slot++) {
        int li = s_def_top + slot;
        lv_obj_t *sg = s_def_slot[slot];
        if (li >= s_line_n) {
            lv_obj_add_flag(sg, LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        lv_obj_remove_flag(sg, LV_OBJ_FLAG_HIDDEN);
        const dict_line_t *dl = &s_lines[li];
        const lv_font_t *sc_font = f->ui_md;
        const lv_font_t *jp_font = s_has_jp_fonts ? s_jp_fonts.ui_md : f->ui_md;
        lv_color_t col = G3K_COL_TEXT;

        switch (dl->kind) {
        case LINE_POS:
            sc_font = f->ui_bold_sm;
            jp_font = s_has_jp_fonts ? s_jp_fonts.ui_bold_sm : f->ui_bold_sm;
            col = G3K_COL_TEXT;
            lv_obj_set_style_pad_top(sg, slot == 0 ? 2 : 12, 0);
            lv_obj_set_style_pad_bottom(sg, 4, 0);
            lv_obj_set_style_pad_left(sg, 0, 0);
            lv_obj_set_style_border_side(sg, LV_BORDER_SIDE_BOTTOM, 0);
            lv_obj_set_style_border_width(sg, 1, 0);
            lv_obj_set_style_border_color(sg, G3K_COL_BORDER, 0);
            break;
        case LINE_SENSE:
            sc_font = f->ui_md;
            jp_font = s_has_jp_fonts ? s_jp_fonts.ui_md : f->ui_md;
            col = G3K_COL_TEXT;
            lv_obj_set_style_pad_top(sg, slot == 0 ? 0 : 8, 0);
            lv_obj_set_style_pad_bottom(sg, 2, 0);
            lv_obj_set_style_pad_left(sg, 0, 0);
            lv_obj_set_style_border_width(sg, 0, 0);
            break;
        case LINE_EXAMPLE:
            sc_font = f->ui_sm;
            jp_font = s_has_jp_fonts ? s_jp_fonts.ui_sm : f->ui_sm;
            col = G3K_COL_TEXT_MUTED;
            lv_obj_set_style_pad_top(sg, 3, 0);
            lv_obj_set_style_pad_bottom(sg, 3, 0);
            lv_obj_set_style_pad_left(sg, 12, 0);
            lv_obj_set_style_border_side(sg, LV_BORDER_SIDE_LEFT, 0);
            lv_obj_set_style_border_width(sg, 2, 0);
            lv_obj_set_style_border_color(sg, G3K_COL_BORDER_STRONG, 0);
            break;
        case LINE_META:
            sc_font = f->ui_sm;
            jp_font = s_has_jp_fonts ? s_jp_fonts.ui_sm : f->ui_sm;
            col = G3K_COL_TEXT_DIM;
            lv_obj_set_style_pad_top(sg, slot == 0 ? 2 : 12, 0);
            lv_obj_set_style_pad_bottom(sg, 3, 0);
            lv_obj_set_style_pad_left(sg, 0, 0);
            lv_obj_set_style_border_width(sg, 0, 0);
            break;
        default:
            sc_font = f->ui_md;
            jp_font = s_has_jp_fonts ? s_jp_fonts.ui_md : f->ui_md;
            col = G3K_COL_TEXT;
            lv_obj_set_style_pad_top(sg, 3, 0);
            lv_obj_set_style_pad_bottom(sg, 3, 0);
            lv_obj_set_style_pad_left(sg, 0, 0);
            lv_obj_set_style_border_width(sg, 0, 0);
            break;
        }
        set_spangroup_lang_text(sg, dl->text, dl->start_ja, sc_font, jp_font, col);
    }

    /* Hide any slot that would be clipped at the bottom edge of s_def_body */
    if (s_def_body) {
        lv_obj_update_layout(s_def_body);
        int32_t max_y = lv_obj_get_content_height(s_def_body);
        if (max_y > 40) {
            for (int slot = 1; slot < DICT_DEF_SLOTS; slot++) {
                lv_obj_t *lbl = s_def_slot[slot];
                if (lv_obj_has_flag(lbl, LV_OBJ_FLAG_HIDDEN)) continue;
                int32_t y2 = lv_obj_get_y(lbl) + lv_obj_get_height(lbl);
                if (y2 > max_y) {
                    lv_obj_add_flag(lbl, LV_OBJ_FLAG_HIDDEN);
                }
            }
        }
    }

    /* Right-edge scroll progress bar */
    if (s_def_thumb) {
        if (s_line_n > 6) {
            int track_h = 520;
            int th = (track_h * 8) / s_line_n;
            if (th < 24) th = 24;
            if (th > track_h) th = track_h;
            int max_top = s_line_n - 1;
            int ty = (max_top > 0) ? ((track_h - th) * s_def_top) / max_top : 0;
            lv_obj_set_height(s_def_thumb, th);
            lv_obj_set_y(s_def_thumb, ty);
            lv_obj_remove_flag(s_def_thumb, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s_def_thumb, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

static void select_hit(int idx)
{
    if (s_hit_n == 0) {
        s_sel = 0;
        parse_current_entry();
        render_list_slots();
        render_def_slots();
        return;
    }
    if (idx < 0) idx = 0;
    if (idx >= s_hit_n) idx = s_hit_n - 1;
    s_sel = idx;
    parse_current_entry();
    render_list_slots();
    render_def_slots();
}

typedef struct {
    dict_pack_t *pack;
    uint32_t     load_id;
    uint32_t     gen;
    int          scope;
    char         q[128];
    dict_hit_t   hits[DICT_MAX_RESULTS];
    dict_hit_t   prefix[DICT_MAX_RESULTS];
    int          hit_n;
    char        *first_def;
} dict_search_job_t;

static void execute_search_job(dict_search_job_t *job)
{
    job->hit_n = 0;
    job->first_def = NULL;
    size_t qlen = strlen(job->q);
    if (!job->pack || job->pack->count <= 0 || qlen == 0) return;

    int d_start = (job->scope < 0) ? 0 : job->scope;
    int d_end   = (job->scope < 0) ? job->pack->count : (job->scope + 1);
    if (d_end > job->pack->count) d_end = job->pack->count;
    int per_dict_limit = (job->scope < 0) ? 7 : DICT_MAX_RESULTS;

    int prefix_n = 0;

    for (int d = d_start; d < d_end; d++) {
        if (s_search_gen != job->gen) return; /* Superseded by newer keystroke */
        dict_handle_t *dh = &job->pack->dicts[d];
        FILE *fp = fopen(dh->path, "rb");
        if (!fp) continue;
        uint32_t pos = lower_bound_key(fp, dh, job->q);
        char kbuf[256], tbuf[96];
        g3k_dict_rec_hdr_t rh;
        int taken_pre = 0;
        for (uint32_t j = pos; j < dh->hdr.entry_count; j++) {
            if (!read_entry_meta(fp, dh, j, &rh, kbuf, sizeof(kbuf), tbuf, sizeof(tbuf))) break;
            if (strncmp(kbuf, job->q, qlen) != 0) break;
            if (strcmp(kbuf, job->q) == 0) {
                if (job->hit_n < DICT_MAX_RESULTS) {
                    dict_hit_t *h = &job->hits[job->hit_n++];
                    h->dict_idx  = d;
                    h->entry_idx = j;
                    h->block_idx = rh.block_idx & DICT_BLK_IDX_MASK;
                    h->is_ja     = (rh.block_idx & DICT_BLK_FLAG_JA) != 0 || dh->hdr.reserved[0] == 1;
                    h->text_off  = rh.text_off;
                    h->text_len  = rh.text_len;
                    snprintf(h->title, sizeof(h->title), "%s", tbuf);
                }
            } else {
                if (taken_pre >= per_dict_limit || prefix_n >= DICT_MAX_RESULTS) break;
                dict_hit_t *h = &job->prefix[prefix_n++];
                h->dict_idx  = d;
                h->entry_idx = j;
                h->block_idx = rh.block_idx & DICT_BLK_IDX_MASK;
                h->is_ja     = (rh.block_idx & DICT_BLK_FLAG_JA) != 0 || dh->hdr.reserved[0] == 1;
                h->text_off  = rh.text_off;
                h->text_len  = rh.text_len;
                snprintf(h->title, sizeof(h->title), "%s", tbuf);
                taken_pre++;
            }
        }
        fclose(fp);
    }

    for (int i = 0; i < prefix_n && job->hit_n < DICT_MAX_RESULTS; i++) {
        job->hits[job->hit_n++] = job->prefix[i];
    }

    if (job->hit_n > 0 && s_search_gen == job->gen) {
        char *raw0 = load_definition_text_uncached(job->pack->dicts, job->pack->count, &job->hits[0]);
        if (raw0) {
            job->first_def = sanitize_dict_text(raw0);
            free(raw0);
        }
    }
}

static void apply_search_job_locked(dict_search_job_t *job)
{
    s_search_busy = false;
    if (job->load_id == s_load_id && job->gen == s_search_gen && s_root) {
        s_hit_n = job->hit_n;
        if (s_hit_n > 0) {
            memcpy(s_hits, job->hits, (size_t)s_hit_n * sizeof(dict_hit_t));
        }
        s_sel = 0;
        s_list_top = 0;
        if (s_hit_n > 0) {
            parse_sanitized_entry(&s_hits[0], job->first_def);
            job->first_def = NULL;
        } else {
            parse_sanitized_entry(NULL, NULL);
        }
        render_list_slots();
        render_def_slots();
    }
    free(job->first_def);
    job->first_def = NULL;
    pack_release_locked(job->pack);
}

#ifdef ESP_PLATFORM
static void dict_search_task(void *arg)
{
    dict_search_job_t *job = (dict_search_job_t *)arg;
    execute_search_job(job);
    bsp_display_lock(0);
    apply_search_job_locked(job);
    bsp_display_unlock();
    free(job);
    vTaskDeleteWithCaps(NULL);
}
#endif

static void run_search(void)
{
    if (s_load_state != LOAD_READY) {
        update_query_bar();
        return;
    }

    if (s_dict_n == 0 || !s_pack) {
        ++s_search_gen;
        s_hit_n    = 0;
        s_sel      = 0;
        s_list_top = 0;
        select_hit(0);
        return;
    }

    char q[128] = "";
    normalize_query(s_query, q, sizeof(q));
    if (q[0] == '\0') {
        ++s_search_gen;
        s_hit_n    = 0;
        s_sel      = 0;
        s_list_top = 0;
        select_hit(0);
        return;
    }

    if (s_search_busy) {
        /* Keep dirty so the timer immediately launches the newer query once the active job ends */
        ++s_search_gen;
        s_search_dirty = true;
        return;
    }

    dict_search_job_t *job = ps_alloc(sizeof(*job));
    if (!job) return;
    memset(job, 0, sizeof(*job));
    job->pack    = s_pack;
    job->pack->refs++;
    job->load_id = s_load_id;
    job->gen     = ++s_search_gen;
    job->scope   = s_scope;
    snprintf(job->q, sizeof(job->q), "%s", q);
    s_search_busy = true;

#ifdef ESP_PLATFORM
    if (xTaskCreatePinnedToCoreWithCaps(dict_search_task, "dict_search", 24576,
                                        job, 3, NULL, 1,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        /* Fallback to synchronous if worker spawn fails */
        execute_search_job(job);
        apply_search_job_locked(job);
        free(job);
    }
#else
    execute_search_job(job);
    apply_search_job_locked(job);
    free(job);
#endif
}

/* ==================== INPUT HANDLING ==================== */
static void schedule_search_cooldown(void)
{
    ++s_search_gen; /* Abort any stale in-flight background search early */
    if (s_query[0] == '\0') {
        s_search_dirty = false;
        s_hit_n    = 0;
        s_sel      = 0;
        s_list_top = 0;
        select_hit(0);
        return;
    }
    s_search_dirty  = true;
    s_search_due_ms = lv_tick_get() + DICT_SEARCH_COOLDOWN_MS;
}

static void query_backspace(void)
{
    size_t len = strlen(s_query);
    if (len == 0) return;
    /* Delete full UTF-8 codepoint */
    size_t i = len - 1;
    while (i > 0 && ((unsigned char)s_query[i] & 0xC0) == 0x80) i--;
    s_query[i] = '\0';
    update_query_bar();
    schedule_search_cooldown();
}

static void query_append(const char *utf8)
{
    if (!utf8 || !utf8[0]) return;
    size_t cur = strlen(s_query);
    size_t add = strlen(utf8);
    if (cur + add >= sizeof(s_query)) return;
    memcpy(s_query + cur, utf8, add + 1);
    update_query_bar();
    schedule_search_cooldown();
}

static void cycle_scope(void)
{
    if (s_dict_n <= 1) return;
    s_scope++;
    if (s_scope >= s_dict_n) s_scope = -1;
    hal_audio_play(HAL_SFX_NAV);
    run_search();
}

static void ctx_pick_scope(void *ud)
{
    s_scope = (int)(intptr_t)ud;
    run_search();
}

static void open_dict_ctx(void)
{
    static g3k_ctx_item_t items[DICT_MAX_FILES + 1];
    size_t n = 0;
    items[n++] = (g3k_ctx_item_t){ "All Dictionaries", s_scope < 0 ? "Active" : "", ctx_pick_scope, (void *)(intptr_t)-1, NULL };
    for (int i = 0; i < s_dict_n && n < DICT_MAX_FILES + 1; i++) {
        items[n++] = (g3k_ctx_item_t){
            s_dicts[i].hdr.full_name,
            (s_scope == i) ? "Active" : s_dicts[i].hdr.short_name,
            ctx_pick_scope,
            (void *)(intptr_t)i,
            NULL
        };
    }
    ui_shell_open_ctx("DICTIONARY", items, n);
}

static bool dict_key_cb(uint32_t lv_key, uint8_t mod, uint8_t hid, void *ctx)
{
    (void)ctx;
    if (HAL_IS_MENU_KEY(lv_key, mod, hid)) {
        open_dict_ctx();
        return true;
    }
    bool ctrl = (mod & (HAL_MOD_LCTRL | HAL_MOD_RCTRL)) != 0;
    if (lv_key == LV_KEY_ESC) {
        if (s_query[0] != '\0') {
            s_query[0] = '\0';
            s_search_dirty = false;
            run_search();
            return true;
        }
        hal_audio_play(HAL_SFX_BACK);
        ui_shell_open_app(G3K_APP_LAUNCHER);
        return true;
    }
    if (lv_key == '\t') {
        cycle_scope();
        return true;
    }
    if (lv_key == LV_KEY_DOWN && s_hit_n > 0) {
        hal_audio_play(HAL_SFX_NAV);
        select_hit((s_sel + 1) % s_hit_n);
        return true;
    }
    if (lv_key == LV_KEY_UP && s_hit_n > 0) {
        hal_audio_play(HAL_SFX_NAV);
        select_hit((s_sel - 1 + s_hit_n) % s_hit_n);
        return true;
    }
    if ((lv_key == ']' || hid == 0x4E) && s_line_n > 0) {
        int next = s_def_top + 4;
        if (next >= s_line_n) next = s_line_n - 1;
        if (next != s_def_top) {
            s_def_top = next;
            render_def_slots();
        }
        return true;
    }
    if ((lv_key == '[' || hid == 0x4B) && s_line_n > 0) {
        int next = s_def_top - 4;
        if (next < 0) next = 0;
        if (next != s_def_top) {
            s_def_top = next;
            render_def_slots();
        }
        return true;
    }
    if (lv_key == LV_KEY_ENTER) {
        if (s_load_state == LOAD_READY) {
            s_search_dirty = false;
            run_search();
        }
        return true;
    }
    if (ctrl && (lv_key == 'u' || lv_key == 'U' || lv_key == 0x15)) {
        s_query[0] = '\0';
        s_search_dirty = false;
        run_search();
        return true;
    }
    if (lv_key == LV_KEY_BACKSPACE) {
        query_backspace();
        return true;
    }
    if (!ctrl && lv_key >= 0x20 && lv_key < 0x7F && lv_key != '[' && lv_key != ']') {
        char ch[2] = { (char)lv_key, '\0' };
        query_append(ch);
        return true;
    }
    return true;
}

static void dict_commit_cb(const char *utf8, void *ctx)
{
    (void)ctx;
    query_append(utf8);
}

/* Keep SD work behind the first draw even when the display is busy. */
static void loading_label_drawn(lv_event_t *event)
{
    (void)event;
    if (s_load_state == LOAD_PENDING && s_search_tmr) lv_timer_resume(s_search_tmr);
}

static void search_debounce_cb(lv_timer_t *t)
{
    (void)t;
    if (s_load_state == LOAD_PENDING) {
        s_load_state = LOAD_RUNNING;
        if (xTaskCreatePinnedToCoreWithCaps(load_dicts_task, "dict_load", 12288,
                                           (void *)(uintptr_t)s_load_id, 2, NULL, 1,
                                           MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
            s_load_error = "Could not start dictionary loader";
            s_load_state = LOAD_READY;
            s_scope = -1;
            select_hit(0);
        }
        return;
    }
    if (s_load_state == LOAD_READY && s_search_dirty && !s_search_busy) {
        if (t != NULL && (int32_t)(lv_tick_get() - s_search_due_ms) < 0) {
            return;
        }
        s_search_dirty = false;
        run_search();
    }
}

/* ==================== LIFECYCLE ==================== */
void app_dict_create(lv_obj_t *parent)
{
    const g3k_fonts_t *f = g3k_fonts_get();
    s_load_state = LOAD_PENDING;
    s_load_error = NULL;
    s_skipped = 0;

    s_query[0] = '\0';
    s_hit_n = 0;
    s_sel = 0;
    s_list_top = 0;

    s_root = g3k_ui_pane(parent, G3K_COL_BG);
    lv_obj_set_size(s_root, LV_PCT(100), LV_PCT(100));
    lv_obj_remove_flag(s_root, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_flex_flow(s_root, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(s_root, 0, 0);

    /* ---------- Left Pane (360px): Terminal Search + 14 Fixed Virtual Rows ---------- */
    lv_obj_t *left = g3k_ui_pane(s_root, G3K_COL_SURFACE);
    lv_obj_set_size(left, 360, LV_PCT(100));
    lv_obj_remove_flag(left, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_border_side(left, LV_BORDER_SIDE_RIGHT, 0);
    lv_obj_set_style_border_width(left, 1, 0);
    lv_obj_set_style_border_color(left, G3K_COL_BORDER, 0);
    lv_obj_set_flex_flow(left, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(left, 0, 0);

    lv_obj_t *sbar = g3k_ui_pane(left, G3K_COL_PANEL);
    lv_obj_set_size(sbar, LV_PCT(100), 50);
    lv_obj_remove_flag(sbar, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_scrollbar_mode(sbar, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_border_side(sbar, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_width(sbar, 1, 0);
    lv_obj_set_style_border_color(sbar, G3K_COL_BORDER, 0);
    lv_obj_set_style_pad_hor(sbar, 12, 0);
    lv_obj_set_flex_flow(sbar, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(sbar, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(sbar, 8, 0);

    lv_obj_t *prompt = lv_label_create(sbar);
    lv_label_set_text(prompt, ">");
    lv_obj_set_style_text_font(prompt, f->mono_sm, 0);
    lv_obj_set_style_text_color(prompt, G3K_COL_TEXT_MUTED, 0);

    s_lbl_query = lv_label_create(sbar);
    lv_obj_remove_flag(s_lbl_query, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(s_lbl_query, LV_SCROLLBAR_MODE_OFF);
    lv_label_set_long_mode(s_lbl_query, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_height(s_lbl_query, lv_font_get_line_height(f->ui_sm) + 2);
    lv_obj_set_flex_grow(s_lbl_query, 1);
    lv_obj_set_style_text_font(s_lbl_query, f->ui_sm, 0);

    lv_obj_t *scope_pill = lv_obj_create(sbar);
    lv_obj_remove_flag(scope_pill, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_scrollbar_mode(scope_pill, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_size(scope_pill, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(scope_pill, G3K_COL_SURFACE_ALT, 0);
    lv_obj_set_style_bg_opa(scope_pill, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(scope_pill, G3K_COL_BORDER_STRONG, 0);
    lv_obj_set_style_border_width(scope_pill, 1, 0);
    lv_obj_set_style_radius(scope_pill, 0, 0);
    lv_obj_set_style_pad_hor(scope_pill, 8, 0);
    lv_obj_set_style_pad_ver(scope_pill, 3, 0);
    s_lbl_scope = lv_label_create(scope_pill);
    lv_obj_center(s_lbl_scope);
    lv_obj_set_style_text_font(s_lbl_scope, f->mono_sm, 0);
    lv_obj_set_style_text_color(s_lbl_scope, G3K_COL_TEXT_MUTED, 0);

    /* Non-scrollable viewport holding 14 fixed rows */
    lv_obj_t *list_vp = g3k_ui_pane(left, G3K_COL_SURFACE);
    lv_obj_set_width(list_vp, LV_PCT(100));
    lv_obj_set_flex_grow(list_vp, 1);
    lv_obj_remove_flag(list_vp, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

    s_lbl_empty = lv_label_create(list_vp);
    lv_obj_align(s_lbl_empty, LV_ALIGN_TOP_LEFT, 16, 16);
    lv_obj_set_style_text_font(s_lbl_empty, f->mono_sm, 0);
    lv_obj_set_style_text_color(s_lbl_empty, G3K_COL_TEXT_DIM, 0);

    for (int i = 0; i < DICT_VIS_ROWS; i++) {
        lv_obj_t *row = lv_obj_create(list_vp);
        lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_pos(row, 0, i * DICT_ROW_H);
        lv_obj_set_size(row, 356, DICT_ROW_H);
        lv_obj_set_style_bg_color(row, G3K_COL_SURFACE, 0);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
        lv_obj_set_style_border_side(row, LV_BORDER_SIDE_BOTTOM, 0);
        lv_obj_set_style_border_color(row, G3K_COL_BORDER, 0);
        lv_obj_set_style_border_width(row, 1, 0);
        lv_obj_set_style_radius(row, 0, 0);
        lv_obj_set_style_pad_all(row, 0, 0);

        lv_obj_t *bar = lv_obj_create(row);
        lv_obj_remove_flag(bar, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_pos(bar, 0, 0);
        lv_obj_set_size(bar, 3, DICT_ROW_H - 1);
        lv_obj_set_style_border_width(bar, 0, 0);
        lv_obj_set_style_radius(bar, 0, 0);
        lv_obj_set_style_bg_opa(bar, LV_OPA_TRANSP, 0);

        lv_obj_t *tl = lv_label_create(row);
        lv_label_set_long_mode(tl, LV_LABEL_LONG_MODE_DOTS);
        lv_obj_set_size(tl, 250, lv_font_get_line_height(f->ui_sm) + 2);
        lv_obj_align(tl, LV_ALIGN_LEFT_MID, 14, 0);
        lv_obj_set_style_text_font(tl, f->ui_sm, 0);

        lv_obj_t *tg = lv_label_create(row);
        lv_obj_align(tg, LV_ALIGN_RIGHT_MID, -10, 0);
        lv_obj_set_style_text_font(tg, f->mono_sm, 0);

        lv_obj_add_flag(row, LV_OBJ_FLAG_HIDDEN);
        s_row_box[i]   = row;
        s_row_bar[i]   = bar;
        s_row_title[i] = tl;
        s_row_tag[i]   = tg;
    }

    s_list_thumb = lv_obj_create(list_vp);
    lv_obj_remove_flag(s_list_thumb, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_pos(s_list_thumb, 356, 0);
    lv_obj_set_size(s_list_thumb, 3, 40);
    lv_obj_set_style_bg_color(s_list_thumb, G3K_COL_BORDER_STRONG, 0);
    lv_obj_set_style_bg_opa(s_list_thumb, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_list_thumb, 0, 0);
    lv_obj_set_style_radius(s_list_thumb, 0, 0);
    lv_obj_add_flag(s_list_thumb, LV_OBJ_FLAG_HIDDEN);

    /* ---------- Right Pane (920px): Editorial Headword Hero + 18 Fixed Styled Slots ---------- */
    lv_obj_t *right = g3k_ui_pane(s_root, G3K_COL_BG);
    lv_obj_set_flex_grow(right, 1);
    lv_obj_set_height(right, LV_PCT(100));
    lv_obj_remove_flag(right, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_flex_flow(right, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(right, 0, 0);

    lv_obj_t *hero = g3k_ui_pane(right, G3K_COL_SURFACE);
    lv_obj_set_size(hero, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_remove_flag(hero, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_border_side(hero, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_width(hero, 1, 0);
    lv_obj_set_style_border_color(hero, G3K_COL_BORDER, 0);
    lv_obj_set_style_pad_hor(hero, 24, 0);
    lv_obj_set_style_pad_ver(hero, 12, 0);
    lv_obj_set_flex_flow(hero, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(hero, 4, 0);

    lv_obj_t *hero_top = lv_obj_create(hero);
    lv_obj_remove_flag(hero_top, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(hero_top, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(hero_top, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(hero_top, 0, 0);
    lv_obj_set_style_pad_all(hero_top, 0, 0);
    lv_obj_set_flex_flow(hero_top, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(hero_top, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(hero_top, 12, 0);

    s_hero_title = lv_label_create(hero_top);
    lv_label_set_long_mode(s_hero_title, LV_LABEL_LONG_DOT);
    lv_obj_set_flex_grow(s_hero_title, 1);
    lv_obj_set_style_text_font(s_hero_title, f->ui_xl, 0);
    lv_obj_set_style_text_color(s_hero_title, G3K_COL_TEXT, 0);

    s_hero_dict = lv_label_create(hero_top);
    lv_obj_set_style_text_font(s_hero_dict, f->mono_sm, 0);
    lv_obj_set_style_text_color(s_hero_dict, G3K_COL_TEXT_MUTED, 0);

    s_hero_pos = lv_label_create(hero_top);
    lv_obj_set_style_text_font(s_hero_pos, f->mono_sm, 0);
    lv_obj_set_style_text_color(s_hero_pos, G3K_COL_TEXT_DIM, 0);

    s_hero_phon = lv_label_create(hero);
    lv_label_set_long_mode(s_hero_phon, LV_LABEL_LONG_DOT);
    lv_obj_set_width(s_hero_phon, LV_PCT(100));
    lv_obj_set_style_text_font(s_hero_phon, f->ui_sm, 0); /* Inter has full IPA coverage */
    lv_obj_set_style_text_color(s_hero_phon, G3K_COL_TEXT_MUTED, 0);

    /* Non-scrollable viewport for styled definition slots */
    lv_obj_t *def_wrap = g3k_ui_pane(right, G3K_COL_BG);
    lv_obj_set_width(def_wrap, LV_PCT(100));
    lv_obj_set_flex_grow(def_wrap, 1);
    lv_obj_remove_flag(def_wrap, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

    s_def_body = g3k_ui_pane(def_wrap, G3K_COL_BG);
    lv_obj_set_pos(s_def_body, 0, 0);
    lv_obj_set_size(s_def_body, 912, LV_PCT(100));
    lv_obj_remove_flag(s_def_body, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_pad_hor(s_def_body, 24, 0);
    lv_obj_set_style_pad_ver(s_def_body, 14, 0);
    lv_obj_set_flex_flow(s_def_body, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_def_body, 2, 0);

    for (int i = 0; i < DICT_DEF_SLOTS; i++) {
        lv_obj_t *sg = lv_spangroup_create(s_def_body);
        lv_obj_set_width(sg, LV_PCT(100));
        lv_spangroup_set_mode(sg, LV_SPAN_MODE_BREAK);
        lv_spangroup_set_overflow(sg, LV_SPAN_OVERFLOW_CLIP);
        lv_obj_set_style_text_line_space(sg, 4, 0);
        lv_obj_add_flag(sg, LV_OBJ_FLAG_HIDDEN);
        s_def_slot[i] = sg;
    }

    s_def_thumb = lv_obj_create(def_wrap);
    lv_obj_remove_flag(s_def_thumb, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_pos(s_def_thumb, 915, 10);
    lv_obj_set_size(s_def_thumb, 3, 40);
    lv_obj_set_style_bg_color(s_def_thumb, G3K_COL_BORDER_STRONG, 0);
    lv_obj_set_style_bg_opa(s_def_thumb, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_def_thumb, 0, 0);
    lv_obj_set_style_radius(s_def_thumb, 0, 0);
    lv_obj_add_flag(s_def_thumb, LV_OBJ_FLAG_HIDDEN);

    const g3k_hint_t hints[] = {
        { "Up/Down", "Entry" },
        { "[/]",     "Scroll" },
        { "Tab",     "Dict" },
        { "Alt+Z",   "Menu" },
        { "Esc",     "Clear/Home" },
    };
    ui_shell_set_hints(hints, sizeof(hints) / sizeof(hints[0]));

    ui_shell_set_custom_input(dict_key_cb, dict_commit_cb, s_root);
    s_search_dirty  = false;
    s_search_busy   = false;
    s_search_due_ms = 0;
    s_search_tmr    = lv_timer_create(search_debounce_cb, 40, NULL);
    if (s_search_tmr) {
        lv_timer_pause(s_search_tmr);
        lv_obj_add_event_cb(s_hero_phon, loading_label_drawn, LV_EVENT_DRAW_POST_END, NULL);
    } else {
        s_load_state = LOAD_READY;
        s_scope = -1;
        s_load_error = "Could not start dictionary loader";
    }

    select_hit(0);
}

void app_dict_destroy(void)
{
    if (s_root) ui_shell_clear_custom_input(s_root);
    if (s_search_tmr) { lv_timer_delete(s_search_tmr); s_search_tmr = NULL; }
    free(s_def_buf);
    s_def_buf = NULL;
    s_line_n  = 0;
    ++s_load_id;
    ++s_search_gen;
    s_search_busy = false;
    pack_release_locked(s_pack);
    s_pack = NULL;
    s_dicts = NULL;
    s_dict_n = 0;
    if (s_has_jp_fonts) {
        g3k_fonts_destroy_jp_set(&s_jp_fonts);
        s_has_jp_fonts = false;
    }
    s_root = s_lbl_query = s_lbl_scope = s_lbl_empty = s_list_thumb = NULL;
    s_hero_title = s_hero_dict = s_hero_pos = s_hero_phon = s_def_body = s_def_thumb = NULL;
    memset(s_row_box,   0, sizeof(s_row_box));
    memset(s_row_bar,   0, sizeof(s_row_bar));
    memset(s_row_title, 0, sizeof(s_row_title));
    memset(s_row_tag,   0, sizeof(s_row_tag));
    memset(s_def_slot,  0, sizeof(s_def_slot));
    s_hit_n = 0;
    s_sel   = 0;
}
