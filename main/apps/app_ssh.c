#include "apps/app_ssh.h"
#include "ui/ui_shell.h"
#include "core/fonts.h"
#include "core/theme.h"
#include "core/sys_state.h"
#include "core/ssh_key.h"
#include "core/rex_client.h"
#include "hal/hal_sdcard.h"
#include "hal/hal_input.h"
#include "hal/hal_audio.h"
#include "app_config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <errno.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <netinet/tcp.h>
#include <netdb.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "mbedtls/base64.h"
#include "libssh2.h"

static const char *TAG = "app_ssh";

#define SSH_RX_RING_SZ    131072
#define SSH_TX_BUF_SZ     1024
#define TERM_SCROLL_MAX   256   /* Power-of-2 main-screen scrollback ring in PSRAM */
#define TERM_MAX_COLS     160
#define TERM_MAX_VIS_ROWS 36
#define SSH_HIST_MAX      100
#define SSH_HIST_LEN      160
#define SSH_HIST_PATH     G3K_DIR_CONFIG "/ssh_history.txt"
#define SSH_KNOWN_HOSTS   G3K_DIR_SSH "/known_hosts"

/* Cell bitfields */
#define VT_WIDE_CONT      0xFFFFFFFFU
#define VT_ATTR_BOLD      0x01U
#define VT_ATTR_DIM       0x02U
#define VT_ATTR_UNDERLINE 0x04U
#define VT_ATTR_REVERSE   0x08U
#define VT_COL_SET        0x01000000U
#define VT_RGB_MASK       0x00FFFFFFU

typedef g3k_ssh_host_t ssh_profile_t;

typedef enum {
    SSH_PROMPT_NONE = 0,
    SSH_PROMPT_USER,
    SSH_PROMPT_PASS,
} ssh_prompt_t;

typedef struct {
    uint32_t cp;     /* Unicode codepoint (0 = blank, VT_WIDE_CONT = right half of wide char) */
    uint32_t fg;     /* bit24=has_fg, bits0..23=RGB24 */
    uint32_t bg;     /* bit24=has_bg, bits0..23=RGB24, bit25..28=attr */
} vt_cell_t;

#define CELL_GET_ATTR(c)   ((uint8_t)(((c)->bg >> 25) & 0x0FU))
#define CELL_PACK_BG(rgb, has_bg, attr) \
    (((rgb) & VT_RGB_MASK) | ((has_bg) ? VT_COL_SET : 0U) | (((uint32_t)(attr) & 0x0FU) << 25))

typedef struct {
    vt_cell_t cells[TERM_MAX_COLS];
    uint32_t  gen;
} vt_row_t;

/* Fast fixed-row-pool VT100/ANSI terminal viewport (zero lv_textarea!) */
static lv_obj_t  *s_term_pane   = NULL;
static lv_obj_t  *s_row_bg[TERM_MAX_VIS_ROWS];
static lv_obj_t  *s_row_span[TERM_MAX_VIS_ROWS];
static lv_obj_t  *s_cursor_obj  = NULL;
static uint32_t   s_rendered_gen[TERM_MAX_VIS_ROWS];
static uint64_t   s_rendered_hash[TERM_MAX_VIS_ROWS];
static bool       s_rendered_valid[TERM_MAX_VIS_ROWS];
static bool       s_rendered_alt[TERM_MAX_VIS_ROWS];
static size_t     s_rendered_sb[TERM_MAX_VIS_ROWS];
static int32_t    s_last_cur_r = -999;
static int32_t    s_last_cur_c = -999;
static bool       s_last_cur_shown = false;

/* Dual-screen buffers + main scrollback ring (all allocated in PSRAM) */
static vt_row_t  *s_scroll_buf  = NULL; /* TERM_SCROLL_MAX rows */
static vt_row_t  *s_main_scr    = NULL; /* TERM_MAX_VIS_ROWS rows */
static vt_row_t  *s_alt_scr     = NULL; /* TERM_MAX_VIS_ROWS rows */
static size_t     s_scroll_cnt  = 0;    /* Total rows ever pushed into scrollback */
static int32_t    s_scroll_off  = 0;    /* 0=live bottom, >0=lines scrolled up into scrollback */
static bool       s_alt_active  = false;
static uint32_t   s_gen_seq     = 1;

/* Terminal geometry & cursor/VT100 state */
static int32_t    s_cell_w      = 10;
static int32_t    s_row_h       = 22;
static int32_t    s_vis_rows    = 24;
static int32_t    s_vis_cols    = 100;
static int32_t    s_cur_r       = 0;
static int32_t    s_cur_c       = 0;
static bool       s_pending_wrap = false;
static int32_t    s_scroll_top  = 0;
static int32_t    s_scroll_bot  = 23;
static bool       s_cursor_vis  = true;
static bool       s_autowrap    = true;
static bool       s_app_cursor  = false; /* DECCKM (?1h) */
static bool       s_dec_gfx     = false; /* ESC(0 line-drawing charset */

/* Saved cursor state (DECSC / DECRC & ?1049h) */
static int32_t    s_saved_r     = 0;
static int32_t    s_saved_c     = 0;
static uint32_t   s_saved_fg    = 0;
static uint32_t   s_saved_bg    = 0;
static uint8_t    s_saved_attr  = 0;
static int32_t    s_alt_saved_r = 0;
static int32_t    s_alt_saved_c = 0;

/* Current SGR pen */
static uint32_t   s_pen_fg      = 0;
static uint32_t   s_pen_bg      = 0;
static uint8_t    s_pen_attr    = 0;

/* ANSI/VT100 + UTF-8 parser state */
static int        s_esc_state   = 0; /* 0=normal, 1=ESC, 2=CSI, 3=OSC, 4=OSC-ESC, 5=charset, 6=DCS/APC, 7=DCS-ESC */
static char       s_csi_priv    = 0;
static int        s_csi_params[16];
static int        s_csi_nparams = 0;
static bool       s_csi_has_num = false;
static bool       s_csi_subparam = false;
static uint32_t   s_utf8_cp     = 0;
static int        s_utf8_rem    = 0;

/* Touch drag scrolling */
static int32_t    s_drag_y      = 0;
static bool       s_dragging    = false;

/* Optional Line-compose / Auth-prompt strip + Oh-My-Zsh prefix-matched history */
static lv_obj_t   *s_tx_bar  = NULL;
static lv_obj_t   *s_ps_lbl  = NULL;
static lv_obj_t   *s_tx_ta   = NULL;
static lv_timer_t *s_tmr     = NULL;

static char  (*s_hist)[SSH_HIST_LEN] = NULL;
static size_t  s_hist_cnt            = 0;
static bool    s_hist_loaded         = false;
static bool    s_hist_browsing       = false;
static int     s_hist_pos            = 0;
static char    s_hist_prefix[SSH_HIST_LEN];

typedef struct {
    uint32_t      gen;
    ssh_profile_t prof;
    bool          is_telnet;
    uint8_t       term_idx;
    uint16_t      keepalive;
    uint16_t      timeout_s;
    bool          used_caps;
    volatile bool running;
    volatile int  sock;
} ssh_worker_ctx_t;

/* SSH / Telnet session state */
static bool                  s_telnet_mode    = false;
static bool                  s_live_mode      = true;
static uint8_t               s_term_idx       = 1;
static volatile bool         s_running        = false;
static volatile bool         s_connected      = false;
static volatile uint32_t     s_session_gen    = 0;
static volatile int32_t      s_worker_cnt     = 0;
static ssh_worker_ctx_t     *s_active_ctx     = NULL;
static volatile bool         s_winch_pending  = false;
static volatile ssh_prompt_t s_prompt_mode    = SSH_PROMPT_NONE;
static ssh_prompt_t          s_last_prompt    = (ssh_prompt_t)-1;
static bool                  s_last_live      = true;
static bool                  s_ssh2_inited    = false;
static int                   s_next_host      = -1;
static int                   s_next_telnet    = -1;
static bool                  s_has_prof       = false;
static int                   s_last_hdr_st    = -1;
static char                  s_pending_toast[96];
static volatile bool         s_has_toast      = false;

static SemaphoreHandle_t s_io_mtx     = NULL;
static SemaphoreHandle_t s_prompt_sem = NULL;
static char              s_prompt_reply[96];
static bool              s_prompt_submitted = false;
static bool              s_prompt_aborted   = false;

static uint8_t      *s_rx_buf = NULL;
static size_t        s_rx_len = 0;
static uint8_t       s_tx_buf[SSH_TX_BUF_SZ];
static size_t        s_tx_len = 0;
static ssh_profile_t s_active_prof;

/* Rex session state (active when s_active_prof.mode == G3K_SSH_MODE_REX) */
static rex_client_t  *s_rex       = NULL;
static volatile bool  s_rex_dirty = false;
EXT_RAM_BSS_ATTR static rex_snapshot_t s_rex_snap;
static char           s_rex_pick_lbls[REX_MAX_BLOCKS][64];
static char           s_rex_pick_vals[REX_MAX_BLOCKS][24];
static char           s_rex_pick_ids[REX_MAX_BLOCKS][REX_ID_MAX];

static bool is_rex_mode(void)
{
    return !s_telnet_mode && s_has_prof && s_active_prof.mode == G3K_SSH_MODE_REX;
}

static bool is_telnet_mode(void)
{
    return s_telnet_mode;
}

static bool ssh_tx_queue(const void *s, size_t n);

void app_ssh_set_next_launch(int host_idx)
{
    s_next_host = host_idx;
}

void app_telnet_set_next_launch(int host_idx)
{
    s_next_telnet = host_idx;
}

static void save_ssh_prefs(void)
{
    g3k_state_lock();
    if (s_telnet_mode) g3k_state_get()->settings.telnet_live = s_live_mode;
    else               g3k_state_get()->settings.ssh_live    = s_live_mode;
    g3k_state_unlock();
    g3k_state_save_settings();
}

/* ==================== ANSI 256-COLOR & UNICODE HELPERS ==================== */
static uint32_t ansi16_rgb(int idx)
{
    static const uint32_t k_pal[16] = {
        0x1C1C1C, 0xCC5555, 0x6AA84F, 0xD4A84B,
        0x5A8FD8, 0xA876C8, 0x52B2B2, 0xB8B8B8,
        0x666666, 0xE87A7A, 0x8CD16E, 0xF0C86E,
        0x7EB4F0, 0xC89AE8, 0x76D4D4, 0xE6E6E6,
    };
    return k_pal[idx & 15];
}

static uint32_t xterm256_rgb(int n)
{
    if (n < 0) n = 0;
    if (n < 16) return ansi16_rgb(n);
    if (n < 232) {
        int c = n - 16;
        static const uint8_t lvl[6] = { 0, 95, 135, 175, 215, 255 };
        uint32_t r = lvl[(c / 36) % 6];
        uint32_t g = lvl[(c / 6) % 6];
        uint32_t b = lvl[c % 6];
        return (r << 16) | (g << 8) | b;
    }
    uint32_t v = (uint32_t)(8 + (n - 232) * 10);
    if (v > 255) v = 255;
    return (v << 16) | (v << 8) | v;
}

static int unicode_width(uint32_t cp)
{
    return g3k_unicode_cell_width(cp);
}

