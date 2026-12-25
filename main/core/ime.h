#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    G3K_IME_EN   = 0, /* 'A'  English direct */
    G3K_IME_PY   = 1, /* '拼' Pinyin (Rime pinyin_simp) */
    G3K_IME_WB86 = 2, /* '五' Wubi86 + Pinyin mixed (Rime wubi86 + pinyin_simp) */
} g3k_ime_mode_t;

#define G3K_IME_MAX_PREEDIT  32
#define G3K_IME_MAX_CANDS    64
#define G3K_IME_PAGE_SIZE    8

typedef struct {
    char    text[52];       /* UTF-8 candidate text */
    uint8_t consume_len;    /* Number of preedit ASCII chars consumed when picked */
    bool    from_wubi;      /* True if sourced from Wubi86 table */
} g3k_ime_cand_t;

typedef struct {
    bool handled;           /* Key consumed by IME */
    bool ui_dirty;          /* Mode or preedit/candidates changed -> refresh status & bottom bar */
    char commit[64];        /* Non-empty UTF-8 string to insert into focused editor/textarea */
} g3k_ime_result_t;

/* Initialize IME engine from embedded Rime binary dictionary */
void g3k_ime_init(void);

/* Mode management */
g3k_ime_mode_t g3k_ime_get_mode(void);
g3k_ime_mode_t g3k_ime_get_cn_scheme(void); /* Last/preferred Chinese scheme: PY or WB86 */
const char    *g3k_ime_mode_label(void);    /* "A", "拼", or "五" */
void           g3k_ime_set_mode(g3k_ime_mode_t mode);
void           g3k_ime_set_cn_scheme(g3k_ime_mode_t scheme); /* PY or WB86 */
void           g3k_ime_toggle_cn_en(void);  /* Ctrl+Space: toggle A <-> 拼/五 */
void           g3k_ime_toggle_scheme(void); /* Switch between 拼 and 五 */
void           g3k_ime_cycle_mode(void);    /* Cycle A -> 拼 -> 五 -> A */

/* Active composition state (for bottom candidate bar) */
bool                  g3k_ime_is_composing(void);
const char           *g3k_ime_get_preedit(void);
size_t                g3k_ime_get_cand_count(void);
size_t                g3k_ime_get_page(void);
size_t                g3k_ime_get_page_count(void);
const g3k_ime_cand_t *g3k_ime_get_cand(size_t index);

/* Reset/cancel current preedit (e.g., on focus blur or app switch) */
void g3k_ime_reset(void);

/* Feed a key event when an editable control is focused */
g3k_ime_result_t g3k_ime_process_key(uint32_t lv_key, uint8_t mod, uint8_t hid);

/* Select a candidate by 0-based index on the current page (e.g., touch tap on bottom bar) */
g3k_ime_result_t g3k_ime_pick_page_item(size_t page_item_idx);

/* Paginate candidates (-1 prev, +1 next) */
bool g3k_ime_turn_page(int delta);

#ifdef __cplusplus
}
#endif
