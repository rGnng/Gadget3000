#include "core/ime.h"
#include "hal/hal_input.h"
#include "lvgl.h"
#include "esp_log.h"

#include <string.h>
#include <ctype.h>

static const char *TAG = "g3k_ime";

/* Embedded compiled Rime (Squirrel) Pinyin-Simp + Wubi86 binary dictionary (XIP PSRAM-cached) */
extern const uint8_t ime_dict_bin_start[] asm("_binary_ime_dict_bin_start");
extern const uint8_t ime_dict_bin_end[]   asm("_binary_ime_dict_bin_end");

typedef struct __attribute__((packed)) {
    char     magic[4];
    uint32_t version;
    uint32_t py_count;
    uint32_t py_idx_off;
    uint32_t py_data_off;
    uint32_t wb_count;
    uint32_t wb_idx_off;
    uint32_t wb_data_off;
} ime_hdr_t;

typedef struct {
    const uint32_t *idx;
    const uint8_t  *data;
    uint32_t        count;
} ime_table_t;

static ime_table_t    s_py_tbl = {0};
static ime_table_t    s_wb_tbl = {0};
static bool           s_ready  = false;

static g3k_ime_mode_t s_mode      = G3K_IME_EN;
static g3k_ime_mode_t s_cn_scheme = G3K_IME_PY;

static char           s_preedit[G3K_IME_MAX_PREEDIT + 1];
static size_t         s_pre_len = 0;
static g3k_ime_cand_t s_cands[G3K_IME_MAX_CANDS];
static size_t         s_cand_cnt = 0;
static size_t         s_page     = 0;

/* ---------- Low-level Binary Dictionary Access ---------- */
static inline const uint8_t *tbl_rec(const ime_table_t *t, uint32_t i)
{
    return t->data + t->idx[i];
}

static int cmp_key_prefix(const uint8_t *rec, const char *key, size_t klen)
{
    uint8_t rklen = rec[0];
    const char *rkey = (const char *)(rec + 2);
    size_t m = rklen < klen ? rklen : klen;
    int c = memcmp(rkey, key, m);
    if (c != 0) return c;
    if (rklen < klen) return -1;
    if (rklen > klen) return 1;
    return 0;
}