static size_t encode_utf8(uint32_t cp, char out[4])
{
    if (cp == 0 || cp == VT_WIDE_CONT) { out[0] = ' '; return 1; }
    if (cp < 0x80) {
        out[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800) {
        out[0] = (char)(0xC0 | (cp >> 6));
        out[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        out[0] = (char)(0xE0 | (cp >> 12));
        out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    out[0] = (char)(0xF0 | ((cp >> 18) & 0x07));
    out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    out[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
    out[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

static uint32_t dec_gfx_map(uint8_t c)
{
    switch (c) {
    case 'j': return 0x2518; /* ┘ */
    case 'k': return 0x2510; /* ┐ */
    case 'l': return 0x250C; /* ┌ */
    case 'm': return 0x2514; /* └ */
    case 'n': return 0x253C; /* ┼ */
    case 'q': return 0x2500; /* ─ */
    case 't': return 0x251C; /* ├ */
    case 'u': return 0x2524; /* ┤ */
    case 'v': return 0x2534; /* ┴ */
    case 'w': return 0x252C; /* ┬ */
    case 'x': return 0x2502; /* │ */
    case 'a': return 0x2592; /* ▒ */
    case '`': return 0x25C6; /* ◆ */
    default:  return (uint32_t)c;
    }
}

/* ==================== VT100 2D SCREEN ENGINE ==================== */
static inline vt_row_t *active_scr(void)
{
    return s_alt_active ? s_alt_scr : s_main_scr;
}

static inline vt_cell_t blank_cell(void)
{
    vt_cell_t c;
    c.cp = ' ';
    c.fg = 0;
    c.bg = CELL_PACK_BG(s_pen_bg & VT_RGB_MASK, (s_pen_bg & VT_COL_SET) != 0, 0);
    return c;
}

static void vt_clear_row_range(vt_row_t *row, int32_t c0, int32_t c1)
{
    if (!row) return;
    if (c0 < 0) c0 = 0;
    if (c1 > TERM_MAX_COLS) c1 = TERM_MAX_COLS;
    vt_cell_t b = blank_cell();
    for (int32_t c = c0; c < c1; c++) row->cells[c] = b;
    row->gen = ++s_gen_seq;
}

static void vt_clear_screen_buf(vt_row_t *scr)
{
    if (!scr) return;
    for (int32_t r = 0; r < TERM_MAX_VIS_ROWS; r++) {
        vt_clear_row_range(&scr[r], 0, TERM_MAX_COLS);
    }
}

static void term_invalidate_rows(void)
{
    for (int i = 0; i < TERM_MAX_VIS_ROWS; i++) {
        s_rendered_gen[i]   = 0;
        s_rendered_hash[i]  = 0;
        s_rendered_valid[i] = false;
        s_rendered_sb[i]    = (size_t)-1;
    }
    s_last_cur_r     = -999;
    s_last_cur_c     = -999;
    s_last_cur_shown = false;
}

static void term_clear_all(void)
{
    if (s_main_scr) vt_clear_screen_buf(s_main_scr);
    if (s_alt_scr)  vt_clear_screen_buf(s_alt_scr);
    if (s_scroll_buf) memset(s_scroll_buf, 0, TERM_SCROLL_MAX * sizeof(vt_row_t));
    s_scroll_cnt   = 0;
    s_scroll_off   = 0;
    s_alt_active   = false;
    s_cur_r        = 0;
    s_cur_c        = 0;
    s_pending_wrap = false;
    s_scroll_top   = 0;
    s_scroll_bot   = s_vis_rows > 0 ? (s_vis_rows - 1) : 23;
    s_cursor_vis   = true;
    s_autowrap     = true;
    s_app_cursor   = false;
    s_dec_gfx      = false;
    s_pen_fg       = 0;
    s_pen_bg       = 0;
    s_pen_attr     = 0;
    s_esc_state    = 0;
    s_utf8_rem     = 0;
    term_invalidate_rows();
}

static void vt_push_scrollback(const vt_row_t *row)
{
    if (!s_scroll_buf || !row) return;
    vt_row_t *dst = &s_scroll_buf[s_scroll_cnt & (TERM_SCROLL_MAX - 1)];
    *dst = *row;
    dst->gen = ++s_gen_seq;
    s_scroll_cnt++;
}

static void vt_scroll_up_region(int32_t top, int32_t bot, int32_t n)
{
    vt_row_t *scr = active_scr();
    if (!scr || n <= 0) return;
    if (top < 0) top = 0;
    if (bot >= s_vis_rows) bot = s_vis_rows - 1;
    if (top > bot) return;
    int32_t span = bot - top + 1;
    if (n > span) n = span;

    /* Push evicted top lines to scrollback when scrolling the full main screen */
    if (!s_alt_active && top == 0 && bot == s_vis_rows - 1) {
        for (int32_t i = 0; i < n; i++) {
            vt_push_scrollback(&scr[i]);
        }
    }

    for (int32_t r = top; r <= bot - n; r++) {
        scr[r] = scr[r + n];
        scr[r].gen = ++s_gen_seq;
    }
    for (int32_t r = bot - n + 1; r <= bot; r++) {
        vt_clear_row_range(&scr[r], 0, TERM_MAX_COLS);
    }
}

static void vt_scroll_down_region(int32_t top, int32_t bot, int32_t n)
{
    vt_row_t *scr = active_scr();
    if (!scr || n <= 0) return;
    if (top < 0) top = 0;
    if (bot >= s_vis_rows) bot = s_vis_rows - 1;
    if (top > bot) return;
    int32_t span = bot - top + 1;
    if (n > span) n = span;

    for (int32_t r = bot; r >= top + n; r--) {
        scr[r] = scr[r - n];
        scr[r].gen = ++s_gen_seq;
    }
    for (int32_t r = top; r < top + n; r++) {
        vt_clear_row_range(&scr[r], 0, TERM_MAX_COLS);
    }
}

static void vt_index(void)
{
    s_pending_wrap = false;
    if (s_cur_r == s_scroll_bot) {
        vt_scroll_up_region(s_scroll_top, s_scroll_bot, 1);
    } else if (s_cur_r + 1 < s_vis_rows) {
        s_cur_r++;
    }
}

static void vt_rev_index(void)
{
    s_pending_wrap = false;
    if (s_cur_r == s_scroll_top) {
        vt_scroll_down_region(s_scroll_top, s_scroll_bot, 1);
    } else if (s_cur_r > 0) {
        s_cur_r--;
    }
}

static void vt_put_codepoint(uint32_t cp)
{
    vt_row_t *scr = active_scr();
    if (!scr) return;

    int w = unicode_width(cp);
    if (w <= 0) return;

    if (s_pending_wrap) {
        s_pending_wrap = false;
        if (s_autowrap) {
            s_cur_c = 0;
            vt_index();
        }
    }

    if (w == 2 && s_cur_c + 1 >= s_vis_cols) {
        if (s_autowrap) {
            vt_clear_row_range(&scr[s_cur_r], s_cur_c, s_vis_cols);
            s_cur_c = 0;
            vt_index();
        } else {
            s_cur_c = s_vis_cols - 2;
            if (s_cur_c < 0) s_cur_c = 0;
        }
    }

    if (s_cur_r < 0) s_cur_r = 0;
    if (s_cur_r >= s_vis_rows) s_cur_r = s_vis_rows - 1;
    if (s_cur_c < 0) s_cur_c = 0;
    if (s_cur_c >= s_vis_cols) s_cur_c = s_vis_cols - 1;

    vt_row_t *row = &scr[s_cur_r];
    /* If overwriting the right half of a previous wide char, blank its left half */
    if (row->cells[s_cur_c].cp == VT_WIDE_CONT && s_cur_c > 0) {
        row->cells[s_cur_c - 1].cp = ' ';
    }
    /* If overwriting the left half of a previous wide char, blank its right half */
    if (s_cur_c + 1 < s_vis_cols && row->cells[s_cur_c + 1].cp == VT_WIDE_CONT) {
        row->cells[s_cur_c + 1].cp = ' ';
    }

    vt_cell_t cell;
    cell.cp = cp;
    cell.fg = s_pen_fg;
    cell.bg = CELL_PACK_BG(s_pen_bg & VT_RGB_MASK, (s_pen_bg & VT_COL_SET) != 0, s_pen_attr);
    row->cells[s_cur_c] = cell;

    if (w == 2 && s_cur_c + 1 < s_vis_cols) {
        if (s_cur_c + 2 < s_vis_cols && row->cells[s_cur_c + 2].cp == VT_WIDE_CONT) {
            row->cells[s_cur_c + 2].cp = ' ';
        }
        vt_cell_t cont = cell;
        cont.cp = VT_WIDE_CONT;
        row->cells[s_cur_c + 1] = cont;
    }
    row->gen = ++s_gen_seq;

    if (s_cur_c + w >= s_vis_cols) {
        s_cur_c = s_vis_cols - 1;
        if (s_autowrap) s_pending_wrap = true;
    } else {
        s_cur_c += w;
    }
}

static void vt_apply_sgr(void)
{
    int n = s_csi_nparams;
    if (n == 0) {
        s_pen_fg = 0;
        s_pen_bg = 0;
        s_pen_attr = 0;
        return;
    }
    for (int i = 0; i < n; i++) {
        int p = s_csi_params[i];
        if (p == 0) {
            s_pen_fg = 0;
            s_pen_bg = 0;
            s_pen_attr = 0;
        } else if (p == 1)  { s_pen_attr |= VT_ATTR_BOLD; }
        else if (p == 2)    { s_pen_attr |= VT_ATTR_DIM; }
        else if (p == 4)    { s_pen_attr |= VT_ATTR_UNDERLINE; }
        else if (p == 7)    { s_pen_attr |= VT_ATTR_REVERSE; }
        else if (p == 22)   { s_pen_attr &= (uint8_t)~(VT_ATTR_BOLD | VT_ATTR_DIM); }
        else if (p == 24)   { s_pen_attr &= (uint8_t)~VT_ATTR_UNDERLINE; }
        else if (p == 27)   { s_pen_attr &= (uint8_t)~VT_ATTR_REVERSE; }
        else if (p >= 30 && p <= 37)   { s_pen_fg = VT_COL_SET | ansi16_rgb(p - 30); }
        else if (p >= 90 && p <= 97)   { s_pen_fg = VT_COL_SET | ansi16_rgb(8 + (p - 90)); }
        else if (p == 39)              { s_pen_fg = 0; }
        else if (p >= 40 && p <= 47)   { s_pen_bg = VT_COL_SET | ansi16_rgb(p - 40); }
        else if (p >= 100 && p <= 107) { s_pen_bg = VT_COL_SET | ansi16_rgb(8 + (p - 100)); }
        else if (p == 49)              { s_pen_bg = 0; }
        else if ((p == 38 || p == 48) && i + 1 < n) {
            bool is_bg = (p == 48);
            int mode = s_csi_params[i + 1];
            if (mode == 5 && i + 2 < n) {
                uint32_t col = VT_COL_SET | xterm256_rgb(s_csi_params[i + 2]);
                if (is_bg) s_pen_bg = col; else s_pen_fg = col;
                i += 2;
            } else if (mode == 2 && i + 4 < n) {
                uint32_t r = (uint32_t)(s_csi_params[i + 2] & 0xFF);
                uint32_t g = (uint32_t)(s_csi_params[i + 3] & 0xFF);
                uint32_t b = (uint32_t)(s_csi_params[i + 4] & 0xFF);
                uint32_t col = VT_COL_SET | (r << 16) | (g << 8) | b;
                if (is_bg) s_pen_bg = col; else s_pen_fg = col;
                i += 4;
            }
        }
    }
}

static void vt_enter_alt_screen(bool save_cur)
{
    if (s_alt_active) return;
    if (save_cur) {
        s_alt_saved_r = s_cur_r;
        s_alt_saved_c = s_cur_c;
    }
    s_alt_active   = true;
    s_scroll_off   = 0;
    s_scroll_top   = 0;
    s_scroll_bot   = s_vis_rows - 1;
    s_cur_r        = 0;
    s_cur_c        = 0;
    s_pending_wrap = false;
    vt_clear_screen_buf(s_alt_scr);
    term_invalidate_rows();
}

static void vt_leave_alt_screen(bool restore_cur)
{
    if (!s_alt_active) return;
    s_alt_active   = false;
    s_scroll_off   = 0;
    s_scroll_top   = 0;
    s_scroll_bot   = s_vis_rows - 1;
    s_pending_wrap = false;
    if (restore_cur) {
        s_cur_r = s_alt_saved_r;
        s_cur_c = s_alt_saved_c;
        if (s_cur_r >= s_vis_rows) s_cur_r = s_vis_rows - 1;
        if (s_cur_c >= s_vis_cols) s_cur_c = s_vis_cols - 1;
    }
    term_invalidate_rows();
}

static void vt_exec_csi(uint8_t fin)
{
    vt_row_t *scr = active_scr();
    if (!scr) return;

    int p0 = (s_csi_nparams >= 1) ? s_csi_params[0] : 0;
    int p1 = (s_csi_nparams >= 2) ? s_csi_params[1] : 0;

    if (s_csi_priv == '?') {
        bool set = (fin == 'h');
        if (fin == 'h' || fin == 'l') {
            for (int i = 0; i < (s_csi_nparams > 0 ? s_csi_nparams : 1); i++) {
                int m = (i < s_csi_nparams) ? s_csi_params[i] : 0;
                switch (m) {
                case 1:    s_app_cursor = set; break;
                case 7:    s_autowrap   = set; break;
                case 25:   s_cursor_vis = set; break;
                case 47:
                case 1047: if (set) vt_enter_alt_screen(false); else vt_leave_alt_screen(false); break;
                case 1049: if (set) vt_enter_alt_screen(true);  else vt_leave_alt_screen(true);  break;
                default: break;
                }
            }
        }
        return;
    }

    if (s_csi_priv != 0) return; /* Ignore '>' / '=' / '<' private queries cleanly */

    switch (fin) {
    case 'A': { /* CUU */
        int n = p0 > 0 ? p0 : 1;
        s_pending_wrap = false;
        s_cur_r -= n;
        if (s_cur_r < s_scroll_top && (s_cur_r + n) >= s_scroll_top) s_cur_r = s_scroll_top;
        if (s_cur_r < 0) s_cur_r = 0;
        break;
    }
    case 'B': { /* CUD */
        int n = p0 > 0 ? p0 : 1;
        s_pending_wrap = false;
        s_cur_r += n;
        if (s_cur_r > s_scroll_bot && (s_cur_r - n) <= s_scroll_bot) s_cur_r = s_scroll_bot;
        if (s_cur_r >= s_vis_rows) s_cur_r = s_vis_rows - 1;
        break;
    }
    case 'C': { /* CUF */
        int n = p0 > 0 ? p0 : 1;
        s_pending_wrap = false;
        s_cur_c += n;
        if (s_cur_c >= s_vis_cols) s_cur_c = s_vis_cols - 1;
        break;
    }
    case 'D': { /* CUB */
        int n = p0 > 0 ? p0 : 1;
        s_pending_wrap = false;
        s_cur_c -= n;
        if (s_cur_c < 0) s_cur_c = 0;
        break;
    }
    case 'E': { /* CNL */
        int n = p0 > 0 ? p0 : 1;
        s_pending_wrap = false;
        s_cur_c = 0;
        s_cur_r += n;
        if (s_cur_r >= s_vis_rows) s_cur_r = s_vis_rows - 1;
        break;
    }
    case 'F': { /* CPL */
        int n = p0 > 0 ? p0 : 1;
        s_pending_wrap = false;
        s_cur_c = 0;
        s_cur_r -= n;
        if (s_cur_r < 0) s_cur_r = 0;
        break;
    }
    case 'G':
    case '`': { /* CHA */
        int c = (p0 > 0 ? p0 - 1 : 0);
        s_pending_wrap = false;
        if (c < 0) c = 0;
        if (c >= s_vis_cols) c = s_vis_cols - 1;
        s_cur_c = c;
        break;
    }
    case 'd': { /* VPA */
        int r = (p0 > 0 ? p0 - 1 : 0);
        s_pending_wrap = false;
        if (r < 0) r = 0;
        if (r >= s_vis_rows) r = s_vis_rows - 1;
        s_cur_r = r;
        break;
    }
    case 'H':
    case 'f': { /* CUP / HVP */
        int r = (p0 > 0 ? p0 - 1 : 0);
        int c = (p1 > 0 ? p1 - 1 : 0);
        s_pending_wrap = false;
        if (r < 0) r = 0;
        if (r >= s_vis_rows) r = s_vis_rows - 1;
        if (c < 0) c = 0;
        if (c >= s_vis_cols) c = s_vis_cols - 1;
        s_cur_r = r;
        s_cur_c = c;
        break;
    }
    case 'J': { /* ED */
        if (p0 == 0) {
            vt_clear_row_range(&scr[s_cur_r], s_cur_c, TERM_MAX_COLS);
            for (int32_t r = s_cur_r + 1; r < s_vis_rows; r++) {
                vt_clear_row_range(&scr[r], 0, TERM_MAX_COLS);
            }
        } else if (p0 == 1) {
            for (int32_t r = 0; r < s_cur_r; r++) {
                vt_clear_row_range(&scr[r], 0, TERM_MAX_COLS);
            }
            vt_clear_row_range(&scr[s_cur_r], 0, s_cur_c + 1);
        } else if (p0 == 2 || p0 == 3) {
            vt_clear_screen_buf(scr);
            if (p0 == 3 && !s_alt_active) {
                s_scroll_cnt = 0;
                s_scroll_off = 0;
            }
        }
        break;
    }
    case 'K': { /* EL */
        if (p0 == 0)      vt_clear_row_range(&scr[s_cur_r], s_cur_c, TERM_MAX_COLS);
        else if (p0 == 1) vt_clear_row_range(&scr[s_cur_r], 0, s_cur_c + 1);
        else if (p0 == 2) vt_clear_row_range(&scr[s_cur_r], 0, TERM_MAX_COLS);
        break;
    }
    case 'L': { /* IL */
        int n = p0 > 0 ? p0 : 1;
        if (s_cur_r >= s_scroll_top && s_cur_r <= s_scroll_bot) {
            vt_scroll_down_region(s_cur_r, s_scroll_bot, n);
        }
        break;
    }
    case 'M': { /* DL */
        int n = p0 > 0 ? p0 : 1;
        if (s_cur_r >= s_scroll_top && s_cur_r <= s_scroll_bot) {
            vt_scroll_up_region(s_cur_r, s_scroll_bot, n);
        }
        break;
    }
    case '@': { /* ICH */
        int n = p0 > 0 ? p0 : 1;
        vt_row_t *row = &scr[s_cur_r];
        if (n > s_vis_cols - s_cur_c) n = s_vis_cols - s_cur_c;
        for (int32_t c = s_vis_cols - 1; c >= s_cur_c + n; c--) {
            row->cells[c] = row->cells[c - n];
        }
        vt_clear_row_range(row, s_cur_c, s_cur_c + n);
        break;
    }
    case 'P': { /* DCH */
        int n = p0 > 0 ? p0 : 1;
        vt_row_t *row = &scr[s_cur_r];
        if (n > s_vis_cols - s_cur_c) n = s_vis_cols - s_cur_c;
        for (int32_t c = s_cur_c; c < s_vis_cols - n; c++) {
            row->cells[c] = row->cells[c + n];
        }
        vt_clear_row_range(row, s_vis_cols - n, s_vis_cols);
        break;
    }
    case 'X': { /* ECH */
        int n = p0 > 0 ? p0 : 1;
        int32_t end = s_cur_c + n;
        if (end > s_vis_cols) end = s_vis_cols;
        vt_clear_row_range(&scr[s_cur_r], s_cur_c, end);
        break;
    }
    case 'S': { /* SU */
        vt_scroll_up_region(s_scroll_top, s_scroll_bot, p0 > 0 ? p0 : 1);
        break;
    }
    case 'T': { /* SD */
        vt_scroll_down_region(s_scroll_top, s_scroll_bot, p0 > 0 ? p0 : 1);
        break;
    }
    case 'r': { /* DECSTBM */
        int top = (p0 > 0 ? p0 - 1 : 0);
        int bot = (p1 > 0 ? p1 - 1 : s_vis_rows - 1);
        if (top < 0) top = 0;
        if (bot >= s_vis_rows) bot = s_vis_rows - 1;
        if (top < bot) {
            s_scroll_top = top;
            s_scroll_bot = bot;
        } else {
            s_scroll_top = 0;
            s_scroll_bot = s_vis_rows - 1;
        }
        s_cur_r = 0;
        s_cur_c = 0;
        s_pending_wrap = false;
        break;
    }
    case 's': {
        s_saved_r = s_cur_r; s_saved_c = s_cur_c;
        s_saved_fg = s_pen_fg; s_saved_bg = s_pen_bg; s_saved_attr = s_pen_attr;
        break;
    }
    case 'u': {
        s_cur_r = s_saved_r; s_cur_c = s_saved_c;
        s_pen_fg = s_saved_fg; s_pen_bg = s_saved_bg; s_pen_attr = s_saved_attr;
        if (s_cur_r >= s_vis_rows) s_cur_r = s_vis_rows - 1;
        if (s_cur_c >= s_vis_cols) s_cur_c = s_vis_cols - 1;
        s_pending_wrap = false;
        break;
    }
    case 'm':
        vt_apply_sgr();
        break;
    case 'n': { /* DSR */
        if (p0 == 6) {
            char rep[24];
            int rn = snprintf(rep, sizeof(rep), "\x1b[%d;%dR", (int)(s_cur_r + 1), (int)(s_cur_c + 1));
            if (rn > 0) ssh_tx_queue(rep, (size_t)rn);
        } else if (p0 == 5) {
            ssh_tx_queue("\x1b[0n", 4);
        }
        break;
    }
    case 'c': { /* DA1 */
        if (p0 == 0) {
            ssh_tx_queue("\x1b[?1;2c", 7);
        }
        break;
    }
    default:
        break;
    }
}

static void term_feed_bytes(const uint8_t *buf, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        uint8_t c = buf[i];

        /* Standard VT100 CAN (0x18) / SUB (0x1A): immediately cancel any in-flight escape/UTF-8 */
        if (c == 0x18 || c == 0x1A) {
            s_esc_state = 0;
            s_utf8_rem  = 0;
            continue;
        }

        if (s_esc_state == 1) {
            if (c == '[') {
                s_esc_state    = 2;
                s_csi_priv     = 0;
                s_csi_nparams  = 0;
                s_csi_has_num  = false;
                s_csi_subparam = false;
                s_csi_params[0] = 0;
                continue;
            }
            if (c == ']') { s_esc_state = 3; continue; }
            if (c == 'P' || c == '_' || c == '^') { s_esc_state = 6; continue; }
            if (c == '(' || c == ')' || c == '*' || c == '+') { s_esc_state = 5; continue; }
            if (c == '7') {
                s_saved_r = s_cur_r; s_saved_c = s_cur_c;
                s_saved_fg = s_pen_fg; s_saved_bg = s_pen_bg; s_saved_attr = s_pen_attr;
            } else if (c == '8') {
                s_cur_r = s_saved_r; s_cur_c = s_saved_c;
                s_pen_fg = s_saved_fg; s_pen_bg = s_saved_bg; s_pen_attr = s_saved_attr;
                if (s_cur_r >= s_vis_rows) s_cur_r = s_vis_rows - 1;
                if (s_cur_c >= s_vis_cols) s_cur_c = s_vis_cols - 1;
                s_pending_wrap = false;
            } else if (c == 'D') {
                vt_index();
            } else if (c == 'M') {
                vt_rev_index();
            } else if (c == 'E') {
                s_cur_c = 0;
                vt_index();
            } else if (c == 'c') {
                term_clear_all();
            }
            s_esc_state = 0;
            continue;
        }

        if (s_esc_state == 2) { /* CSI */
            if (c == '?' || c == '>' || c == '=' || c == '<') {
                if (s_csi_nparams == 0 && !s_csi_has_num) s_csi_priv = (char)c;
                continue;
            }
            if (c >= '0' && c <= '9') {
                if (!s_csi_subparam) {
                    if (!s_csi_has_num) {
                        if (s_csi_nparams < 16) s_csi_params[s_csi_nparams] = 0;
                        s_csi_has_num = true;
                    }
                    if (s_csi_nparams < 16) {
                        s_csi_params[s_csi_nparams] = s_csi_params[s_csi_nparams] * 10 + (c - '0');
                    }
                }
                continue;
            }
            if (c == ':') {
                s_csi_subparam = true;
                continue;
            }
            if (c == ';') {
                if (!s_csi_has_num && s_csi_nparams < 16) s_csi_params[s_csi_nparams] = 0;
                if (s_csi_nparams < 16) s_csi_nparams++;
                s_csi_has_num  = false;
                s_csi_subparam = false;
                continue;
            }
            if (c >= 0x20 && c <= 0x2F) continue; /* Intermediate bytes */
            if (c >= 0x40 && c <= 0x7E) {
                if (s_csi_has_num && s_csi_nparams < 16) s_csi_nparams++;
                vt_exec_csi(c);
                s_esc_state = 0;
                continue;
            }
            s_esc_state = 0;
            continue;
        }

        if (s_esc_state == 3) { /* OSC */
            if (c == 0x07)      s_esc_state = 0;
            else if (c == 0x1B) s_esc_state = 4;
            continue;
        }
        if (s_esc_state == 4) { s_esc_state = 0; continue; }
        if (s_esc_state == 5) {
            s_dec_gfx = (c == '0');
            s_esc_state = 0;
            continue;
        }
        if (s_esc_state == 6) { /* DCS / APC / PM (ignore Kitty/Sixel probes until ST) */
            if (c == 0x1B) s_esc_state = 7;
            else if (c == 0x07) s_esc_state = 0;
            continue;
        }
        if (s_esc_state == 7) { s_esc_state = 0; continue; }

        /* Normal character / control byte */
        if (c == 0x1B) { s_esc_state = 1; s_utf8_rem = 0; continue; }
        if (c == '\r') { s_cur_c = 0; s_pending_wrap = false; s_utf8_rem = 0; continue; }
        if (c == '\n' || c == '\v' || c == '\f') { vt_index(); s_utf8_rem = 0; continue; }
        if (c == '\b') {
            s_pending_wrap = false;
            if (s_cur_c > 0) s_cur_c--;
            s_utf8_rem = 0;
            continue;
        }
        if (c == '\t') {
            s_pending_wrap = false;
            int32_t next = (s_cur_c + 8) & ~7;
            if (next >= s_vis_cols) next = s_vis_cols - 1;
            s_cur_c = next;
            s_utf8_rem = 0;
            continue;
        }
        if (c < 0x20 || c == 0x7F) { s_utf8_rem = 0; continue; }

        /* UTF-8 multi-byte decode */
        if (c < 0x80) {
            s_utf8_rem = 0;
            uint32_t cp = s_dec_gfx ? dec_gfx_map(c) : (uint32_t)c;
            vt_put_codepoint(cp);
        } else if ((c & 0xE0) == 0xC0) {
            s_utf8_cp = c & 0x1F; s_utf8_rem = 1;
        } else if ((c & 0xF0) == 0xE0) {
            s_utf8_cp = c & 0x0F; s_utf8_rem = 2;
        } else if ((c & 0xF8) == 0xF0) {
            s_utf8_cp = c & 0x07; s_utf8_rem = 3;
        } else if ((c & 0xC0) == 0x80 && s_utf8_rem > 0) {
            s_utf8_cp = (s_utf8_cp << 6) | (c & 0x3F);
            if (--s_utf8_rem == 0) {
                vt_put_codepoint(s_utf8_cp);
            }
        } else {
            s_utf8_rem = 0;
        }
    }
}

/* Fast FNV-1a content hash so unchanged TUI redraws skip LVGL spangroup rebuilds */
static uint64_t hash_vt_row(const vt_row_t *row, int32_t vis_cols)
{
    if (!row) return 0;
    int32_t n = vis_cols < TERM_MAX_COLS ? vis_cols : TERM_MAX_COLS;
    const uint8_t *p = (const uint8_t *)row->cells;
    size_t bytes = (size_t)n * sizeof(vt_cell_t);
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < bytes; i++) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static void span_apply_run(lv_obj_t *sg, uint32_t *span_idx, const char *txt,
                           uint32_t col, uint8_t opa, bool ul)
{
    uint32_t cnt = lv_spangroup_get_span_count(sg);
    lv_span_t *sp = (*span_idx < cnt) ? lv_spangroup_get_child(sg, (int32_t)*span_idx)
                                      : lv_spangroup_add_span(sg);
    if (!sp) return;
    lv_span_set_text(sp, txt);
    lv_style_t *st = lv_span_get_style(sp);
    lv_style_set_text_color(st, lv_color_hex(col));
    lv_style_set_text_opa(st, opa);
    lv_style_set_text_decor(st, ul ? LV_TEXT_DECOR_UNDERLINE : LV_TEXT_DECOR_NONE);
    (*span_idx)++;
}

static void span_trim_excess(lv_obj_t *sg, uint32_t keep)
{
    while (lv_spangroup_get_span_count(sg) > keep) {
        lv_span_t *sp = lv_spangroup_get_child(sg, (int32_t)(lv_spangroup_get_span_count(sg) - 1));
        if (!sp) break;
        lv_spangroup_delete_span(sg, sp);
    }
}

/* ==================== FAST INCREMENTAL SPANGROUP RENDERER ==================== */
static void term_render_row(int vis_i, const vt_row_t *row)
{
    lv_obj_t *sg = s_row_span[vis_i];
    lv_obj_t *bg = s_row_bg[vis_i];
    if (!sg) return;

    if (!row) {
        span_trim_excess(sg, 0);
        if (bg) lv_obj_add_flag(bg, LV_OBJ_FLAG_HIDDEN);
        lv_spangroup_refresh(sg);
        return;
    }

    lv_color_t def_fg = G3K_COL_TERM_FG;
    lv_color_t def_bg = G3K_COL_TERM_BG;
    uint32_t def_fg_rgb = ((uint32_t)def_fg.red << 16) | ((uint32_t)def_fg.green << 8) | def_fg.blue;
    uint32_t def_bg_rgb = ((uint32_t)def_bg.red << 16) | ((uint32_t)def_bg.green << 8) | def_bg.blue;

    /* Find last non-blank / styled column so trailing empty spaces are skipped cleanly */
    int32_t last_c = -1;
    int32_t hl_start = -1, hl_end = -1;
    uint32_t hl_rgb = def_fg_rgb;

    for (int32_t c = 0; c < s_vis_cols && c < TERM_MAX_COLS; c++) {
        const vt_cell_t *cell = &row->cells[c];
        uint8_t attr = CELL_GET_ATTR(cell);
        bool has_bg = ((cell->bg & VT_COL_SET) != 0) || ((attr & VT_ATTR_REVERSE) != 0);
        if (has_bg) {
            uint32_t bgr = (attr & VT_ATTR_REVERSE)
                           ? ((cell->fg & VT_COL_SET) ? (cell->fg & VT_RGB_MASK) : def_fg_rgb)
                           : (cell->bg & VT_RGB_MASK);
            if (hl_start < 0) {
                hl_start = c;
                hl_end   = c + 1;
                hl_rgb   = bgr;
            } else if (c == hl_end && bgr == hl_rgb) {
                hl_end = c + 1;
            }
        }
        if ((cell->cp != 0 && cell->cp != ' ') || has_bg) {
            last_c = c;
        }
    }

    if (bg) {
        if (hl_start >= 0 && hl_end > hl_start) {
            lv_obj_set_pos(bg, 14 + hl_start * s_cell_w, 8 + vis_i * s_row_h);
            lv_obj_set_size(bg, (hl_end - hl_start) * s_cell_w, s_row_h);
            lv_obj_set_style_bg_color(bg, lv_color_hex(hl_rgb), 0);
            lv_obj_remove_flag(bg, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(bg, LV_OBJ_FLAG_HIDDEN);
        }
    }

    if (last_c < 0) {
        span_trim_excess(sg, 0);
        lv_spangroup_refresh(sg);
        return;
    }

    char run[TERM_MAX_COLS * 4 + 4];
    size_t rlen = 0;
    uint32_t cur_col = 0;
    uint8_t  cur_opa = LV_OPA_COVER;
    bool     cur_ul  = false;
    bool     has_run = false;
    uint32_t span_idx = 0;

    for (int32_t c = 0; c <= last_c; c++) {
        const vt_cell_t *cell = &row->cells[c];
        if (cell->cp == VT_WIDE_CONT) continue;

        uint8_t attr = CELL_GET_ATTR(cell);
        bool rev = (attr & VT_ATTR_REVERSE) != 0;
        uint32_t fg_rgb = (cell->fg & VT_COL_SET) ? (cell->fg & VT_RGB_MASK) : def_fg_rgb;
        uint32_t bg_rgb = (cell->bg & VT_COL_SET) ? (cell->bg & VT_RGB_MASK) : def_bg_rgb;
        uint32_t eff_fg = rev ? bg_rgb : fg_rgb;
        if (!rev && (attr & VT_ATTR_BOLD) && !(cell->fg & VT_COL_SET)) {
            eff_fg = 0xE6E6E6;
        }
        uint8_t eff_opa = (!rev && (attr & VT_ATTR_DIM)) ? LV_OPA_60 : LV_OPA_COVER;
        bool    eff_ul  = (attr & VT_ATTR_UNDERLINE) != 0;

        if (has_run && (eff_fg != cur_col || eff_opa != cur_opa || eff_ul != cur_ul || rlen + 6 >= sizeof(run))) {
            run[rlen] = '\0';
            span_apply_run(sg, &span_idx, run, cur_col, cur_opa, cur_ul);
            rlen = 0;
        }

        cur_col = eff_fg;
        cur_opa = eff_opa;
        cur_ul  = eff_ul;
        has_run = true;

        char u8[4];
        size_t ulen = encode_utf8(cell->cp, u8);
        memcpy(run + rlen, u8, ulen);
        rlen += ulen;
    }

    if (has_run && rlen > 0) {
        run[rlen] = '\0';
        span_apply_run(sg, &span_idx, run, cur_col, cur_opa, cur_ul);
    }

    span_trim_excess(sg, span_idx);
    lv_spangroup_refresh(sg);
}

static void term_render(void)
{
    if (!s_main_scr || !s_term_pane) return;

    int32_t max_sb = s_alt_active ? 0 : (int32_t)(s_scroll_cnt < TERM_SCROLL_MAX ? s_scroll_cnt : TERM_SCROLL_MAX);
    if (s_scroll_off < 0) s_scroll_off = 0;
    if (s_scroll_off > max_sb) s_scroll_off = max_sb;

    vt_row_t *scr = active_scr();
    for (int i = 0; i < s_vis_rows && i < TERM_MAX_VIS_ROWS; i++) {
        const vt_row_t *row = NULL;
        size_t key_id = (size_t)i;
        if (!s_alt_active && s_scroll_off > 0) {
            int32_t idx_from_sb = i - s_scroll_off;
            if (idx_from_sb < 0) {
                /* Row comes from scrollback ring */
                size_t sb_idx = s_scroll_cnt + (size_t)idx_from_sb;
                row = &s_scroll_buf[sb_idx & (TERM_SCROLL_MAX - 1)];
                key_id = 0x100000U + sb_idx;
            } else {
                row = &scr[idx_from_sb];
                key_id = (size_t)idx_from_sb;
            }
        } else {
            row = &scr[i];
        }

        uint32_t g = row ? row->gen : 0;
        if (!s_rendered_valid[i] || s_rendered_gen[i] != g ||
            s_rendered_alt[i] != s_alt_active || s_rendered_sb[i] != key_id) {
            uint64_t h = hash_vt_row(row, s_vis_cols);
            if (!s_rendered_valid[i] || h != s_rendered_hash[i]) {
                term_render_row(i, row);
                s_rendered_hash[i]  = h;
                s_rendered_valid[i] = true;
            }
            s_rendered_gen[i] = g;
            s_rendered_alt[i] = s_alt_active;
            s_rendered_sb[i]  = key_id;
        }
    }

    if (s_cursor_obj) {
        bool show = s_cursor_vis && s_scroll_off == 0 && s_cur_r >= 0 && s_cur_r < s_vis_rows;
        if (show != s_last_cur_shown || (show && (s_cur_r != s_last_cur_r || s_cur_c != s_last_cur_c))) {
            if (show) {
                lv_obj_set_pos(s_cursor_obj, 14 + s_cur_c * s_cell_w, 8 + s_cur_r * s_row_h + s_row_h - 3);
                lv_obj_set_size(s_cursor_obj, s_cell_w, 2);
                lv_obj_remove_flag(s_cursor_obj, LV_OBJ_FLAG_HIDDEN);
                s_last_cur_r = s_cur_r;
                s_last_cur_c = s_cur_c;
            } else {
                lv_obj_add_flag(s_cursor_obj, LV_OBJ_FLAG_HIDDEN);
            }
            s_last_cur_shown = show;
        }
    }
}

static bool tx_bar_should_show(void)
{
    return !s_live_mode || (s_prompt_mode != SSH_PROMPT_NONE);
}

static void term_recalc_layout(void)
{
    if (!s_term_pane) return;
    int32_t pane_h = G3K_CONTENT_H - (tx_bar_should_show() ? 42 : 0);
    int32_t rows = (pane_h - 14) / s_row_h;
    if (rows < 4) rows = 4;
    if (rows > TERM_MAX_VIS_ROWS) rows = TERM_MAX_VIS_ROWS;
    bool changed = (rows != s_vis_rows);
    s_vis_rows = rows;
    if (s_scroll_bot >= s_vis_rows || changed) {
        s_scroll_top = 0;
        s_scroll_bot = s_vis_rows - 1;
    }
    if (s_cur_r >= s_vis_rows) s_cur_r = s_vis_rows - 1;

    for (int i = 0; i < TERM_MAX_VIS_ROWS; i++) {
        if (s_row_span[i]) {
            if (i < s_vis_rows) lv_obj_remove_flag(s_row_span[i], LV_OBJ_FLAG_HIDDEN);
            else                lv_obj_add_flag(s_row_span[i], LV_OBJ_FLAG_HIDDEN);
        }
        if (s_row_bg[i] && i >= s_vis_rows) {
            lv_obj_add_flag(s_row_bg[i], LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (changed && s_connected) s_winch_pending = true;
    term_invalidate_rows();
    term_render();
}

static void term_scroll_by(int32_t delta_lines)
{
    if (s_alt_active || !s_scroll_buf) return;
    int32_t max_sb = (int32_t)(s_scroll_cnt < TERM_SCROLL_MAX ? s_scroll_cnt : TERM_SCROLL_MAX);
    /* delta_lines < 0 scrolls UP into older history (increases s_scroll_off) */
    s_scroll_off -= delta_lines;
    if (s_scroll_off < 0) s_scroll_off = 0;
    if (s_scroll_off > max_sb) s_scroll_off = max_sb;
    term_render();
}

static void on_term_touch(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    lv_indev_t *indev = lv_indev_active();
    if (!indev) return;
    lv_point_t pt;
    lv_indev_get_point(indev, &pt);

    if (code == LV_EVENT_PRESSED) {
        s_drag_y   = pt.y;
        s_dragging = true;
    } else if (code == LV_EVENT_PRESSING && s_dragging) {
        int32_t dy = pt.y - s_drag_y;
        int32_t step = dy / s_row_h;
        if (step != 0) {
            s_drag_y += step * s_row_h;
            term_scroll_by(-step);
        }
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        s_dragging = false;
    }
}

/* ==================== RX / TX RING & PROMPT SYNC ==================== */
static bool worker_is_current(const ssh_worker_ctx_t *wctx)
{
    return wctx && wctx->running && wctx->gen == s_session_gen;
}

static size_t ssh_rx_free_space_ctx(const ssh_worker_ctx_t *wctx)
{
    if (!s_io_mtx || !worker_is_current(wctx)) return 0;
    size_t avail = 0;
    if (xSemaphoreTake(s_io_mtx, pdMS_TO_TICKS(20)) == pdTRUE) {
        if (wctx->running && wctx->gen == s_session_gen && s_rx_buf) {
            avail = SSH_RX_RING_SZ - s_rx_len;
        }
        xSemaphoreGive(s_io_mtx);
    }
    return avail;
}

/* Backpressure-safe RX append: blocks in small 5ms slices if the ring is full
 * instead of silently discarding terminal output, and aborts immediately if cancelled. */
static void ssh_rx_append_ctx(const ssh_worker_ctx_t *wctx, const void *s, size_t n)
{
    if (!s_io_mtx || !s || n == 0 || !wctx) return;
    const uint8_t *p = (const uint8_t *)s;
    size_t rem = n;
    while (rem > 0 && wctx->running && wctx->gen == s_session_gen) {
        size_t wrote = 0;
        if (xSemaphoreTake(s_io_mtx, pdMS_TO_TICKS(20)) == pdTRUE) {
            if (!wctx->running || wctx->gen != s_session_gen || !s_rx_buf) {
                xSemaphoreGive(s_io_mtx);
                return;
            }
            size_t avail = SSH_RX_RING_SZ - s_rx_len;
            if (avail > 0) {
                wrote = rem < avail ? rem : avail;
                memcpy(s_rx_buf + s_rx_len, p, wrote);
                s_rx_len += wrote;
            }
            xSemaphoreGive(s_io_mtx);
        }
        if (wrote > 0) {
            p   += wrote;
            rem -= wrote;
        } else {
            vTaskDelay(pdMS_TO_TICKS(5));
        }
    }
}

static void ssh_rx_str_ctx(const ssh_worker_ctx_t *wctx, const char *s)
{
    if (s && s[0]) ssh_rx_append_ctx(wctx, s, strlen(s));
}

/* UI-thread RX append (echoing local prompts / ^C / static notices) */
static void ssh_rx_append(const void *s, size_t n)
{
    if (!s_io_mtx || !s || n == 0) return;
    if (xSemaphoreTake(s_io_mtx, pdMS_TO_TICKS(20)) == pdTRUE) {
        if (s_rx_buf) {
            size_t avail = SSH_RX_RING_SZ - s_rx_len;
            if (n > avail) n = avail;
            if (n > 0) {
                memcpy(s_rx_buf + s_rx_len, s, n);
                s_rx_len += n;
            }
        }
        xSemaphoreGive(s_io_mtx);
    }
}

static void ssh_rx_str(const char *s)
{
    if (s && s[0]) ssh_rx_append(s, strlen(s));
}

static void ssh_queue_toast_ctx(const ssh_worker_ctx_t *wctx, const char *msg)
{
    if (!s_io_mtx || !msg || !wctx) return;
    if (xSemaphoreTake(s_io_mtx, pdMS_TO_TICKS(20)) == pdTRUE) {
        if (wctx->running && wctx->gen == s_session_gen) {
            snprintf(s_pending_toast, sizeof(s_pending_toast), "%s", msg);
            s_has_toast = true;
        }
        xSemaphoreGive(s_io_mtx);
    }
}

static bool ssh_tx_queue(const void *s, size_t n)
{
    if (!s_io_mtx || !s || n == 0 || !s_connected) return false;
    bool ok = false;
    if (xSemaphoreTake(s_io_mtx, pdMS_TO_TICKS(20)) == pdTRUE) {
        if (s_rex) {
            /* Keep s_io_mtx held across the call so worker cleanup cannot destroy s_rex mid-call */
            ok = rex_client_queue_input(s_rex, (const uint8_t *)s, n);
            xSemaphoreGive(s_io_mtx);
            return ok;
        }
        size_t avail = SSH_TX_BUF_SZ - s_tx_len;
        if (n > avail) n = avail;
        if (n > 0) {
            memcpy(s_tx_buf + s_tx_len, s, n);
            s_tx_len += n;
            ok = true;
        }
        xSemaphoreGive(s_io_mtx);
    }
    return ok;
}

static void rex_queue_cmd_safe(rex_cmd_type_t type, const char *id1, const char *id2)
{
    if (!s_io_mtx) return;
    if (xSemaphoreTake(s_io_mtx, pdMS_TO_TICKS(20)) == pdTRUE) {
        if (s_rex) rex_client_queue_cmd(s_rex, type, id1, id2);
        xSemaphoreGive(s_io_mtx);
    }
}

static void rex_on_rx(const uint8_t *data, size_t len, void *ctx)
{
    ssh_rx_append_ctx((const ssh_worker_ctx_t *)ctx, data, len);
}

static void rex_on_toast(const char *msg, void *ctx)
{
    ssh_queue_toast_ctx((const ssh_worker_ctx_t *)ctx, msg);
}

static void rex_on_state_changed(void *ctx)
{
    const ssh_worker_ctx_t *wctx = (const ssh_worker_ctx_t *)ctx;
    if (worker_is_current(wctx)) {
        s_rex_dirty = true;
    }
}

static bool wait_for_prompt_ctx(const ssh_worker_ctx_t *wctx, ssh_prompt_t mode, char *out, size_t out_sz)
{
    if (out && out_sz) out[0] = '\0';
    if (!s_io_mtx || !s_prompt_sem || !worker_is_current(wctx)) return false;

    if (xSemaphoreTake(s_io_mtx, pdMS_TO_TICKS(50)) == pdTRUE) {
        if (!worker_is_current(wctx)) {
            xSemaphoreGive(s_io_mtx);
            return false;
        }
        s_prompt_submitted = false;
        s_prompt_aborted   = false;
        s_prompt_reply[0]  = '\0';
        s_prompt_mode      = mode;
        xSemaphoreGive(s_io_mtx);
    }
    while (xSemaphoreTake(s_prompt_sem, 0) == pdTRUE) {}

    bool ok = false;
    while (worker_is_current(wctx)) {
        if (xSemaphoreTake(s_prompt_sem, pdMS_TO_TICKS(100)) == pdTRUE) {
            if (xSemaphoreTake(s_io_mtx, pdMS_TO_TICKS(50)) == pdTRUE) {
                if (worker_is_current(wctx)) {
                    if (s_prompt_submitted && !s_prompt_aborted) {
                        if (out && out_sz > 0) snprintf(out, out_sz, "%s", s_prompt_reply);
                        ok = true;
                    }
                    memset(s_prompt_reply, 0, sizeof(s_prompt_reply));
                    s_prompt_submitted = false;
                    s_prompt_mode      = SSH_PROMPT_NONE;
                }
                xSemaphoreGive(s_io_mtx);
            }
            return ok;
        }
    }

    if (xSemaphoreTake(s_io_mtx, pdMS_TO_TICKS(50)) == pdTRUE) {
        if (wctx->gen == s_session_gen) {
            memset(s_prompt_reply, 0, sizeof(s_prompt_reply));
            s_prompt_submitted = false;
            s_prompt_mode      = SSH_PROMPT_NONE;
        }
        xSemaphoreGive(s_io_mtx);
    }
    return false;
}

static void kbdint_auth_cb(const char *name, int name_len,
                           const char *instruction, int instruction_len,
                           int num_prompts,
                           const LIBSSH2_USERAUTH_KBDINT_PROMPT *prompts,
                           LIBSSH2_USERAUTH_KBDINT_RESPONSE *responses,
                           void **abstract)
{
    (void)name; (void)name_len; (void)instruction; (void)instruction_len;
    (void)prompts;
    const char *kbdint_pass = (abstract && *abstract) ? (const char *)(*abstract) : NULL;
    if (num_prompts > 0 && kbdint_pass) {
        for (int i = 0; i < num_prompts; i++) {
            responses[i].text = strdup(kbdint_pass);
            responses[i].length = responses[i].text ? (unsigned int)strlen(responses[i].text) : 0;
        }
    }
}

static bool try_password_auth(LIBSSH2_SESSION *session, const char *user, const char *pass)
{
    if (libssh2_userauth_password(session, user, pass) == 0) {
        return true;
    }
    int err = libssh2_session_last_errno(session);
    if (err == LIBSSH2_ERROR_SOCKET_SEND || err == LIBSSH2_ERROR_SOCKET_RECV ||
        err == LIBSSH2_ERROR_SOCKET_DISCONNECT || err == LIBSSH2_ERROR_SOCKET_TIMEOUT) {
        return false;
    }
    void **abs = libssh2_session_abstract(session);
    if (abs) *abs = (void *)pass;
    int rc = libssh2_userauth_keyboard_interactive(session, user, kbdint_auth_cb);
    if (abs) *abs = NULL;
    return rc == 0;
}

/* ==================== SSH ALGORITHM COMPATIBILITY & WEAK-CRYPTO AUDIT ==================== */
static void configure_all_ssh_methods(LIBSSH2_SESSION *session)
{
    /* Modern secure algorithms first, legacy algorithms at tail for max compatibility */
    libssh2_session_method_pref(session, LIBSSH2_METHOD_KEX,
        "curve25519-sha256,curve25519-sha256@libssh.org,"
        "ecdh-sha2-nistp256,ecdh-sha2-nistp384,ecdh-sha2-nistp521,"
        "diffie-hellman-group-exchange-sha256,"
        "diffie-hellman-group16-sha512,diffie-hellman-group18-sha512,"
        "diffie-hellman-group14-sha256,"
        "diffie-hellman-group14-sha1,diffie-hellman-group1-sha1,"
        "diffie-hellman-group-exchange-sha1");

    libssh2_session_method_pref(session, LIBSSH2_METHOD_HOSTKEY,
        "ssh-ed25519,ecdsa-sha2-nistp256,ecdsa-sha2-nistp384,ecdsa-sha2-nistp521,"
        "rsa-sha2-512,rsa-sha2-256,ssh-rsa");

    static const char *k_ciphers =
        "chacha20-poly1305@openssh.com,"
        "aes256-ctr,aes192-ctr,aes128-ctr,"
        "aes256-cbc,aes192-cbc,aes128-cbc,"
        "rijndael-cbc@lysator.liu.se,3des-cbc";
    libssh2_session_method_pref(session, LIBSSH2_METHOD_CRYPT_CS, k_ciphers);
    libssh2_session_method_pref(session, LIBSSH2_METHOD_CRYPT_SC, k_ciphers);

    static const char *k_macs =
        "hmac-sha2-256-etm@openssh.com,hmac-sha2-512-etm@openssh.com,"
        "hmac-sha2-256,hmac-sha2-512,"
        "hmac-sha1-etm@openssh.com,hmac-sha1,hmac-sha1-96,"
        "hmac-md5,hmac-md5-96";
    libssh2_session_method_pref(session, LIBSSH2_METHOD_MAC_CS, k_macs);
    libssh2_session_method_pref(session, LIBSSH2_METHOD_MAC_SC, k_macs);
}

static bool ends_with_ci(const char *s, const char *suf)
{
    if (!s || !suf) return false;
    size_t sl = strlen(s), fl = strlen(suf);
    return sl >= fl && strcasecmp(s + sl - fl, suf) == 0;
}

static bool is_weak_kex(const char *s)
{
    return s && ends_with_ci(s, "-sha1");
}

static bool is_weak_hostkey(const char *s)
{
    return s && (strcasecmp(s, "ssh-rsa") == 0 || strcasecmp(s, "ssh-dss") == 0);
}

static bool is_weak_cipher(const char *s)
{
    if (!s) return false;
    return ends_with_ci(s, "-cbc") ||
           strncasecmp(s, "3des", 4) == 0 ||
           strncasecmp(s, "arcfour", 7) == 0 ||
           strncasecmp(s, "blowfish", 8) == 0 ||
           strncasecmp(s, "rijndael-cbc", 12) == 0;
}

static bool is_weak_mac(const char *s)
{
    if (!s) return false;
    return strncasecmp(s, "hmac-md5", 8) == 0 ||
           strcasecmp(s, "hmac-sha1") == 0 ||
           strcasecmp(s, "hmac-sha1-96") == 0 ||
           strncasecmp(s, "hmac-ripemd160", 14) == 0;
}

/* Record server host key in standard OpenSSH known_hosts format under /sdcard/Gadget3000/ssh/known_hosts.
 * If an existing entry for the same host & key type has a different key, emit a clear non-blocking
 * warning in the terminal + toast before updating known_hosts. */
static void save_known_host(const ssh_worker_ctx_t *wctx, LIBSSH2_SESSION *session,
                            const char *host, uint16_t port)
{
    if (!session || !host || !host[0] || !hal_sdcard_is_mounted()) return;

    size_t key_len = 0;
    int key_type = 0;
    const char *key = libssh2_session_hostkey(session, &key_len, &key_type);
    if (!key || key_len == 0 || key_len > 2048) return;

    const char *type_str = libssh2_session_methods(session, LIBSSH2_METHOD_HOSTKEY);
    if (!type_str || !type_str[0]) {
        switch (key_type) {
        case LIBSSH2_HOSTKEY_TYPE_RSA:       type_str = "ssh-rsa"; break;
        case LIBSSH2_HOSTKEY_TYPE_DSS:       type_str = "ssh-dss"; break;
        case LIBSSH2_HOSTKEY_TYPE_ECDSA_256: type_str = "ecdsa-sha2-nistp256"; break;
        case LIBSSH2_HOSTKEY_TYPE_ECDSA_384: type_str = "ecdsa-sha2-nistp384"; break;
        case LIBSSH2_HOSTKEY_TYPE_ECDSA_521: type_str = "ecdsa-sha2-nistp521"; break;
        case LIBSSH2_HOSTKEY_TYPE_ED25519:   type_str = "ssh-ed25519"; break;
        default:                             type_str = "ssh-unknown"; break;
        }
    }

    size_t b64_sz = ((key_len + 2) / 3) * 4 + 4;
    char *b64 = heap_caps_malloc(b64_sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!b64) b64 = malloc(b64_sz);
    if (!b64) return;

    size_t olen = 0;
    if (mbedtls_base64_encode((unsigned char *)b64, b64_sz, &olen,
                              (const unsigned char *)key, key_len) != 0) {
        free(b64);
        return;
    }
    b64[olen] = '\0';

    char host_tok[96];
    if (port && port != 22) snprintf(host_tok, sizeof(host_tok), "[%.63s]:%u", host, (unsigned)port);
    else                    snprintf(host_tok, sizeof(host_tok), "%.63s", host);

    char prefix[160];
    snprintf(prefix, sizeof(prefix), "%s %.48s ", host_tok, type_str);
    size_t plen = strlen(prefix);

    char *out_buf = heap_caps_calloc(1, 32768, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!out_buf) { free(b64); return; }

    size_t opos = 0;
    bool already_exact = false;
    bool key_changed   = false;
    bool read_ok       = false;
    bool overflow      = false;

    if (!hal_sdcard_io_begin()) {
        free(out_buf);
        free(b64);
        return;
    }

    errno = 0;
    FILE *rf = fopen(SSH_KNOWN_HOSTS, "rb");
    if (rf) {
        char *line = heap_caps_malloc(3200, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (line) {
            while (fgets(line, 3200, rf)) {
                size_t l = strlen(line);
                /* Reject truncated/oversized line so we never corrupt or drop existing records */
                if (l == 3199 && line[l - 1] != '\n' && !feof(rf)) {
                    overflow = true;
                    break;
                }
                while (l > 0 && (line[l - 1] == '\r' || line[l - 1] == '\n')) line[--l] = '\0';
                if (l == 0) continue;
                if (strncmp(line, prefix, plen) == 0) {
                    if (strcmp(line + plen, b64) == 0) {
                        already_exact = true;
                        break;
                    }
                    key_changed = true;
                    continue;
                }
                if (opos + l + 2 >= 32768) {
                    overflow = true;
                    break;
                }
                memcpy(out_buf + opos, line, l);
                opos += l;
                out_buf[opos++] = '\n';
            }
            read_ok = !overflow && (ferror(rf) == 0);
            free(line);
        }
        fclose(rf);
    } else if (errno == ENOENT) {
        /* Only permit creating a brand-new known_hosts when absence is confirmed (A20) */
        read_ok = true;
    }
    hal_sdcard_io_end();

    if (key_changed) {
        char wmsg[240];
        snprintf(wmsg, sizeof(wmsg),
                 "\x1b[33mWARNING: Remote host key for %.63s (%.32s) has CHANGED.\x1b[0m\r\n",
                 host_tok, type_str);
        ssh_rx_str_ctx(wctx, wmsg);
        ESP_LOGW(TAG, "SSH host key CHANGED for %s (%s)", host_tok, type_str);
    }

    if (read_ok && !already_exact) {
        int add = snprintf(out_buf + opos, 32768 - opos, "%s%s\n", prefix, b64);
        if (add > 0 && opos + (size_t)add < 32768) {
            opos += (size_t)add;
            mkdir(G3K_DIR_ROOT, 0775);
            mkdir(G3K_DIR_CONFIG, 0775);
            mkdir(G3K_DIR_SSH, 0775);
            if (hal_sdcard_write_file_atomic(SSH_KNOWN_HOSTS, out_buf, opos)) {
                ESP_LOGI(TAG, "Saved host key for %s (%s) to %s", host_tok, type_str, SSH_KNOWN_HOSTS);
            }
        }
    } else if (!read_ok && !already_exact) {
        ESP_LOGW(TAG, "Skipped known_hosts update to preserve existing records (overflow=%d)", (int)overflow);
    }

    free(out_buf);
    free(b64);
}

static void audit_negotiated_crypto(const ssh_worker_ctx_t *wctx, LIBSSH2_SESSION *session)
{
    const char *kex   = libssh2_session_methods(session, LIBSSH2_METHOD_KEX);
    const char *hk    = libssh2_session_methods(session, LIBSSH2_METHOD_HOSTKEY);
    const char *c_cs  = libssh2_session_methods(session, LIBSSH2_METHOD_CRYPT_CS);
    const char *c_sc  = libssh2_session_methods(session, LIBSSH2_METHOD_CRYPT_SC);
    const char *m_cs  = libssh2_session_methods(session, LIBSSH2_METHOD_MAC_CS);
    const char *m_sc  = libssh2_session_methods(session, LIBSSH2_METHOD_MAC_SC);

    ESP_LOGI(TAG, "SSH negotiated: kex=%s hostkey=%s cipher=%s mac=%s",
             kex ? kex : "?", hk ? hk : "?", c_cs ? c_cs : "?", m_cs ? m_cs : "?");

    char weak[220];
    size_t wlen = 0;
    weak[0] = '\0';

    if (is_weak_kex(kex)) {
        wlen += (size_t)snprintf(weak + wlen, sizeof(weak) - wlen, "%skex=%s", wlen ? ", " : "", kex);
    }
    if (is_weak_hostkey(hk)) {
        wlen += (size_t)snprintf(weak + wlen, sizeof(weak) - wlen, "%shostkey=%s", wlen ? ", " : "", hk);
    }
    const char *wc = is_weak_cipher(c_cs) ? c_cs : (is_weak_cipher(c_sc) ? c_sc : NULL);
    if (wc) {
        wlen += (size_t)snprintf(weak + wlen, sizeof(weak) - wlen, "%scipher=%s", wlen ? ", " : "", wc);
    }
    const char *wm = is_weak_mac(m_cs) ? m_cs : (is_weak_mac(m_sc) ? m_sc : NULL);
    if (wm) {
        wlen += (size_t)snprintf(weak + wlen, sizeof(weak) - wlen, "%smac=%s", wlen ? ", " : "", wm);
    }

    if (wlen > 0) {
        /* OpenSSH / PuTTY style non-blocking warning in terminal + floating toast */
        char msg[320];
        snprintf(msg, sizeof(msg),
                 "\x1b[33mWARNING: Legacy/weak SSH algorithm negotiated (%s) - connection is less secure.\x1b[0m\r\n",
                 weak);
        ssh_rx_str_ctx(wctx, msg);
        ESP_LOGW(TAG, "Weak SSH crypto negotiated: %s", weak);
        ssh_queue_toast_ctx(wctx, "Warning: legacy SSH crypto");
    }
}

/* ==================== TX COMMAND HISTORY (OH-MY-ZSH PREFIX MATCH) ==================== */
static void hist_append_unique_mem(const char *cmd)
{
    if (!s_hist || !cmd || !cmd[0]) return;
    for (size_t i = 0; i < s_hist_cnt; i++) {
        if (strcmp(s_hist[i], cmd) == 0) {
            if (i + 1 < s_hist_cnt) {
                memmove(s_hist[i], s_hist[i + 1], (s_hist_cnt - i - 1) * SSH_HIST_LEN);
            }
            s_hist_cnt--;
            break;
        }
    }
    if (s_hist_cnt >= SSH_HIST_MAX) {
        memmove(s_hist[0], s_hist[1], (SSH_HIST_MAX - 1) * SSH_HIST_LEN);
        s_hist_cnt = SSH_HIST_MAX - 1;
    }
    snprintf(s_hist[s_hist_cnt++], SSH_HIST_LEN, "%.*s", SSH_HIST_LEN - 1, cmd);
}

static bool hist_load_from_sd(bool merge_existing)
{
    if (!s_hist) {
        s_hist = heap_caps_calloc(SSH_HIST_MAX, SSH_HIST_LEN, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_hist) s_hist = calloc(SSH_HIST_MAX, SSH_HIST_LEN);
    }
    if (!s_hist || !hal_sdcard_io_begin()) return false;

    char (*pending)[SSH_HIST_LEN] = NULL;
    size_t pending_cnt = 0;
    if (merge_existing && s_hist_cnt > 0) {
        pending = malloc(s_hist_cnt * SSH_HIST_LEN);
        if (!pending) {
            hal_sdcard_io_end();
            return false;
        }
        memcpy(pending, s_hist, s_hist_cnt * SSH_HIST_LEN);
        pending_cnt = s_hist_cnt;
    }

    errno = 0;
    FILE *f = fopen(SSH_HIST_PATH, "rb");
    if (!f) {
        int err = errno;
        hal_sdcard_io_end();
        free(pending);
        if (err == ENOENT) {
            s_hist_loaded = true;
            return true;
        }
        return false;
    }

    char (*disk_buf)[SSH_HIST_LEN] = calloc(SSH_HIST_MAX, SSH_HIST_LEN);
    if (!disk_buf) {
        fclose(f);
        hal_sdcard_io_end();
        free(pending);
        return false;
    }
    size_t dcnt = 0;
    char line[SSH_HIST_LEN];
    while (dcnt < SSH_HIST_MAX && fgets(line, sizeof(line), f)) {
        size_t n = strlen(line);
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = '\0';
        if (n > 0) snprintf(disk_buf[dcnt++], SSH_HIST_LEN, "%s", line);
    }
    bool io_err = (ferror(f) != 0);
    fclose(f);
    hal_sdcard_io_end();

    if (io_err) {
        free(disk_buf);
        free(pending);
        return false;
    }

    s_hist_cnt = 0;
    for (size_t i = 0; i < dcnt; i++) hist_append_unique_mem(disk_buf[i]);
    for (size_t i = 0; i < pending_cnt; i++) hist_append_unique_mem(pending[i]);
    free(disk_buf);
    free(pending);
    s_hist_loaded = true;
    return true;
}

static void hist_ensure_loaded(void)
{
    if (s_hist_loaded) return;
    hist_load_from_sd(true);
}

static void hist_save_sd(void)
{
    if (!s_hist || !hal_sdcard_is_mounted()) return;
    /* Re-verify/merge on-disk history before replacing so a prior read failure
     * or external sync update can never be overwritten with a partial list (A19). */
    if (!hist_load_from_sd(true)) return;

    mkdir(G3K_DIR_CONFIG, 0775);
    size_t cap = s_hist_cnt * (SSH_HIST_LEN + 1) + 1;
    char *buf = malloc(cap);
    if (!buf) return;
    size_t pos = 0;
    for (size_t i = 0; i < s_hist_cnt; i++) {
        size_t n = strlen(s_hist[i]);
        memcpy(buf + pos, s_hist[i], n);
        pos += n;
        buf[pos++] = '\n';
    }
    hal_sdcard_write_file_atomic(SSH_HIST_PATH, buf, pos);
    free(buf);
}

static void hist_push(const char *cmd)
{
    if (!cmd || !cmd[0]) return;
    hist_ensure_loaded();
    if (!s_hist) return;
    hist_append_unique_mem(cmd);
    hist_save_sd();
}

static void hist_step(int dir)
{
    if (!s_tx_ta || !s_hist || s_hist_cnt == 0 || s_prompt_mode != SSH_PROMPT_NONE) return;

    if (!s_hist_browsing) {
        if (dir >= 0) return;
        snprintf(s_hist_prefix, sizeof(s_hist_prefix), "%.*s",
                 (int)sizeof(s_hist_prefix) - 1, lv_textarea_get_text(s_tx_ta));
        s_hist_pos      = (int)s_hist_cnt;
        s_hist_browsing = true;
    }

    size_t plen = strlen(s_hist_prefix);
    if (dir < 0) {
        for (int i = s_hist_pos - 1; i >= 0; i--) {
            if (plen == 0 || strncmp(s_hist[i], s_hist_prefix, plen) == 0) {
                s_hist_pos = i;
                lv_textarea_set_text(s_tx_ta, s_hist[i]);
                lv_textarea_set_cursor_pos(s_tx_ta, LV_TEXTAREA_CURSOR_LAST);
                hal_audio_play(HAL_SFX_NAV);
                return;
            }
        }
    } else {
        for (int i = s_hist_pos + 1; i < (int)s_hist_cnt; i++) {
            if (plen == 0 || strncmp(s_hist[i], s_hist_prefix, plen) == 0) {
                s_hist_pos = i;
                lv_textarea_set_text(s_tx_ta, s_hist[i]);
                lv_textarea_set_cursor_pos(s_tx_ta, LV_TEXTAREA_CURSOR_LAST);
                hal_audio_play(HAL_SFX_NAV);
                return;
            }
        }
        s_hist_pos      = (int)s_hist_cnt;
        s_hist_browsing = false;
        lv_textarea_set_text(s_tx_ta, s_hist_prefix);
        lv_textarea_set_cursor_pos(s_tx_ta, LV_TEXTAREA_CURSOR_LAST);
        hal_audio_play(HAL_SFX_NAV);
    }
}

/* ==================== TELNET PROTOCOL (RFC 854 / 1073 / 1091) ==================== */
#define TEL_IAC    0xFFu
#define TEL_DONT   0xFEu
#define TEL_DO     0xFDu
#define TEL_WONT   0xFCu
#define TEL_WILL   0xFBu
#define TEL_SB     0xFAu
#define TEL_NOP    0xF1u
#define TEL_SE     0xF0u

#define TEL_OPT_ECHO   1u
#define TEL_OPT_SGA    3u
#define TEL_OPT_TTYPE  24u
#define TEL_OPT_NAWS   31u

typedef enum {
    TEL_ST_DATA = 0,
    TEL_ST_IAC,
    TEL_ST_OPT,
    TEL_ST_SB,
    TEL_ST_SB_IAC,
} tel_state_t;

typedef struct {
    tel_state_t st;
    uint8_t     cmd;
    uint8_t     sb[64];
    size_t      sb_len;
    bool        saw_iac;
    bool        naws_enabled;
    const char *term_name;
    uint8_t     will_sent[32]; /* 256-bit mask */
    uint8_t     do_sent[32];   /* 256-bit mask */
} tel_parser_t;

static bool tel_bit_get(const uint8_t map[32], uint8_t opt) { return (map[opt >> 3] & (1u << (opt & 7u))) != 0; }
static void tel_bit_set(uint8_t map[32], uint8_t opt)       { map[opt >> 3] |= (uint8_t)(1u << (opt & 7u)); }
static void tel_bit_clr(uint8_t map[32], uint8_t opt)       { map[opt >> 3] &= (uint8_t)~(1u << (opt & 7u)); }

static bool tel_send_all(ssh_worker_ctx_t *wctx, int sock, const uint8_t *buf, size_t len)
{
    size_t sent = 0;
    while (sent < len && worker_is_current(wctx)) {
        ssize_t wr = send(sock, buf + sent, len - sent, 0);
        if (wr > 0) {
            sent += (size_t)wr;
        } else if (wr < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
            vTaskDelay(pdMS_TO_TICKS(5));
        } else {
            return false;
        }
    }
    return sent == len;
}

static void tel_send_naws(ssh_worker_ctx_t *wctx, int sock, int cols, int rows)
{
    if (cols < 1) cols = 80;
    if (rows < 1) rows = 24;
    uint8_t pkt[16];
    size_t n = 0;
    pkt[n++] = TEL_IAC;
    pkt[n++] = TEL_SB;
    pkt[n++] = TEL_OPT_NAWS;
    uint8_t dims[4] = {
        (uint8_t)((cols >> 8) & 0xFF), (uint8_t)(cols & 0xFF),
        (uint8_t)((rows >> 8) & 0xFF), (uint8_t)(rows & 0xFF),
    };
    for (int i = 0; i < 4; i++) {
        pkt[n++] = dims[i];
        if (dims[i] == TEL_IAC) pkt[n++] = TEL_IAC;
    }
    pkt[n++] = TEL_IAC;
    pkt[n++] = TEL_SE;
    tel_send_all(wctx, sock, pkt, n);
}

static void tel_handle_opt(ssh_worker_ctx_t *wctx, int sock, tel_parser_t *tp, uint8_t cmd, uint8_t opt)
{
    uint8_t rep[3] = { TEL_IAC, 0, opt };
    if (cmd == TEL_DO) {
        if (opt == TEL_OPT_SGA || opt == TEL_OPT_TTYPE || opt == TEL_OPT_NAWS) {
            if (!tel_bit_get(tp->will_sent, opt)) {
                tel_bit_set(tp->will_sent, opt);
                rep[1] = TEL_WILL;
                tel_send_all(wctx, sock, rep, 3);
            }
            if (opt == TEL_OPT_NAWS) {
                tp->naws_enabled = true;
                int wc = s_vis_cols > 20 ? (int)s_vis_cols : 80;
                int wr = s_vis_rows > 4  ? (int)s_vis_rows : 24;
                tel_send_naws(wctx, sock, wc, wr);
            }
        } else {
            rep[1] = TEL_WONT;
            tel_send_all(wctx, sock, rep, 3);
        }
    } else if (cmd == TEL_DONT) {
        if (opt == TEL_OPT_NAWS) tp->naws_enabled = false;
        if (tel_bit_get(tp->will_sent, opt)) {
            tel_bit_clr(tp->will_sent, opt);
            rep[1] = TEL_WONT;
            tel_send_all(wctx, sock, rep, 3);
        }
    } else if (cmd == TEL_WILL) {
        if (opt == TEL_OPT_ECHO || opt == TEL_OPT_SGA) {
            if (!tel_bit_get(tp->do_sent, opt)) {
                tel_bit_set(tp->do_sent, opt);
                rep[1] = TEL_DO;
                tel_send_all(wctx, sock, rep, 3);
            }
        } else {
            rep[1] = TEL_DONT;
            tel_send_all(wctx, sock, rep, 3);
        }
    } else if (cmd == TEL_WONT) {
        if (tel_bit_get(tp->do_sent, opt)) {
            tel_bit_clr(tp->do_sent, opt);
            rep[1] = TEL_DONT;
            tel_send_all(wctx, sock, rep, 3);
        }
    }
}

static void tel_handle_sb(ssh_worker_ctx_t *wctx, int sock, tel_parser_t *tp)
{
    if (tp->sb_len >= 2 && tp->sb[0] == TEL_OPT_TTYPE && tp->sb[1] == 1) {
        const char *tn = tp->term_name ? tp->term_name : "VT100";
        uint8_t rep[48];
        size_t n = 0;
        rep[n++] = TEL_IAC;
        rep[n++] = TEL_SB;
        rep[n++] = TEL_OPT_TTYPE;
        rep[n++] = 0; /* IS */
        for (size_t i = 0; tn[i] && n + 2 < sizeof(rep); i++) {
            rep[n++] = (uint8_t)toupper((unsigned char)tn[i]);
        }
        rep[n++] = TEL_IAC;
        rep[n++] = TEL_SE;
        tel_send_all(wctx, sock, rep, n);
    }
}

static size_t tel_feed_rx(ssh_worker_ctx_t *wctx, int sock, tel_parser_t *tp,
                          const uint8_t *in, size_t in_len, uint8_t *out)
{
    size_t out_n = 0;
    for (size_t i = 0; i < in_len; i++) {
        uint8_t b = in[i];
        switch (tp->st) {
        case TEL_ST_DATA:
            if (b == TEL_IAC) {
                tp->saw_iac = true;
                tp->st = TEL_ST_IAC;
            } else {
                out[out_n++] = b;
            }
            break;
        case TEL_ST_IAC:
            if (b == TEL_IAC) {
                out[out_n++] = TEL_IAC;
                tp->st = TEL_ST_DATA;
            } else if (b == TEL_WILL || b == TEL_WONT || b == TEL_DO || b == TEL_DONT) {
                tp->cmd = b;
                tp->st = TEL_ST_OPT;
            } else if (b == TEL_SB) {
                tp->sb_len = 0;
                tp->st = TEL_ST_SB;
            } else {
                tp->st = TEL_ST_DATA;
            }
            break;
        case TEL_ST_OPT:
            tel_handle_opt(wctx, sock, tp, tp->cmd, b);
            tp->st = TEL_ST_DATA;
            break;
        case TEL_ST_SB:
            if (b == TEL_IAC) {
                tp->st = TEL_ST_SB_IAC;
            } else if (tp->sb_len < sizeof(tp->sb)) {
                tp->sb[tp->sb_len++] = b;
            }
            break;
        case TEL_ST_SB_IAC:
            if (b == TEL_SE) {
                tel_handle_sb(wctx, sock, tp);
                tp->st = TEL_ST_DATA;
            } else if (b == TEL_IAC) {
                if (tp->sb_len < sizeof(tp->sb)) tp->sb[tp->sb_len++] = TEL_IAC;
                tp->st = TEL_ST_SB;
            } else {
                tp->st = TEL_ST_DATA;
            }
            break;
        }
    }
    return out_n;
}

static bool tel_send_user_bytes(ssh_worker_ctx_t *wctx, int sock, const tel_parser_t *tp,
                                const uint8_t *data, size_t len)
{
    uint8_t esc[SSH_TX_BUF_SZ * 2];
    size_t n = 0;
    for (size_t i = 0; i < len; i++) {
        uint8_t b = data[i];
        if (b == TEL_IAC) {
            if (n + 2 > sizeof(esc)) {
                if (!tel_send_all(wctx, sock, esc, n)) return false;
                n = 0;
            }
            esc[n++] = TEL_IAC;
            esc[n++] = TEL_IAC;
        } else if (b == '\r' && tp->saw_iac && (i + 1 >= len || data[i + 1] != '\n')) {
            /* RFC 854 NVT CR-NUL ensures a single Enter across telnetd, Cisco, MikroTik, BBS */
            if (n + 2 > sizeof(esc)) {
                if (!tel_send_all(wctx, sock, esc, n)) return false;
                n = 0;
            }
            esc[n++] = '\r';
            esc[n++] = '\0';
        } else {
            if (n + 1 > sizeof(esc)) {
                if (!tel_send_all(wctx, sock, esc, n)) return false;
                n = 0;
            }
            esc[n++] = b;
        }
    }
    return n == 0 || tel_send_all(wctx, sock, esc, n);
}

static void run_telnet_session(ssh_worker_ctx_t *wctx, int sock, uint8_t term_idx, uint16_t keepalive)
{
    static const char *const k_terms[3] = { "dumb", "vt100", "xterm-256color" };
    int flags = fcntl(sock, F_GETFL, 0);
    if (flags >= 0) fcntl(sock, F_SETFL, flags | O_NONBLOCK);

    tel_parser_t tp;
    memset(&tp, 0, sizeof(tp));
    tp.term_name = k_terms[term_idx < 3 ? term_idx : 1];

    if (!worker_is_current(wctx)) return;
    s_connected = true;

    uint8_t raw[2048];
    uint8_t clean[2048];
    TickType_t last_ka          = xTaskGetTickCount();
    bool       cmd_pending      = (wctx->prof.cmd[0] != '\0');
    bool       saw_rx           = false;
    TickType_t start_tick       = last_ka;
    TickType_t last_rx_tick     = last_ka;

    while (worker_is_current(wctx)) {
        if (s_winch_pending) {
            s_winch_pending = false;
            if (tp.naws_enabled) {
                int wc = s_vis_cols > 20 ? (int)s_vis_cols : 80;
                int wr = s_vis_rows > 4  ? (int)s_vis_rows : 24;
                tel_send_naws(wctx, sock, wc, wr);
            }
        }

        bool io_active = false;
        size_t burst = 0;
        bool sock_closed = false;
        bool rx_stalled = false;

        while (worker_is_current(wctx) && burst < 32768) {
            size_t room = ssh_rx_free_space_ctx(wctx);
            if (room == 0) {
                rx_stalled = true;
                break;
            }
            size_t want = room < sizeof(raw) ? room : sizeof(raw);
            ssize_t n = recv(sock, raw, want, 0);
            if (n > 0) {
                size_t out_n = tel_feed_rx(wctx, sock, &tp, raw, (size_t)n, clean);
                if (out_n > 0) {
                    ssh_rx_append_ctx(wctx, clean, out_n);
                }
                saw_rx = true;
                last_rx_tick = xTaskGetTickCount();
                burst += (size_t)n;
                io_active = true;
            } else if (n == 0) {
                sock_closed = true;
                break;
            } else {
                if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) break;
                sock_closed = true;
                break;
            }
        }
        if (sock_closed) break;

        if (cmd_pending) {
            TickType_t now_t = xTaskGetTickCount();
            bool ready = (saw_rx && (now_t - last_rx_tick) >= pdMS_TO_TICKS(250)) ||
                         ((now_t - start_tick) >= pdMS_TO_TICKS(2000));
            if (ready) {
                cmd_pending = false;
                char cmd_line[132];
                int clen = snprintf(cmd_line, sizeof(cmd_line), "%s\r", wctx->prof.cmd);
                if (clen > 0) {
                    if (!tel_send_user_bytes(wctx, sock, &tp, (const uint8_t *)cmd_line, (size_t)clen)) break;
                }
            }
        }

        uint8_t tx_local[SSH_TX_BUF_SZ];
        size_t tx_n = 0;
        if (xSemaphoreTake(s_io_mtx, 0) == pdTRUE) {
            if (worker_is_current(wctx) && s_tx_len > 0) {
                tx_n = s_tx_len;
                memcpy(tx_local, s_tx_buf, tx_n);
                s_tx_len = 0;
            }
            xSemaphoreGive(s_io_mtx);
        }
        if (tx_n > 0) {
            io_active = true;
            if (!tel_send_user_bytes(wctx, sock, &tp, tx_local, tx_n)) break;
        }

        if (tp.saw_iac && keepalive > 0 &&
            (xTaskGetTickCount() - last_ka) >= pdMS_TO_TICKS(keepalive * 1000U)) {
            uint8_t nop[2] = { TEL_IAC, TEL_NOP };
            if (!tel_send_all(wctx, sock, nop, sizeof(nop))) break;
            last_ka = xTaskGetTickCount();
        }

        vTaskDelay(pdMS_TO_TICKS(rx_stalled ? 5 : (io_active ? 1 : 5)));
    }
}

/* ==================== SSH / TELNET WORKER TASK ==================== */
static void ssh_worker_task(void *arg)
{
    ssh_worker_ctx_t *wctx = (ssh_worker_ctx_t *)arg;
    if (!wctx) { vTaskDelete(NULL); return; }

    int sock = -1;
    LIBSSH2_SESSION *session = NULL;
    LIBSSH2_CHANNEL *channel = NULL;
    bool telnet_mode = wctx->is_telnet;
    uint16_t port = wctx->prof.port ? wctx->prof.port : (telnet_mode ? 23 : 22);

    char user[64] = {0};
    char pass[96] = {0};
    snprintf(user, sizeof(user), "%s", wctx->prof.user);

    /* PuTTY-style interactive username prompt when no username is saved (SSH/Rex only) */
    while (!telnet_mode && worker_is_current(wctx) && !user[0]) {
        ssh_rx_str_ctx(wctx, "login as: ");
        if (!wait_for_prompt_ctx(wctx, SSH_PROMPT_USER, user, sizeof(user))) {
            goto cleanup;
        }
        char *p = user;
        while (*p && isspace((unsigned char)*p)) p++;
        if (p != user) memmove(user, p, strlen(p) + 1);
        size_t ul = strlen(user);
        while (ul > 0 && isspace((unsigned char)user[ul - 1])) user[--ul] = '\0';
    }
    if (!worker_is_current(wctx)) goto cleanup;

    char banner[160];
    int bn = telnet_mode
             ? snprintf(banner, sizeof(banner), "Connecting via Telnet to %.63s:%u...\r\n",
                        wctx->prof.host, (unsigned)port)
             : snprintf(banner, sizeof(banner), "Connecting to %.31s@%.63s:%u...\r\n",
                        user, wctx->prof.host, (unsigned)port);
    if (bn > 0) ssh_rx_append_ctx(wctx, banner, (size_t)bn);

    uint8_t  term_idx  = wctx->term_idx;
    uint16_t keepalive = wctx->keepalive;
    uint16_t timeout_s = wctx->timeout_s >= 3 ? wctx->timeout_s : 10;

    struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM };
    struct addrinfo *res = NULL;
    char port_s[16];
    snprintf(port_s, sizeof(port_s), "%u", (unsigned)port);

    if (getaddrinfo(wctx->prof.host, port_s, &hints, &res) != 0 || !res) {
        ssh_rx_str_ctx(wctx, "DNS lookup failed\r\n");
        goto cleanup;
    }
    if (!worker_is_current(wctx)) {
        freeaddrinfo(res);
        goto cleanup;
    }

    sock = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (s_io_mtx) {
        xSemaphoreTake(s_io_mtx, portMAX_DELAY);
        wctx->sock = sock;
        xSemaphoreGive(s_io_mtx);
    } else {
        wctx->sock = sock;
    }
    if (!worker_is_current(wctx)) {
        freeaddrinfo(res);
        goto cleanup;
    }
    if (sock >= 0) {
        int one = 1;
        setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        struct timeval tv = { .tv_sec = timeout_s, .tv_usec = 0 };
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    }
    if (sock < 0 || connect(sock, res->ai_addr, res->ai_addrlen) != 0) {
        freeaddrinfo(res);
        ssh_rx_str_ctx(wctx, "TCP connect failed\r\n");
        goto cleanup;
    }
    freeaddrinfo(res);
    if (!worker_is_current(wctx)) goto cleanup;

    if (telnet_mode) {
        run_telnet_session(wctx, sock, term_idx, keepalive);
        goto cleanup;
    }

    if (!s_ssh2_inited) {
        libssh2_init(0);
        s_ssh2_inited = true;
    }
    session = libssh2_session_init();
    if (!session) { ssh_rx_str_ctx(wctx, "Session init failed\r\n"); goto cleanup; }

    configure_all_ssh_methods(session);
    libssh2_session_set_timeout(session, (long)timeout_s * 1000L);
    libssh2_session_set_blocking(session, 1);
    int hs_rc = libssh2_session_handshake(session, sock);
    if (!worker_is_current(wctx)) goto cleanup;
    if (hs_rc != 0) {
        char *emsg = NULL;
        libssh2_session_last_error(session, &emsg, NULL, 0);
        char ebuf[160];
        snprintf(ebuf, sizeof(ebuf), "SSH handshake failed (%d: %.80s)\r\n", hs_rc, emsg ? emsg : "unknown");
        ssh_rx_str_ctx(wctx, ebuf);
        ESP_LOGW(TAG, "SSH handshake failed rc=%d (%s)", hs_rc, emsg ? emsg : "");
        goto cleanup;
    }

    audit_negotiated_crypto(wctx, session);
    save_known_host(wctx, session, wctx->prof.host, port);

    char priv_path[96] = {0}, pub_path[96] = {0};
    bool has_key = g3k_ssh_key_find_pair(priv_path, sizeof(priv_path), pub_path, sizeof(pub_path));
    bool authed = false;

    /* 1. Try saved password if provided */
    if (wctx->prof.pass[0] != '\0') {
        if (try_password_auth(session, user, wctx->prof.pass)) {
            authed = true;
            ESP_LOGI(TAG, "SSH auth OK (saved password)");
        }
    }

    /* 2. Try SD card SSH key */
    if (!authed && has_key && worker_is_current(wctx)) {
        int pk_rc = libssh2_userauth_publickey_fromfile(
                session, user, pub_path[0] ? pub_path : NULL, priv_path, NULL);
        if (pk_rc == 0) {
            authed = true;
            ssh_rx_str_ctx(wctx, "Authenticating with public key\r\n");
            ESP_LOGI(TAG, "SSH auth OK (publickey: %s)", priv_path);
        } else {
            char *emsg = NULL;
            int ecode = libssh2_session_last_error(session, &emsg, NULL, 0);
            ESP_LOGW(TAG, "SSH publickey failed rc=%d err=%d (%s) priv='%s' pub='%s'",
                     pk_rc, ecode, emsg ? emsg : "", priv_path, pub_path);
        }
    }

    /* 3. PuTTY-style interactive password prompt (up to 3 attempts) */
    for (int attempt = 0; !authed && worker_is_current(wctx) && attempt < 3; attempt++) {
        int err = libssh2_session_last_errno(session);
        if (err == LIBSSH2_ERROR_SOCKET_SEND || err == LIBSSH2_ERROR_SOCKET_RECV ||
            err == LIBSSH2_ERROR_SOCKET_DISCONNECT) {
            break;
        }
        char pmsg[140];
        snprintf(pmsg, sizeof(pmsg), "%.31s@%.63s's password: ", user, wctx->prof.host);
        ssh_rx_str_ctx(wctx, pmsg);
        if (!wait_for_prompt_ctx(wctx, SSH_PROMPT_PASS, pass, sizeof(pass))) {
            goto cleanup;
        }
        if (try_password_auth(session, user, pass)) {
            authed = true;
            ESP_LOGI(TAG, "SSH auth OK (interactive password)");
        } else {
            ssh_rx_str_ctx(wctx, "Access denied\r\n");
        }
        memset(pass, 0, sizeof(pass));
    }

    if (!worker_is_current(wctx)) goto cleanup;
    if (!authed) {
        ssh_rx_str_ctx(wctx, "Authentication failed\r\n");
        goto cleanup;
    }

    int pty_cols = s_vis_cols > 20 ? (int)s_vis_cols : 80;
    int pty_rows = s_vis_rows > 4  ? (int)s_vis_rows : 24;

    if (wctx->prof.mode == G3K_SSH_MODE_REX) {
        if (keepalive > 0) {
            libssh2_keepalive_config(session, 1, keepalive);
        }
        rex_callbacks_t cbs = {
            .on_rx            = rex_on_rx,
            .on_toast         = rex_on_toast,
            .on_state_changed = rex_on_state_changed,
            .ctx              = wctx,
        };
        rex_client_t *rex = rex_client_create(session, &cbs, pty_cols, pty_rows);
        if (!rex) {
            ssh_rx_str_ctx(wctx, "Rex alloc failed\r\n");
            goto cleanup;
        }
        bool attached = false;
        if (s_io_mtx) {
            xSemaphoreTake(s_io_mtx, portMAX_DELAY);
            if (worker_is_current(wctx)) {
                s_rex = rex;
                attached = true;
            }
            xSemaphoreGive(s_io_mtx);
        }
        if (!attached || !rex_client_start(rex, &wctx->running)) {
            if (s_io_mtx) {
                xSemaphoreTake(s_io_mtx, portMAX_DELAY);
                if (s_rex == rex) s_rex = NULL;
                xSemaphoreGive(s_io_mtx);
            }
            rex_client_destroy(rex);
            goto cleanup;
        }
        if (worker_is_current(wctx)) {
            s_connected = true;
            s_rex_dirty = true;
        }

        TickType_t last_ka = xTaskGetTickCount();
        while (worker_is_current(wctx)) {
            if (s_winch_pending) {
                s_winch_pending = false;
                int wc = s_vis_cols > 20 ? (int)s_vis_cols : 80;
                int wr = s_vis_rows > 4  ? (int)s_vis_rows : 24;
                rex_client_queue_resize(rex, wc, wr);
            }
            if (!rex_client_poll(rex, &wctx->running)) {
                break;
            }
            if (keepalive > 0 && (xTaskGetTickCount() - last_ka) >= pdMS_TO_TICKS(keepalive * 1000U)) {
                int next_ka = 0;
                libssh2_keepalive_send(session, &next_ka);
                last_ka = xTaskGetTickCount();
            }
            vTaskDelay(pdMS_TO_TICKS(10));
        }

        if (s_io_mtx) {
            xSemaphoreTake(s_io_mtx, portMAX_DELAY);
            if (s_rex == rex) s_rex = NULL;
            xSemaphoreGive(s_io_mtx);
        }
        rex_client_destroy(rex);
        if (wctx->gen == s_session_gen) s_rex_dirty = true;
        goto cleanup;
    }

    channel = libssh2_channel_open_session(session);
    if (!channel) { ssh_rx_str_ctx(wctx, "Channel open failed\r\n"); goto cleanup; }

    static const char *const k_terms[3] = { "dumb", "vt100", "xterm-256color" };
    const char *term_s = k_terms[term_idx < 3 ? term_idx : 1];
    libssh2_channel_request_pty_ex(channel, term_s, (unsigned int)strlen(term_s),
                                   NULL, 0, pty_cols, pty_rows, 0, 0);
    if (libssh2_channel_shell(channel) != 0) {
        ssh_rx_str_ctx(wctx, "Shell request failed\r\n");
        goto cleanup;
    }

    if (keepalive > 0) {
        libssh2_keepalive_config(session, 1, keepalive);
    }
    libssh2_session_set_blocking(session, 0);
    if (!worker_is_current(wctx)) goto cleanup;
    s_connected = true;

    uint8_t raw[2048];
    TickType_t last_ka = xTaskGetTickCount();
    bool       cmd_pending      = (wctx->prof.cmd[0] != '\0');
    bool       saw_shell_rx     = false;
    TickType_t shell_start_tick = last_ka;
    TickType_t last_rx_tick     = last_ka;

    while (worker_is_current(wctx)) {
        if (s_winch_pending) {
            s_winch_pending = false;
            int wc = s_vis_cols > 20 ? (int)s_vis_cols : 80;
            int wr = s_vis_rows > 4  ? (int)s_vis_rows : 24;
            libssh2_channel_request_pty_size_ex(channel, wc, wr, 0, 0);
        }

        bool io_active = false;
        size_t burst = 0;
        bool chan_err = false;
        bool rx_stalled = false;
        while (worker_is_current(wctx) && burst < 32768) {
            /* Backpressure: never read more bytes than s_rx_buf can accept */
            size_t room = ssh_rx_free_space_ctx(wctx);
            if (room == 0) {
                rx_stalled = true;
                break;
            }
            size_t want = room < sizeof(raw) ? room : sizeof(raw);
            ssize_t n = libssh2_channel_read(channel, (char *)raw, want);
            if (n > 0) {
                ssh_rx_append_ctx(wctx, raw, (size_t)n);
                saw_shell_rx = true;
                last_rx_tick = xTaskGetTickCount();
                burst += (size_t)n;
                io_active = true;
            } else if (n < 0 && n != LIBSSH2_ERROR_EAGAIN) {
                chan_err = true;
                break;
            } else {
                break;
            }
        }
        if (chan_err) break;

        if (!rx_stalled) {
            size_t room = ssh_rx_free_space_ctx(wctx);
            if (room > 0) {
                size_t want = room < sizeof(raw) ? room : sizeof(raw);
                ssize_t ne = libssh2_channel_read_stderr(channel, (char *)raw, want);
                if (ne > 0) {
                    ssh_rx_append_ctx(wctx, raw, (size_t)ne);
                    saw_shell_rx = true;
                    last_rx_tick = xTaskGetTickCount();
                    io_active = true;
                }
            }
        }

        /* Run optional post-connect startup command once shell prompt settles */
        if (cmd_pending) {
            TickType_t now_t = xTaskGetTickCount();
            bool ready = (saw_shell_rx && (now_t - last_rx_tick) >= pdMS_TO_TICKS(180)) ||
                         ((now_t - shell_start_tick) >= pdMS_TO_TICKS(1800));
            if (ready) {
                cmd_pending = false;
                char cmd_line[132];
                int clen = snprintf(cmd_line, sizeof(cmd_line), "%s\r", wctx->prof.cmd);
                if (clen > 0) {
                    size_t sent = 0;
                    while (sent < (size_t)clen && worker_is_current(wctx)) {
                        ssize_t wr = libssh2_channel_write(channel, cmd_line + sent, (size_t)clen - sent);
                        if (wr > 0) sent += (size_t)wr;
                        else if (wr == LIBSSH2_ERROR_EAGAIN) vTaskDelay(pdMS_TO_TICKS(5));
                        else break;
                    }
                }
            }
        }

        uint8_t tx_local[SSH_TX_BUF_SZ];
        size_t tx_n = 0;
        if (xSemaphoreTake(s_io_mtx, 0) == pdTRUE) {
            if (worker_is_current(wctx) && s_tx_len > 0) {
                tx_n = s_tx_len;
                memcpy(tx_local, s_tx_buf, tx_n);
                s_tx_len = 0;
            }
            xSemaphoreGive(s_io_mtx);
        }
        if (tx_n > 0) {
            io_active = true;
            size_t sent = 0;
            while (sent < tx_n && worker_is_current(wctx)) {
                ssize_t wr = libssh2_channel_write(channel, (const char *)(tx_local + sent), tx_n - sent);
                if (wr > 0) sent += (size_t)wr;
                else if (wr == LIBSSH2_ERROR_EAGAIN) vTaskDelay(pdMS_TO_TICKS(5));
                else break;
            }
        }
        if (keepalive > 0 && (xTaskGetTickCount() - last_ka) >= pdMS_TO_TICKS(keepalive * 1000U)) {
            int next_ka = 0;
            libssh2_keepalive_send(session, &next_ka);
            last_ka = xTaskGetTickCount();
        }
        if (!rx_stalled && libssh2_channel_eof(channel)) break;
        vTaskDelay(pdMS_TO_TICKS(rx_stalled ? 5 : (io_active ? 1 : 5)));
    }

cleanup:
    memset(pass, 0, sizeof(pass));
    if (channel) { libssh2_channel_close(channel); libssh2_channel_free(channel); }
    if (session) { libssh2_session_disconnect(session, "bye"); libssh2_session_free(session); }
    if (sock >= 0) {
        if (s_io_mtx) {
            xSemaphoreTake(s_io_mtx, portMAX_DELAY);
            wctx->sock = -1;
            xSemaphoreGive(s_io_mtx);
        } else {
            wctx->sock = -1;
        }
        close(sock);
    }

    bool was_current = false;
    if (s_io_mtx) {
        xSemaphoreTake(s_io_mtx, portMAX_DELAY);
        if (s_active_ctx == wctx) {
            s_active_ctx = NULL;
        }
        if (wctx->gen == s_session_gen) {
            was_current   = true;
            s_connected   = false;
            s_running     = false;
            s_prompt_mode = SSH_PROMPT_NONE;
        }
        xSemaphoreGive(s_io_mtx);
    } else if (s_active_ctx == wctx) {
        s_active_ctx = NULL;
    }
    if (was_current) {
        ssh_rx_str("\x1b[?1049l\x1b[0m\r\n[Disconnected - press Enter to reconnect]\r\n");
    }
    ESP_LOGI(TAG, "SSH worker exited (gen=%lu current=%d)", (unsigned long)wctx->gen, (int)was_current);

    bool used_caps = wctx->used_caps;
    memset(&wctx->prof, 0, sizeof(wctx->prof));
    free(wctx);
    s_worker_cnt--;
    if (used_caps) vTaskDeleteWithCaps(NULL);
    else           vTaskDelete(NULL);
}

/* ==================== CHROME, LIVE/LINE INPUT & CONTEXT MENU ==================== */
static void update_chrome(bool force)
{
    ssh_prompt_t pm = s_prompt_mode;
    int st = s_connected ? 3 : (pm != SSH_PROMPT_NONE ? 2 : (s_running ? 1 : 0));
    if (!force && st == s_last_hdr_st) return;
    s_last_hdr_st = st;

    const char *nm = s_active_prof.name[0] ? s_active_prof.name : s_active_prof.host;
    const char *st_s = (st == 3) ? "CONNECTED" : (st == 2 ? "AUTH" : (st == 1 ? "CONNECTING" : "DISCONNECTED"));
    bool rex_m = is_rex_mode();
    bool tel_m = is_telnet_mode();

    char sub[112];
    if (!s_has_prof) {
        snprintf(sub, sizeof(sub), "NO HOST");
    } else if (rex_m && st == 3 && s_rex_snap.session_id[0]) {
        const char *sl = s_rex_snap.session_label[0] ? s_rex_snap.session_label : "session";
        const char *bl = s_rex_snap.block_label[0] ? s_rex_snap.block_label
                       : (s_rex_snap.window_label[0] ? s_rex_snap.window_label : "");
        const char *ps = s_rex_snap.prog_state;
        bool show_ps = ps[0] && strcasecmp(ps, "idle") != 0;
        if (bl[0] && show_ps) {
            snprintf(sub, sizeof(sub), "%.24s / %.24s  [%s]", sl, bl, ps);
        } else if (bl[0]) {
            snprintf(sub, sizeof(sub), "%.28s / %.28s", sl, bl);
        } else if (show_ps) {
            snprintf(sub, sizeof(sub), "%.36s  [%s]", sl, ps);
        } else {
            snprintf(sub, sizeof(sub), "%.48s", sl);
        }
    } else {
        snprintf(sub, sizeof(sub), "%.48s  %s", nm, st_s);
    }
    ui_shell_set_top_title(rex_m ? "REX" : (tel_m ? "TELNET" : "SSH"), sub);

    static const char *const k_terms[3] = { "DUMB", "VT100", "XTERM" };
    char right[88];
    if (s_has_prof) {
        if (rex_m) {
            int cur_i = 0;
            for (int i = 0; i < s_rex_snap.block_count; i++) {
                if (strcmp(s_rex_snap.blocks[i].id, s_rex_snap.block_id) == 0) { cur_i = i + 1; break; }
            }
            if (st == 3 && s_rex_snap.block_count > 0) {
                snprintf(right, sizeof(right), "%.24s:%u  %s  REX %d/%d",
                         s_active_prof.host,
                         (unsigned)(s_active_prof.port ? s_active_prof.port : 22),
                         s_live_mode ? "LIVE" : "LINE",
                         cur_i > 0 ? cur_i : 1, s_rex_snap.block_count);
            } else {
                snprintf(right, sizeof(right), "%.28s:%u  %s  REX",
                         s_active_prof.host,
                         (unsigned)(s_active_prof.port ? s_active_prof.port : 22),
                         s_live_mode ? "LIVE" : "LINE");
            }
        } else {
            snprintf(right, sizeof(right), "%.30s:%u  %s  %s",
                     s_active_prof.host,
                     (unsigned)(s_active_prof.port ? s_active_prof.port : (tel_m ? 23 : 22)),
                     s_live_mode ? "LIVE" : "LINE",
                     k_terms[s_term_idx < 3 ? s_term_idx : 1]);
        }
    } else {
        snprintf(right, sizeof(right), "%s  %s", tel_m ? "TELNET" : "SSH2", s_live_mode ? "LIVE" : "LINE");
    }
    ui_shell_set_status_right(right);
}

static void stop_session(void)
{
    int sock_to_shut = -1;
    if (s_io_mtx) {
        xSemaphoreTake(s_io_mtx, portMAX_DELAY);
        s_session_gen++;
        s_running        = false;
        s_connected      = false;
        s_prompt_aborted = true;
        s_prompt_mode    = SSH_PROMPT_NONE;
        if (s_active_ctx) {
            s_active_ctx->running = false;
            sock_to_shut = s_active_ctx->sock;
            s_active_ctx = NULL;
        }
        xSemaphoreGive(s_io_mtx);
    } else {
        s_session_gen++;
        s_running   = false;
        s_connected = false;
        s_active_ctx = NULL;
    }
    if (s_prompt_sem) xSemaphoreGive(s_prompt_sem);
    if (sock_to_shut >= 0) shutdown(sock_to_shut, SHUT_RDWR);
    s_last_hdr_st = -1;
    update_chrome(true);
}

static void start_session(void)
{
    if (s_running || !s_has_prof || !s_active_prof.host[0]) return;

    /* Snapshot settings & profile into a dedicated per-session worker context so a
     * lingering worker from an earlier connection can NEVER read or mutate this session. */
    ssh_worker_ctx_t *wctx = heap_caps_calloc(1, sizeof(ssh_worker_ctx_t),
                                              MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!wctx) wctx = calloc(1, sizeof(ssh_worker_ctx_t));
    if (!wctx) {
        ui_shell_toast("Out of memory");
        return;
    }

    wctx->prof      = s_active_prof;
    wctx->is_telnet = s_telnet_mode;
    wctx->running   = true;
    wctx->sock      = -1;

    g3k_state_lock();
    if (s_telnet_mode) {
        wctx->term_idx  = g3k_state_get()->settings.telnet_term_type;
        wctx->keepalive = g3k_state_get()->settings.telnet_keepalive;
        wctx->timeout_s = g3k_state_get()->settings.telnet_timeout;
    } else {
        wctx->term_idx  = g3k_state_get()->settings.ssh_term_type;
        wctx->keepalive = g3k_state_get()->settings.ssh_keepalive;
        wctx->timeout_s = g3k_state_get()->settings.ssh_timeout;
    }
    g3k_state_unlock();

    int old_sock = -1;
    if (s_io_mtx) {
        xSemaphoreTake(s_io_mtx, portMAX_DELAY);
        if (s_active_ctx) {
            s_active_ctx->running = false;
            old_sock = s_active_ctx->sock;
        }
        wctx->gen    = ++s_session_gen;
        s_active_ctx = wctx;
        s_rx_len     = 0;
        s_tx_len     = 0;
        s_has_toast  = false;
        s_connected  = false;
        s_running    = true;
        xSemaphoreGive(s_io_mtx);
    } else {
        wctx->gen    = ++s_session_gen;
        s_active_ctx = wctx;
        s_rx_len     = 0;
        s_tx_len     = 0;
        s_connected  = false;
        s_running    = true;
    }
    if (old_sock >= 0) shutdown(old_sock, SHUT_RDWR);

    s_esc_state   = 0;
    s_utf8_rem    = 0;
    s_last_hdr_st = -1;
    s_last_prompt = (ssh_prompt_t)-1;
    memset(&s_rex_snap, 0, sizeof(s_rex_snap));
    update_chrome(true);

    /* Allocate SSH worker stack in L1/L2-cached PSRAM so it NEVER spills into uncached slow LP_RAM */
    s_worker_cnt++;
    wctx->used_caps = true;
    if (xTaskCreatePinnedToCoreWithCaps(ssh_worker_task, "g3k_ssh", 24576, wctx, 5, NULL,
                                        1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdTRUE) {
        wctx->used_caps = false;
        if (xTaskCreate(ssh_worker_task, "g3k_ssh", 24576, wctx, 5, NULL) != pdTRUE) {
            s_worker_cnt--;
            if (s_io_mtx) {
                xSemaphoreTake(s_io_mtx, portMAX_DELAY);
                if (s_active_ctx == wctx) s_active_ctx = NULL;
                s_running = false;
                xSemaphoreGive(s_io_mtx);
            } else {
                if (s_active_ctx == wctx) s_active_ctx = NULL;
                s_running = false;
            }
            memset(&wctx->prof, 0, sizeof(wctx->prof));
            free(wctx);
            ui_shell_toast("Task error");
            update_chrome(true);
        }
    }
}

static void send_ctrlc(void)
{
    if (s_prompt_mode != SSH_PROMPT_NONE) {
        ssh_rx_str("^C\r\n");
        stop_session();
        return;
    }
    const uint8_t c = 0x03;
    ssh_tx_queue(&c, 1);
}

static void open_ssh_ctx(void);
static bool ssh_live_key_cb(uint32_t lv_key, uint8_t mod, uint8_t hid, void *ctx);
static void ssh_live_commit_cb(const char *utf8, void *ctx);
static bool ssh_line_key_cb(uint32_t lv_key, uint8_t mod, uint8_t hid, void *ctx);
static void ssh_line_commit_cb(const char *utf8, void *ctx);

static void on_send_line(lv_event_t *e)
{
    (void)e;
    if (!s_tx_ta) return;
    const char *txt = lv_textarea_get_text(s_tx_ta);
    if (!txt) txt = "";

    ssh_prompt_t pm = s_prompt_mode;
    if (pm == SSH_PROMPT_USER || pm == SSH_PROMPT_PASS) {
        if (pm == SSH_PROMPT_USER) {
            ssh_rx_str(txt);
            ssh_rx_str("\r\n");
        } else {
            ssh_rx_str("\r\n");
        }
        if (s_io_mtx && xSemaphoreTake(s_io_mtx, pdMS_TO_TICKS(50)) == pdTRUE) {
            snprintf(s_prompt_reply, sizeof(s_prompt_reply), "%s", txt);
            s_prompt_submitted = true;
            s_prompt_aborted   = false;
            xSemaphoreGive(s_io_mtx);
        }
        lv_textarea_set_text(s_tx_ta, "");
        if (s_prompt_sem) xSemaphoreGive(s_prompt_sem);
        return;
    }

    if (!s_running && s_has_prof) {
        hal_audio_play(HAL_SFX_CONFIRM);
        start_session();
        return;
    }

    if (txt[0]) hist_push(txt);
    s_hist_browsing = false;
    char line[260];
    int n = snprintf(line, sizeof(line), "%s\r", txt);
    if (n > 0 && ssh_tx_queue(line, (size_t)n)) {
        hal_audio_play(HAL_SFX_NAV);
        s_scroll_off = 0;
        lv_textarea_set_text(s_tx_ta, "");
    } else if (!s_connected) {
        hal_audio_play(HAL_SFX_ERROR);
        ui_shell_toast("Not connected");
    }
}

static void send_live_bytes(const uint8_t *data, size_t len)
{
    if (!data || len == 0) return;
    if (!ssh_tx_queue(data, len)) {
        hal_audio_play(HAL_SFX_ERROR);
        ui_shell_toast("Not connected");
        return;
    }
    s_scroll_off = 0;
}

static void ssh_live_commit_cb(const char *utf8, void *ctx)
{
    (void)ctx;
    if (!utf8 || !utf8[0]) return;
    send_live_bytes((const uint8_t *)utf8, strlen(utf8));
}

static bool ssh_live_key_cb(uint32_t lv_key, uint8_t mod, uint8_t hid, void *ctx)
{
    (void)ctx;
    if (HAL_IS_MENU_KEY(lv_key, mod, hid)) { open_ssh_ctx(); return true; }

    bool ctrl  = (mod & (HAL_MOD_LCTRL  | HAL_MOD_RCTRL))  != 0;
    bool alt   = (mod & (HAL_MOD_LALT   | HAL_MOD_RALT))   != 0;
    bool gui   = (mod & (HAL_MOD_LGUI   | HAL_MOD_RGUI))   != 0;
    bool shift = (mod & (HAL_MOD_LSHIFT | HAL_MOD_RSHIFT)) != 0;

    if (gui) return false;

    /* Alt + printable -> Rex pane cycle on Alt+[/], else ESC + char (Meta key) */
    if (alt) {
        if (is_rex_mode() && s_connected) {
            if (lv_key == '[' || hid == 0x2F) {
                hal_audio_play(HAL_SFX_NAV);
                rex_queue_cmd_safe(REX_CMD_PREV_BLOCK, NULL, NULL);
                return true;
            }
            if (lv_key == ']' || hid == 0x30) {
                hal_audio_play(HAL_SFX_NAV);
                rex_queue_cmd_safe(REX_CMD_NEXT_BLOCK, NULL, NULL);
                return true;
            }
        }
        if (lv_key >= 0x20 && lv_key <= 0x7E) {
            uint8_t seq[2] = { 0x1B, (uint8_t)lv_key };
            send_live_bytes(seq, 2);
            return true;
        }
        return false;
    }

    /* Ctrl+A .. Ctrl+Z -> 0x01 .. 0x1A */
    if (ctrl && lv_key >= 0x01 && lv_key <= 0x1A) {
        uint8_t b = (uint8_t)lv_key;
        send_live_bytes(&b, 1);
        return true;
    }

    if (lv_key == LV_KEY_ENTER) {
        if (!s_running && s_has_prof) {
            hal_audio_play(HAL_SFX_CONFIRM);
            start_session();
            return true;
        }
        uint8_t b = '\r';
        send_live_bytes(&b, 1);
        return true;
    }
    if (lv_key == LV_KEY_BACKSPACE) {
        uint8_t b = 0x7F;
        send_live_bytes(&b, 1);
        return true;
    }
    if (lv_key == LV_KEY_NEXT) {
        uint8_t b = 0x09;
        send_live_bytes(&b, 1);
        return true;
    }
    if (lv_key == LV_KEY_PREV) {
        send_live_bytes((const uint8_t *)"\x1b[Z", 3); /* Shift+Tab BackTab */
        return true;
    }
    if (lv_key == LV_KEY_ESC) {
        uint8_t b = 0x1B;
        send_live_bytes(&b, 1);
        return true;
    }

    /* Shift + PgUp/PgDn scrolls local scrollback */
    if (shift && (hid == 0x4B || lv_key == HAL_KEY_PGUP)) { term_scroll_by(-(s_vis_rows - 2)); return true; }
    if (shift && (hid == 0x4E || lv_key == HAL_KEY_PGDN)) { term_scroll_by(+(s_vis_rows - 2)); return true; }

    const char *seq = NULL;
    if (hid == 0x4B || lv_key == HAL_KEY_PGUP)      seq = "\x1b[5~";
    else if (hid == 0x4E || lv_key == HAL_KEY_PGDN) seq = "\x1b[6~";
    else switch (lv_key) {
    case LV_KEY_UP:    seq = s_app_cursor ? "\x1bOA" : "\x1b[A"; break;
    case LV_KEY_DOWN:  seq = s_app_cursor ? "\x1bOB" : "\x1b[B"; break;
    case LV_KEY_RIGHT: seq = s_app_cursor ? "\x1bOC" : "\x1b[C"; break;
    case LV_KEY_LEFT:  seq = s_app_cursor ? "\x1bOD" : "\x1b[D"; break;
    case LV_KEY_HOME:  seq = "\x1b[H";  break;
    case LV_KEY_END:   seq = "\x1b[F";  break;
    case LV_KEY_DEL:   seq = "\x1b[3~"; break;
    default: break;
    }
    if (seq) {
        send_live_bytes((const uint8_t *)seq, strlen(seq));
        return true;
    }

    if (lv_key >= 0x20 && lv_key <= 0x7E) {
        uint8_t b = (uint8_t)lv_key;
        send_live_bytes(&b, 1);
        return true;
    }
    return true;
}

static void ssh_line_commit_cb(const char *utf8, void *ctx)
{
    (void)ctx;
    if (!s_tx_ta || s_prompt_mode != SSH_PROMPT_NONE || !utf8 || !utf8[0]) return;
    s_hist_browsing = false;
    lv_textarea_add_text(s_tx_ta, utf8);
}

static bool ssh_line_key_cb(uint32_t lv_key, uint8_t mod, uint8_t hid, void *ctx)
{
    (void)ctx;
    if (!s_tx_ta) return false;
    if (HAL_IS_MENU_KEY(lv_key, mod, hid)) { open_ssh_ctx(); return true; }

    bool ctrl = (mod & (HAL_MOD_LCTRL | HAL_MOD_RCTRL)) != 0;
    bool alt  = (mod & (HAL_MOD_LALT  | HAL_MOD_RALT))  != 0;
    bool gui  = (mod & (HAL_MOD_LGUI  | HAL_MOD_RGUI))  != 0;

    if (alt && is_rex_mode() && s_connected && s_prompt_mode == SSH_PROMPT_NONE) {
        if (lv_key == '[' || hid == 0x2F) {
            hal_audio_play(HAL_SFX_NAV);
            rex_queue_cmd_safe(REX_CMD_PREV_BLOCK, NULL, NULL);
            return true;
        }
        if (lv_key == ']' || hid == 0x30) {
            hal_audio_play(HAL_SFX_NAV);
            rex_queue_cmd_safe(REX_CMD_NEXT_BLOCK, NULL, NULL);
            return true;
        }
    }

    if (lv_key == 0x03) { send_ctrlc(); return true; }
    if (lv_key == 0x04 && s_connected && s_prompt_mode == SSH_PROMPT_NONE) {
        const uint8_t c = 0x04;
        ssh_tx_queue(&c, 1);
        return true;
    }
    if (lv_key == LV_KEY_ESC) {
        if (s_prompt_mode != SSH_PROMPT_NONE) {
            hal_audio_play(HAL_SFX_BACK);
            stop_session();
            return true;
        }
        return true;
    }
    if (s_prompt_mode == SSH_PROMPT_NONE) {
        if (lv_key == LV_KEY_UP)   { hist_step(-1); return true; }
        if (lv_key == LV_KEY_DOWN) { hist_step(+1); return true; }
        if (lv_key == LV_KEY_NEXT) { if (!s_hist_browsing) hist_step(-1); return true; }
        if (hid == 0x4B || lv_key == HAL_KEY_PGUP) { term_scroll_by(-(s_vis_rows - 2)); return true; }
        if (hid == 0x4E || lv_key == HAL_KEY_PGDN) { term_scroll_by(+(s_vis_rows - 2)); return true; }
    }
    if (lv_key == LV_KEY_ENTER) {
        s_hist_browsing = false;
        on_send_line(NULL);
        return true;
    }
    if (ctrl && (hid == 0x18 || lv_key == 0x15)) { /* Ctrl+U clear line */
        s_hist_browsing = false;
        lv_textarea_set_text(s_tx_ta, "");
        return true;
    }
    if ((alt || ctrl) && lv_key == LV_KEY_BACKSPACE) {
        s_hist_browsing = false;
        const char *txt = lv_textarea_get_text(s_tx_ta);
        uint32_t pos = lv_textarea_get_cursor_pos(s_tx_ta);
        if (pos > 0 && txt) {
            uint32_t p = pos;
            while (p > 0 && txt[p - 1] == ' ') p--;
            while (p > 0 && txt[p - 1] != ' ') p--;
            while (pos > p) { lv_textarea_delete_char(s_tx_ta); pos--; }
        }
        return true;
    }
    if (lv_key == LV_KEY_BACKSPACE) { s_hist_browsing = false; lv_textarea_delete_char(s_tx_ta); return true; }
    if (lv_key == LV_KEY_DEL)       { s_hist_browsing = false; lv_textarea_delete_char_forward(s_tx_ta); return true; }
    if (lv_key == LV_KEY_LEFT)      { lv_textarea_cursor_left(s_tx_ta); return true; }
    if (lv_key == LV_KEY_RIGHT)     { lv_textarea_cursor_right(s_tx_ta); return true; }
    if (lv_key == LV_KEY_HOME)      { lv_textarea_set_cursor_pos(s_tx_ta, 0); return true; }
    if (lv_key == LV_KEY_END)       { lv_textarea_set_cursor_pos(s_tx_ta, LV_TEXTAREA_CURSOR_LAST); return true; }
    if (!ctrl && !alt && !gui && lv_key >= 0x20 && lv_key <= 0x7E) {
        s_hist_browsing = false;
        lv_textarea_add_char(s_tx_ta, lv_key);
        return true;
    }
    return true;
}

static void on_tx_ta_click(lv_event_t *e)
{
    (void)e;
    if (!s_tx_ta) return;
    ssh_prompt_t pm = s_prompt_mode;
    lv_obj_add_state(s_tx_ta, LV_STATE_FOCUSED);
    ui_shell_set_custom_input(ssh_line_key_cb,
                              pm == SSH_PROMPT_NONE ? ssh_line_commit_cb : NULL,
                              s_tx_ta);
}

static void sync_input_mode_ui(bool force)
{
    ssh_prompt_t pm = s_prompt_mode;
    bool mode_changed = force || (pm != s_last_prompt) || (s_live_mode != s_last_live);

    if (mode_changed) {
        s_last_prompt = pm;
        s_last_live   = s_live_mode;

        bool show_bar = tx_bar_should_show();
        if (s_tx_bar) {
            if (show_bar) lv_obj_remove_flag(s_tx_bar, LV_OBJ_FLAG_HIDDEN);
            else          lv_obj_add_flag(s_tx_bar, LV_OBJ_FLAG_HIDDEN);
        }
        term_recalc_layout();

        if (s_ps_lbl) {
            if (pm == SSH_PROMPT_USER)      lv_label_set_text(s_ps_lbl, "login:");
            else if (pm == SSH_PROMPT_PASS) lv_label_set_text(s_ps_lbl, "pass:");
            else                            lv_label_set_text(s_ps_lbl, "TX>");
        }
        if (s_tx_ta) {
            lv_textarea_set_password_mode(s_tx_ta, pm == SSH_PROMPT_PASS);
            if (pm == SSH_PROMPT_USER)      lv_textarea_set_placeholder_text(s_tx_ta, "username");
            else if (pm == SSH_PROMPT_PASS) lv_textarea_set_placeholder_text(s_tx_ta, "password");
            else                            lv_textarea_set_placeholder_text(s_tx_ta, "");
            lv_textarea_set_text(s_tx_ta, "");
            if (show_bar) lv_obj_add_state(s_tx_ta, LV_STATE_FOCUSED);
            else          lv_obj_remove_state(s_tx_ta, LV_STATE_FOCUSED);
        }

        if (s_live_mode && pm == SSH_PROMPT_NONE) {
            if (is_rex_mode()) {
                const g3k_hint_t hints[] = {
                    { "Alt+[/]", "Pane" },
                    { "Alt+Z",   "Menu" },
                    { "Alt+Q",   "Exit" },
                };
                ui_shell_set_hints(hints, sizeof(hints) / sizeof(hints[0]));
            } else {
                const g3k_hint_t hints[] = {
                    { "Alt+Z", "Menu" },
                    { "Alt+Q", "Exit" },
                };
                ui_shell_set_hints(hints, sizeof(hints) / sizeof(hints[0]));
            }
        } else if (pm != SSH_PROMPT_NONE) {
            const g3k_hint_t hints[] = {
                { "Enter", "Submit" },
                { "Esc",   "Cancel" },
                { "Alt+Q", "Exit" },
            };
            ui_shell_set_hints(hints, sizeof(hints) / sizeof(hints[0]));
        } else {
            if (is_rex_mode()) {
                const g3k_hint_t hints[] = {
                    { "Up/Down", "History" },
                    { "Enter",   "Send" },
                    { "Alt+[/]", "Pane" },
                    { "Alt+Z",   "Menu" },
                    { "Alt+Q",   "Exit" },
                };
                ui_shell_set_hints(hints, sizeof(hints) / sizeof(hints[0]));
            } else {
                const g3k_hint_t hints[] = {
                    { "Up/Down", "History" },
                    { "Enter",   "Send" },
                    { "Alt+Z",   "Menu" },
                    { "Alt+Q",   "Exit" },
                };
                ui_shell_set_hints(hints, sizeof(hints) / sizeof(hints[0]));
            }
        }
        update_chrome(true);
    }

    if (!ui_shell_is_ctx_open() && (mode_changed || !ui_shell_is_typing())) {
        if (tx_bar_should_show() && s_tx_ta) {
            lv_obj_add_state(s_tx_ta, LV_STATE_FOCUSED);
            ui_shell_set_custom_input(ssh_line_key_cb,
                                      pm == SSH_PROMPT_NONE ? ssh_line_commit_cb : NULL,
                                      s_tx_ta);
        } else if (s_term_pane) {
            ui_shell_set_custom_input(ssh_live_key_cb, ssh_live_commit_cb, s_term_pane);
        }
    }
}

/* Context Menu */
static void ctx_toggle_conn(void *ud) { (void)ud; if (s_running) stop_session(); else start_session(); }
static void ctx_ctrlc(void *ud)       { (void)ud; send_ctrlc(); }
static void ctx_clear(void *ud)       { (void)ud; term_clear_all(); term_render(); }

static void toggle_live_mode(void)
{
    s_live_mode = !s_live_mode;
    save_ssh_prefs();
    sync_input_mode_ui(true);
    update_chrome(true);
}

static void ctx_live(void *ud)
{
    (void)ud;
    toggle_live_mode();
    ui_shell_toast(s_live_mode ? "Send: Live" : "Send: Line");
}

static void adj_live(int delta, char *out, size_t sz, void *ud)
{
    (void)delta; (void)ud;
    toggle_live_mode();
    snprintf(out, sz, "%s", s_live_mode ? "Live" : "Line");
}

static void rex_pick_block_cb(void *ud)
{
    int idx = (int)(intptr_t)ud;
    if (idx >= 0 && idx < REX_MAX_BLOCKS && s_rex_pick_ids[idx][0]) {
        rex_queue_cmd_safe(REX_CMD_SWITCH_BLOCK, s_rex_pick_ids[idx], NULL);
    }
}

static void rex_pick_session_cb(void *ud)
{
    int idx = (int)(intptr_t)ud;
    if (idx >= 0 && idx < REX_MAX_SESSIONS && s_rex_pick_ids[idx][0]) {
        rex_queue_cmd_safe(REX_CMD_SWITCH_SESSION, s_rex_pick_ids[idx], NULL);
    }
}

static void ctx_rex_panes(void *ud)
{
    (void)ud;
    if (s_rex_snap.block_count <= 0) {
        ui_shell_toast("No panes");
        return;
    }
    g3k_ctx_item_t items[REX_MAX_BLOCKS];
    int n = s_rex_snap.block_count;
    if (n > REX_MAX_BLOCKS) n = REX_MAX_BLOCKS;
    for (int i = 0; i < n; i++) {
        const rex_block_info_t *b = &s_rex_snap.blocks[i];
        bool active = (strcmp(b->id, s_rex_snap.block_id) == 0);
        const char *wl = b->window_label[0] ? b->window_label : "Window";
        if (b->label[0]) {
            snprintf(s_rex_pick_lbls[i], sizeof(s_rex_pick_lbls[i]), "%s / %s", wl, b->label);
        } else {
            snprintf(s_rex_pick_lbls[i], sizeof(s_rex_pick_lbls[i]), "%s #%d", wl, i + 1);
        }
        snprintf(s_rex_pick_vals[i], sizeof(s_rex_pick_vals[i]), "%s", active ? "*" : "");
        snprintf(s_rex_pick_ids[i], sizeof(s_rex_pick_ids[i]), "%s", b->id);
        items[i].label     = s_rex_pick_lbls[i];
        items[i].right     = s_rex_pick_vals[i];
        items[i].cb        = rex_pick_block_cb;
        items[i].user_data = (void *)(intptr_t)i;
        items[i].adj_cb    = NULL;
    }
    ui_shell_open_picker("REX PANES", items, (size_t)n);
}

static void ctx_rex_sessions(void *ud)
{
    (void)ud;
    if (s_rex_snap.session_count <= 0) {
        ui_shell_toast("No sessions");
        return;
    }
    g3k_ctx_item_t items[REX_MAX_SESSIONS];
    int n = s_rex_snap.session_count;
    if (n > REX_MAX_SESSIONS) n = REX_MAX_SESSIONS;
    for (int i = 0; i < n; i++) {
        const rex_session_info_t *s = &s_rex_snap.sessions[i];
        bool active = (strcmp(s->id, s_rex_snap.session_id) == 0);
        snprintf(s_rex_pick_lbls[i], sizeof(s_rex_pick_lbls[i]), "%s",
                 s->label[0] ? s->label : s->id);
        snprintf(s_rex_pick_vals[i], sizeof(s_rex_pick_vals[i]), "%s", active ? "*" : "");
        snprintf(s_rex_pick_ids[i], sizeof(s_rex_pick_ids[i]), "%s", s->id);
        items[i].label     = s_rex_pick_lbls[i];
        items[i].right     = s_rex_pick_vals[i];
        items[i].cb        = rex_pick_session_cb;
        items[i].user_data = (void *)(intptr_t)i;
        items[i].adj_cb    = NULL;
    }
    ui_shell_open_picker("REX SESSIONS", items, (size_t)n);
}

static void ctx_rex_new_win(void *ud)   { (void)ud; rex_queue_cmd_safe(REX_CMD_NEW_WINDOW, NULL, NULL); }
static void ctx_rex_new_split(void *ud) { (void)ud; rex_queue_cmd_safe(REX_CMD_NEW_SPLIT, NULL, NULL); }
static void ctx_rex_close(void *ud)     { (void)ud; rex_queue_cmd_safe(REX_CMD_CLOSE_BLOCK, NULL, NULL); }

static void open_ssh_ctx(void)
{
    if (is_rex_mode() && s_connected) {
        static char pane_v[24];
        static char sess_v[32];
        int cur_i = 0;
        for (int i = 0; i < s_rex_snap.block_count; i++) {
            if (strcmp(s_rex_snap.blocks[i].id, s_rex_snap.block_id) == 0) { cur_i = i + 1; break; }
        }
        snprintf(pane_v, sizeof(pane_v), "%d/%d", cur_i > 0 ? cur_i : 1,
                 s_rex_snap.block_count > 0 ? s_rex_snap.block_count : 1);
        snprintf(sess_v, sizeof(sess_v), "%.24s",
                 s_rex_snap.session_label[0] ? s_rex_snap.session_label : "-");
        const g3k_ctx_item_t items[] = {
            { "Switch Pane",    pane_v,                        ctx_rex_panes,     NULL, NULL },
            { "Switch Session", sess_v,                        ctx_rex_sessions,  NULL, NULL },
            { "New Window",     "+",                           ctx_rex_new_win,   NULL, NULL },
            { "Split Pane",     "|",                           ctx_rex_new_split, NULL, NULL },
            { "Close Pane",     "x",                           ctx_rex_close,     NULL, NULL },
            { "Send Mode",      s_live_mode ? "Live" : "Line", ctx_live,          NULL, adj_live },
            { "Send Ctrl+C",    "^C",                          ctx_ctrlc,         NULL, NULL },
            { "Clear Screen",   "",                            ctx_clear,         NULL, NULL },
            { "Disconnect",     "",                            ctx_toggle_conn,   NULL, NULL },
        };
        ui_shell_open_ctx("REX", items, sizeof(items) / sizeof(items[0]));
        return;
    }

    const g3k_ctx_item_t items[] = {
        { s_running ? "Disconnect" : "Reconnect", "",                              ctx_toggle_conn, NULL, NULL },
        { "Send Mode",    s_live_mode ? "Live" : "Line",                           ctx_live,        NULL, adj_live },
        { "Send Ctrl+C",  "^C",                                                    ctx_ctrlc,       NULL, NULL },
        { "Clear Screen", "",                                                      ctx_clear,       NULL, NULL },
    };
    ui_shell_open_ctx(is_rex_mode() ? "REX" : (is_telnet_mode() ? "TELNET" : "SECURE SHELL"),
                      items, sizeof(items) / sizeof(items[0]));
}

static bool ssh_key_cb(uint32_t lv_key, uint8_t mod, uint8_t hid, void *ctx)
{
    (void)ctx;
    if (HAL_IS_MENU_KEY(lv_key, mod, hid)) { open_ssh_ctx(); return true; }
    if (lv_key == 0x03) { send_ctrlc(); return true; }

    /* Transparently re-arm custom input (e.g. immediately after dismissing Alt+Z with Esc) */
    if (tx_bar_should_show() && s_tx_ta) {
        ui_shell_set_custom_input(ssh_line_key_cb,
                                  s_prompt_mode == SSH_PROMPT_NONE ? ssh_line_commit_cb : NULL,
                                  s_tx_ta);
        return ssh_line_key_cb(lv_key, mod, hid, s_tx_ta);
    }
    if (s_live_mode && s_term_pane) {
        ui_shell_set_custom_input(ssh_live_key_cb, ssh_live_commit_cb, s_term_pane);
        return ssh_live_key_cb(lv_key, mod, hid, s_term_pane);
    }
    return false;
}

static void ssh_poll_cb(lv_timer_t *t)
{
    (void)t;
    if (s_rex_dirty && s_io_mtx) {
        if (xSemaphoreTake(s_io_mtx, 0) == pdTRUE) {
            s_rex_dirty = false;
            if (s_rex) rex_client_get_snapshot(s_rex, &s_rex_snap);
            else       memset(&s_rex_snap, 0, sizeof(s_rex_snap));
            xSemaphoreGive(s_io_mtx);
            update_chrome(true);
        }
    }
    update_chrome(false);
    sync_input_mode_ui(false);
    if (!s_io_mtx || !s_main_scr || !s_rx_buf) return;

    char toast_local[96] = {0};
    EXT_RAM_BSS_ATTR static uint8_t local[32768];
    size_t n = 0;
    if (xSemaphoreTake(s_io_mtx, 0) == pdTRUE) {
        if (s_has_toast) {
            snprintf(toast_local, sizeof(toast_local), "%s", s_pending_toast);
            s_has_toast = false;
        }
        if (s_rx_len > 0) {
            n = s_rx_len > sizeof(local) ? sizeof(local) : s_rx_len;
            memcpy(local, s_rx_buf, n);
            if (n < s_rx_len) memmove(s_rx_buf, s_rx_buf + n, s_rx_len - n);
            s_rx_len -= n;
        }
        xSemaphoreGive(s_io_mtx);
    }
    if (toast_local[0]) {
        ui_shell_toast(toast_local);
    }
    if (n > 0) {
        term_feed_bytes(local, n);
        term_render();
    }
}

static void terminal_app_create(lv_obj_t *parent, bool telnet_mode)
{
    const g3k_fonts_t *f = g3k_fonts_get();
    if (!s_io_mtx)     s_io_mtx     = xSemaphoreCreateMutex();
    if (!s_prompt_sem) s_prompt_sem = xSemaphoreCreateBinary();
    s_telnet_mode   = telnet_mode;
    s_rx_len        = 0;
    s_tx_len        = 0;
    s_esc_state     = 0;
    s_utf8_rem      = 0;
    s_has_prof      = false;
    s_has_toast     = false;
    s_winch_pending = false;
    s_last_hdr_st   = -1;
    s_prompt_mode   = SSH_PROMPT_NONE;
    s_last_prompt   = (ssh_prompt_t)-1;
    memset(&s_active_prof, 0, sizeof(s_active_prof));

    if (!s_rx_buf) {
        s_rx_buf = heap_caps_malloc(SSH_RX_RING_SZ, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_rx_buf) s_rx_buf = malloc(SSH_RX_RING_SZ);
    }
    if (!s_scroll_buf) {
        s_scroll_buf = heap_caps_calloc(TERM_SCROLL_MAX, sizeof(vt_row_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    if (!s_main_scr) {
        s_main_scr = heap_caps_calloc(TERM_MAX_VIS_ROWS, sizeof(vt_row_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    if (!s_alt_scr) {
        s_alt_scr = heap_caps_calloc(TERM_MAX_VIS_ROWS, sizeof(vt_row_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    hist_ensure_loaded();
    s_hist_browsing = false;

    int launch_host = telnet_mode ? s_next_telnet : s_next_host;
    if (telnet_mode) s_next_telnet = -1;
    else             s_next_host   = -1;

    g3k_state_lock();
    g3k_state_t *st = g3k_state_get();
    if (telnet_mode) {
        const g3k_telnet_host_t *th = NULL;
        if (launch_host >= 0 && (size_t)launch_host < st->telnet_host_count) {
            th = &st->telnet_hosts[launch_host];
        } else if (st->telnet_host_count > 0) {
            th = &st->telnet_hosts[0];
        }
        if (th) {
            snprintf(s_active_prof.name, sizeof(s_active_prof.name), "%s", th->name);
            snprintf(s_active_prof.host, sizeof(s_active_prof.host), "%s", th->host);
            s_active_prof.port = th->port ? th->port : 23;
            snprintf(s_active_prof.cmd, sizeof(s_active_prof.cmd), "%s", th->cmd);
            s_has_prof = true;
        }
        s_live_mode = st->settings.telnet_live;
        s_term_idx  = st->settings.telnet_term_type < 3 ? st->settings.telnet_term_type : 1;
    } else {
        if (launch_host >= 0 && (size_t)launch_host < st->ssh_host_count) {
            s_active_prof = st->ssh_hosts[launch_host];
            s_has_prof = true;
        } else if (st->ssh_host_count > 0) {
            s_active_prof = st->ssh_hosts[0];
            s_has_prof = true;
        }
        s_live_mode = st->settings.ssh_live;
        s_term_idx  = st->settings.ssh_term_type < 3 ? st->settings.ssh_term_type : 1;
    }
    g3k_state_unlock();

    /* Compute terminal metrics from strict 1:2 monospace terminal font */
    const lv_font_t *tf = f->term_mono ? f->term_mono : f->mono_sm;
    int32_t lh = lv_font_get_line_height(tf);
    s_row_h = (lh > 0 ? lh : 18) + 4;
    int32_t gw = f->term_cell_w > 0 ? f->term_cell_w : lv_font_get_glyph_width(tf, 'M', 0);
    if (gw < 7) gw = 10;
    s_cell_w = gw;
    int32_t cols = (G3K_SCREEN_W - 28) / s_cell_w;
    if (cols < 40) cols = 40;
    if (cols > TERM_MAX_COLS) cols = TERM_MAX_COLS;
    s_vis_cols = cols;

    int32_t init_rows = (G3K_CONTENT_H - (tx_bar_should_show() ? 42 : 0) - 14) / s_row_h;
    if (init_rows < 4) init_rows = 4;
    if (init_rows > TERM_MAX_VIS_ROWS) init_rows = TERM_MAX_VIS_ROWS;
    s_vis_rows = init_rows;

    term_clear_all();

    lv_obj_t *root = g3k_ui_pane(parent, G3K_COL_BG);
    lv_obj_set_size(root, LV_PCT(100), LV_PCT(100));
    lv_obj_remove_flag(root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(root, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(root, 0, 0);

    /* Zero-textarea fixed-row-pool VT100/ANSI terminal canvas */
    s_term_pane = lv_obj_create(root);
    lv_obj_set_size(s_term_pane, LV_PCT(100), LV_PCT(100));
    lv_obj_set_flex_grow(s_term_pane, 1);
    lv_obj_remove_flag(s_term_pane, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_term_pane, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_bg_color(s_term_pane, G3K_COL_TERM_BG, 0);
    lv_obj_set_style_bg_opa(s_term_pane, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_term_pane, 0, 0);
    lv_obj_set_style_radius(s_term_pane, 0, 0);
    lv_obj_set_style_pad_all(s_term_pane, 0, 0);
    lv_obj_add_event_cb(s_term_pane, on_term_touch, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_term_pane, on_term_touch, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(s_term_pane, on_term_touch, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(s_term_pane, on_term_touch, LV_EVENT_PRESS_LOST, NULL);

    /* Background highlight strips (for reverse-video / colored selection bars) */
    for (int i = 0; i < TERM_MAX_VIS_ROWS; i++) {
        lv_obj_t *bg = lv_obj_create(s_term_pane);
        lv_obj_remove_flag(bg, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(bg, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_bg_opa(bg, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(bg, 0, 0);
        lv_obj_set_style_radius(bg, 0, 0);
        lv_obj_set_style_pad_all(bg, 0, 0);
        lv_obj_add_flag(bg, LV_OBJ_FLAG_HIDDEN);
        s_row_bg[i] = bg;
    }

    /* Per-row spangroups (supports ANSI 16/256/TrueColor + bold/dim/underline/reverse) */
    for (int i = 0; i < TERM_MAX_VIS_ROWS; i++) {
        lv_obj_t *sg = lv_spangroup_create(s_term_pane);
        lv_spangroup_set_mode(sg, LV_SPAN_MODE_FIXED);
        lv_spangroup_set_overflow(sg, LV_SPAN_OVERFLOW_CLIP);
        lv_spangroup_set_max_lines(sg, 1);
        lv_obj_set_size(sg, G3K_SCREEN_W - 28, s_row_h);
        lv_obj_set_pos(sg, 14, 8 + i * s_row_h);
        lv_obj_set_style_text_font(sg, tf, 0);
        lv_obj_set_style_text_color(sg, G3K_COL_TERM_FG, 0);
        lv_obj_set_style_bg_opa(sg, LV_OPA_TRANSP, 0);
        lv_obj_remove_flag(sg, LV_OBJ_FLAG_CLICKABLE);
        s_row_span[i] = sg;
    }

    /* Crisp underline cursor indicator */
    s_cursor_obj = lv_obj_create(s_term_pane);
    lv_obj_remove_flag(s_cursor_obj, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(s_cursor_obj, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_bg_color(s_cursor_obj, G3K_COL_TERM_FG, 0);
    lv_obj_set_style_bg_opa(s_cursor_obj, LV_OPA_80, 0);
    lv_obj_set_style_border_width(s_cursor_obj, 0, 0);
    lv_obj_set_style_radius(s_cursor_obj, 0, 0);
    lv_obj_set_style_pad_all(s_cursor_obj, 0, 0);
    lv_obj_set_size(s_cursor_obj, s_cell_w, 2);

    /* Line-compose & Auth-prompt strip (hidden in Live mode once authenticated) */
    s_tx_bar = g3k_ui_pane(root, G3K_COL_SURFACE);
    lv_obj_remove_flag(s_tx_bar, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(s_tx_bar, LV_PCT(100), 42);
    lv_obj_set_style_border_side(s_tx_bar, LV_BORDER_SIDE_TOP, 0);
    lv_obj_set_style_border_color(s_tx_bar, G3K_COL_BORDER, 0);
    lv_obj_set_style_border_width(s_tx_bar, 1, 0);
    lv_obj_set_style_pad_hor(s_tx_bar, 14, 0);
    lv_obj_set_flex_flow(s_tx_bar, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(s_tx_bar, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(s_tx_bar, 10, 0);

    s_ps_lbl = lv_label_create(s_tx_bar);
    lv_label_set_text(s_ps_lbl, "TX>");
    lv_obj_set_style_text_font(s_ps_lbl, f->mono_sm, 0);
    lv_obj_set_style_text_color(s_ps_lbl, G3K_COL_TEXT_MUTED, 0);

    s_tx_ta = g3k_ui_input(s_tx_bar, "", false);
    lv_obj_set_flex_grow(s_tx_ta, 1);
    lv_obj_set_height(s_tx_ta, 36);
    lv_obj_set_style_border_width(s_tx_ta, 0, 0);
    lv_obj_set_style_bg_color(s_tx_ta, G3K_COL_SURFACE, 0);
    lv_obj_add_event_cb(s_tx_ta, on_tx_ta_click, LV_EVENT_CLICKED, NULL);
    lv_group_t *g = hal_input_get_group();
    if (g) lv_group_remove_obj(s_tx_ta);

    lv_obj_t *b_send = g3k_ui_tab_btn(s_tx_bar, "Send", true, on_send_line, NULL);
    if (g) lv_group_remove_obj(b_send);

    sync_input_mode_ui(true);
    update_chrome(true);

    if (s_has_prof) {
        start_session();
    } else {
        ssh_rx_str("No host selected. Press Alt+Q to add a host from Home.\r\n");
    }

    ui_shell_set_app_key_cb(ssh_key_cb, NULL);
    s_tmr = lv_timer_create(ssh_poll_cb, 16, NULL);
}

void app_ssh_create(lv_obj_t *parent)
{
    terminal_app_create(parent, false);
}

void app_telnet_create(lv_obj_t *parent)
{
    terminal_app_create(parent, true);
}

void app_ssh_debug_dump(void)
{
    vt_row_t *scr = active_scr();
    printf("@TERM vis=%dx%d cur=%d,%d sb_cnt=%u sb_off=%d alt=%d top=%d bot=%d esc=%d rex=%d own=%d\n",
           (int)s_vis_cols, (int)s_vis_rows, (int)s_cur_r + 1, (int)s_cur_c + 1,
           (unsigned)s_scroll_cnt, (int)s_scroll_off, (int)s_alt_active,
           (int)s_scroll_top, (int)s_scroll_bot, s_esc_state,
           (int)is_rex_mode(), (int)s_rex_snap.is_owner);
    if (!scr) return;
    static char line[TERM_MAX_COLS * 4 + 8];
    for (int r = 0; r < s_vis_rows && r < TERM_MAX_VIS_ROWS; r++) {
        size_t pos = 0;
        int last = -1;
        for (int c = 0; c < s_vis_cols && c < TERM_MAX_COLS; c++) {
            uint32_t cp = scr[r].cells[c].cp;
            if (cp != 0 && cp != ' ' && cp != VT_WIDE_CONT) last = c;
        }
        for (int c = 0; c <= last && pos + 5 < sizeof(line); c++) {
            uint32_t cp = scr[r].cells[c].cp;
            if (cp == VT_WIDE_CONT) continue;
            char u8[4];
            size_t ulen = encode_utf8(cp, u8);
            memcpy(line + pos, u8, ulen);
            pos += ulen;
        }
        line[pos] = '\0';
        printf("@ROW %02d %s\n", r + 1, line);
    }
}

void app_ssh_destroy(void)
{
    stop_session();
    int wait = 0;
    while (s_worker_cnt > 0 && wait++ < 12) {
        vTaskDelay(pdMS_TO_TICKS(30));
    }
    if (s_tmr) { lv_timer_delete(s_tmr); s_tmr = NULL; }
    ui_shell_clear_custom_input(s_tx_ta);
    ui_shell_clear_custom_input(s_term_pane);
    /* Free s_rx_buf under s_io_mtx after bumping s_session_gen so any lingering
     * superseded worker sees gen mismatch / NULL s_rx_buf safely with zero UAF. */
    if (s_io_mtx) {
        xSemaphoreTake(s_io_mtx, portMAX_DELAY);
        s_rx_len = 0;
        s_tx_len = 0;
        s_has_toast = false;
        memset(s_prompt_reply, 0, sizeof(s_prompt_reply));
        s_prompt_mode = SSH_PROMPT_NONE;
        free(s_rx_buf);
        s_rx_buf = NULL;
        xSemaphoreGive(s_io_mtx);
    } else {
        free(s_rx_buf);
        s_rx_buf = NULL;
    }
    free(s_scroll_buf); s_scroll_buf = NULL;
    free(s_main_scr);   s_main_scr   = NULL;
    free(s_alt_scr);    s_alt_scr    = NULL;
    memset(&s_rex_snap, 0, sizeof(s_rex_snap));
    s_rex_dirty = false;
    for (int i = 0; i < TERM_MAX_VIS_ROWS; i++) {
        s_row_span[i] = NULL;
        s_row_bg[i]   = NULL;
    }
    s_cursor_obj    = NULL;
    s_telnet_mode   = false;
    s_has_prof      = false;
    s_winch_pending = false;
    s_last_hdr_st   = -1;
    s_last_prompt   = (ssh_prompt_t)-1;
    memset(&s_active_prof, 0, sizeof(s_active_prof));
    s_term_pane = s_tx_bar = s_ps_lbl = s_tx_ta = NULL;
    ui_shell_set_top_title(NULL, NULL);
    ui_shell_set_status_right("");
}

void app_telnet_destroy(void)
{
    app_ssh_destroy();
}