static uint32_t lower_bound_key(const ime_table_t *t, const char *key, size_t klen)
{
    uint32_t lo = 0, hi = t->count;
    while (lo < hi) {
        uint32_t mid = lo + ((hi - lo) >> 1);
        if (cmp_key_prefix(tbl_rec(t, mid), key, klen) < 0) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return lo;
}

static bool has_prefix_in_table(const ime_table_t *t, const char *prefix, size_t plen)
{
    if (!t->count || plen == 0) return false;
    uint32_t pos = lower_bound_key(t, prefix, plen);
    if (pos >= t->count) return false;
    const uint8_t *rec = tbl_rec(t, pos);
    return rec[0] >= plen && memcmp(rec + 2, prefix, plen) == 0;
}

static bool cand_exists(const char *utf8, size_t vlen)
{
    for (size_t i = 0; i < s_cand_cnt; i++) {
        if (strlen(s_cands[i].text) == vlen && memcmp(s_cands[i].text, utf8, vlen) == 0) {
            return true;
        }
    }
    return false;
}

static void add_cand(const uint8_t *rec, uint8_t consume_len, bool from_wubi)
{
    if (s_cand_cnt >= G3K_IME_MAX_CANDS) return;
    uint8_t rklen = rec[0];
    uint8_t rvlen = rec[1];
    if (rvlen == 0 || rvlen >= sizeof(s_cands[0].text)) return;
    const char *val = (const char *)(rec + 2 + rklen);
    if (cand_exists(val, rvlen)) return;

    g3k_ime_cand_t *c = &s_cands[s_cand_cnt++];
    memcpy(c->text, val, rvlen);
    c->text[rvlen] = '\0';
    c->consume_len = consume_len;
    c->from_wubi   = from_wubi;
}

static size_t collect_exact(const ime_table_t *t, const char *key, size_t klen,
                            size_t max_add, bool from_wubi)
{
    if (!t->count || klen == 0 || max_add == 0) return 0;
    uint32_t pos = lower_bound_key(t, key, klen);
    size_t added = 0;
    while (pos < t->count && added < max_add && s_cand_cnt < G3K_IME_MAX_CANDS) {
        const uint8_t *rec = tbl_rec(t, pos);
        if (rec[0] != klen || memcmp(rec + 2, key, klen) != 0) break;
        size_t before = s_cand_cnt;
        add_cand(rec, (uint8_t)klen, from_wubi);
        if (s_cand_cnt > before) added++;
        pos++;
    }
    return added;
}

static size_t collect_prefix(const ime_table_t *t, const char *prefix, size_t plen,
                             size_t max_add, bool from_wubi)
{
    if (!t->count || plen == 0 || max_add == 0) return 0;
    uint32_t pos = lower_bound_key(t, prefix, plen);
    size_t added = 0;
    size_t scanned = 0;
    while (pos < t->count && added < max_add && scanned < 256 && s_cand_cnt < G3K_IME_MAX_CANDS) {
        const uint8_t *rec = tbl_rec(t, pos);
        if (rec[0] < plen || memcmp(rec + 2, prefix, plen) != 0) break;
        if (rec[0] > plen) {
            size_t before = s_cand_cnt;
            add_cand(rec, (uint8_t)plen, from_wubi);
            if (s_cand_cnt > before) added++;
        }
        pos++;
        scanned++;
    }
    return added;
}

static void refresh_candidates(void)
{
    s_cand_cnt = 0;
    s_page = 0;
    if (!s_ready || s_pre_len == 0) return;

    if (s_mode == G3K_IME_WB86) {
        /* 1. Wubi86 exact matches first (1..4 keys) */
        if (s_pre_len <= 4) {
            collect_exact(&s_wb_tbl, s_preedit, s_pre_len, 24, true);
        }
        /* 2. Wubi86 short-code prefix preview (if <= 3 keys) */
        if (s_pre_len <= 3 && s_cand_cnt < 12) {
            collect_prefix(&s_wb_tbl, s_preedit, s_pre_len, 8, true);
        }
        /* 3. Mixed Pinyin exact + prefix matches */
        size_t py_exact = collect_exact(&s_py_tbl, s_preedit, s_pre_len, 24, false);
        if (s_pre_len >= 2) {
            collect_prefix(&s_py_tbl, s_preedit, s_pre_len, 16, false);
        }
        /* 4. Longest Pinyin prefix segmentation for continuous sentence typing */
        if (s_cand_cnt == 0 || (py_exact == 0 && s_pre_len > 4)) {
            for (size_t pl = s_pre_len - 1; pl >= 1; pl--) {
                if (collect_exact(&s_py_tbl, s_preedit, pl, 16, false) > 0) break;
            }
        }
    } else if (s_mode == G3K_IME_PY) {
        /* 1. Exact Pinyin match */
        size_t exact = collect_exact(&s_py_tbl, s_preedit, s_pre_len, 32, false);
        /* 2. Prefix Pinyin match (e.g. 'zhongg' -> '中国') */
        if (s_pre_len >= 2) {
            collect_prefix(&s_py_tbl, s_preedit, s_pre_len, 20, false);
        }
        /* 3. Longest prefix segmentation fallback (e.g. 'nihaoma' -> '你好' + keep 'ma') */
        if (exact == 0 && s_pre_len > 1) {
            for (size_t pl = s_pre_len - 1; pl >= 1; pl--) {
                if (collect_exact(&s_py_tbl, s_preedit, pl, 24, false) > 0) break;
            }
        }
    }
}

/* ---------- Public API ---------- */
void g3k_ime_init(void)
{
    size_t bin_sz = (size_t)(ime_dict_bin_end - ime_dict_bin_start);
    if (bin_sz < sizeof(ime_hdr_t)) {
        ESP_LOGE(TAG, "IME dict too small (%u bytes)", (unsigned)bin_sz);
        return;
    }
    const ime_hdr_t *h = (const ime_hdr_t *)ime_dict_bin_start;
    if (memcmp(h->magic, "G3IM", 4) != 0 || h->version != 1) {
        ESP_LOGE(TAG, "Invalid IME dict magic/version");
        return;
    }

    s_py_tbl.count = h->py_count;
    s_py_tbl.idx   = (const uint32_t *)(ime_dict_bin_start + h->py_idx_off);
    s_py_tbl.data  = ime_dict_bin_start + h->py_data_off;

    s_wb_tbl.count = h->wb_count;
    s_wb_tbl.idx   = (const uint32_t *)(ime_dict_bin_start + h->wb_idx_off);
    s_wb_tbl.data  = ime_dict_bin_start + h->wb_data_off;

    s_ready = true;
    ESP_LOGI(TAG, "Rime IME ready: Pinyin=%lu entries, Wubi86=%lu entries (%u KB XIP)",
             (unsigned long)s_py_tbl.count, (unsigned long)s_wb_tbl.count, (unsigned)(bin_sz / 1024));
}

g3k_ime_mode_t g3k_ime_get_mode(void)      { return s_mode; }
g3k_ime_mode_t g3k_ime_get_cn_scheme(void) { return s_cn_scheme; }

const char *g3k_ime_mode_label(void)
{
    switch (s_mode) {
    case G3K_IME_PY:   return "拼";
    case G3K_IME_WB86: return "五";
    default:           return "A";
    }
}

void g3k_ime_reset(void)
{
    s_pre_len = 0;
    s_preedit[0] = '\0';
    s_cand_cnt = 0;
    s_page = 0;
}

void g3k_ime_set_mode(g3k_ime_mode_t mode)
{
    if (mode > G3K_IME_WB86) mode = G3K_IME_EN;
    s_mode = mode;
    if (mode == G3K_IME_PY || mode == G3K_IME_WB86) {
        s_cn_scheme = mode;
    }
    g3k_ime_reset();
}

void g3k_ime_set_cn_scheme(g3k_ime_mode_t scheme)
{
    if (scheme != G3K_IME_PY && scheme != G3K_IME_WB86) return;
    s_cn_scheme = scheme;
    if (s_mode != G3K_IME_EN) {
        s_mode = scheme;
        g3k_ime_reset();
    }
}

void g3k_ime_toggle_cn_en(void)
{
    if (s_mode == G3K_IME_EN) {
        s_mode = s_cn_scheme;
    } else {
        s_cn_scheme = s_mode;
        s_mode = G3K_IME_EN;
    }
    g3k_ime_reset();
}

void g3k_ime_toggle_scheme(void)
{
    s_cn_scheme = (s_cn_scheme == G3K_IME_PY) ? G3K_IME_WB86 : G3K_IME_PY;
    s_mode = s_cn_scheme;
    g3k_ime_reset();
}

void g3k_ime_cycle_mode(void)
{
    if (s_mode == G3K_IME_EN)        s_mode = G3K_IME_PY;
    else if (s_mode == G3K_IME_PY)   s_mode = G3K_IME_WB86;
    else                             s_mode = G3K_IME_EN;
    if (s_mode != G3K_IME_EN) s_cn_scheme = s_mode;
    g3k_ime_reset();
}

bool                  g3k_ime_is_composing(void) { return s_pre_len > 0; }
const char           *g3k_ime_get_preedit(void)  { return s_preedit; }
size_t                g3k_ime_get_cand_count(void) { return s_cand_cnt; }
size_t                g3k_ime_get_page(void)       { return s_page; }
size_t                g3k_ime_get_page_count(void)
{
    if (s_cand_cnt == 0) return 0;
    return (s_cand_cnt + G3K_IME_PAGE_SIZE - 1) / G3K_IME_PAGE_SIZE;
}

const g3k_ime_cand_t *g3k_ime_get_cand(size_t index)
{
    return (index < s_cand_cnt) ? &s_cands[index] : NULL;
}

static g3k_ime_result_t commit_candidate_idx(size_t idx)
{
    g3k_ime_result_t res = { .handled = true, .ui_dirty = true };
    if (idx >= s_cand_cnt) return res;

    const g3k_ime_cand_t *c = &s_cands[idx];
    snprintf(res.commit, sizeof(res.commit), "%s", c->text);

    size_t cons = c->consume_len;
    if (cons >= s_pre_len) {
        g3k_ime_reset();
    } else {
        memmove(s_preedit, s_preedit + cons, s_pre_len - cons + 1);
        s_pre_len -= cons;
        refresh_candidates();
    }
    return res;
}

g3k_ime_result_t g3k_ime_pick_page_item(size_t page_item_idx)
{
    size_t idx = s_page * G3K_IME_PAGE_SIZE + page_item_idx;
    if (idx >= s_cand_cnt) {
        g3k_ime_result_t empty = {0};
        return empty;
    }
    return commit_candidate_idx(idx);
}

bool g3k_ime_turn_page(int delta)
{
    size_t pc = g3k_ime_get_page_count();
    if (pc <= 1) return false;
    if (delta > 0 && s_page + 1 < pc) { s_page++; return true; }
    if (delta < 0 && s_page > 0)      { s_page--; return true; }
    return false;
}

static const char *map_cn_punct(uint32_t lv_key)
{
    switch (lv_key) {
    case ',': return "，";
    case '.': return "。";
    case '?': return "？";
    case '!': return "！";
    case ';': return "；";
    case ':': return "：";
    case '(': return "（";
    case ')': return "）";
    case '\\': return "、";
    default:  return NULL;
    }
}

g3k_ime_result_t g3k_ime_process_key(uint32_t lv_key, uint8_t mod, uint8_t hid)
{
    g3k_ime_result_t res = {0};
    bool ctrl  = (mod & (HAL_MOD_LCTRL | HAL_MOD_RCTRL)) != 0;
    bool alt   = (mod & (HAL_MOD_LALT  | HAL_MOD_RALT))  != 0;
    bool gui   = (mod & (HAL_MOD_LGUI  | HAL_MOD_RGUI))  != 0;
    bool shift = (mod & (HAL_MOD_LSHIFT | HAL_MOD_RSHIFT)) != 0;

    if (s_mode == G3K_IME_EN) return res;
    if (ctrl || alt || gui) return res;

    /* Lowercase a..z starts or extends composition */
    if (!shift && lv_key >= 'a' && lv_key <= 'z') {
        res.handled = true;
        res.ui_dirty = true;

        /* Wubi86 5th-key smart auto-commit: if 4-char Wubi exact match exists
         * and the 5-char sequence is NOT a valid Pinyin prefix, commit #1 & start new key! */
        if (s_mode == G3K_IME_WB86 && s_pre_len == 4 && s_cand_cnt > 0 && s_cands[0].from_wubi) {
            char probe[6];
            memcpy(probe, s_preedit, 4);
            probe[4] = (char)lv_key;
            probe[5] = '\0';
            if (!has_prefix_in_table(&s_py_tbl, probe, 5)) {
                snprintf(res.commit, sizeof(res.commit), "%s", s_cands[0].text);
                s_preedit[0] = (char)lv_key;
                s_preedit[1] = '\0';
                s_pre_len = 1;
                refresh_candidates();
                return res;
            }
        }

        if (s_pre_len < G3K_IME_MAX_PREEDIT) {
            s_preedit[s_pre_len++] = (char)lv_key;
            s_preedit[s_pre_len] = '\0';
            refresh_candidates();
        }
        return res;
    }

    /* When NOT composing, map Chinese punctuation cleanly */
    if (s_pre_len == 0) {
        const char *cp = map_cn_punct(lv_key);
        if (cp) {
            res.handled = true;
            snprintf(res.commit, sizeof(res.commit), "%s", cp);
        }
        return res;
    }

    /* ---------- Active Composition Keys (s_pre_len > 0) ---------- */
    if (lv_key == LV_KEY_BACKSPACE) {
        res.handled = true;
        res.ui_dirty = true;
        s_pre_len--;
        s_preedit[s_pre_len] = '\0';
        refresh_candidates();
        return res;
    }
    if (lv_key == LV_KEY_ESC) {
        res.handled = true;
        res.ui_dirty = true;
        g3k_ime_reset();
        return res;
    }
    if (lv_key == LV_KEY_ENTER) {
        /* Commit raw English letters */
        res.handled = true;
        res.ui_dirty = true;
        snprintf(res.commit, sizeof(res.commit), "%s", s_preedit);
        g3k_ime_reset();
        return res;
    }
    if (lv_key == ' ') {
        if (s_cand_cnt > 0) {
            return commit_candidate_idx(s_page * G3K_IME_PAGE_SIZE);
        }
        res.handled = true;
        res.ui_dirty = true;
        snprintf(res.commit, sizeof(res.commit), "%s", s_preedit);
        g3k_ime_reset();
        return res;
    }
    if (lv_key >= '1' && lv_key <= '8') {
        size_t idx = s_page * G3K_IME_PAGE_SIZE + (size_t)(lv_key - '1');
        if (idx < s_cand_cnt) {
            return commit_candidate_idx(idx);
        }
        res.handled = true;
        return res;
    }
    if (lv_key == '=' || lv_key == '.' || lv_key == LV_KEY_DOWN || lv_key == LV_KEY_RIGHT || hid == 0x4E /* PgDn */) {
        res.handled = true;
        if (g3k_ime_turn_page(+1)) res.ui_dirty = true;
        return res;
    }
    if (lv_key == '-' || lv_key == ',' || lv_key == LV_KEY_UP || lv_key == LV_KEY_LEFT || hid == 0x4B /* PgUp */) {
        res.handled = true;
        if (g3k_ime_turn_page(-1)) res.ui_dirty = true;
        return res;
    }

    /* Any other printable key commits candidate #1 + appends the key */
    if (lv_key >= 0x20 && lv_key <= 0x7E) {
        res.handled = true;
        res.ui_dirty = true;
        const char *head = (s_cand_cnt > 0) ? s_cands[s_page * G3K_IME_PAGE_SIZE].text : s_preedit;
        const char *cp = map_cn_punct(lv_key);
        if (cp) {
            snprintf(res.commit, sizeof(res.commit), "%s%s", head, cp);
        } else {
            snprintf(res.commit, sizeof(res.commit), "%s%c", head, (char)lv_key);
        }
        g3k_ime_reset();
        return res;
    }

    return res;
}
