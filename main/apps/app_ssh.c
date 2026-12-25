#include "apps/app_ssh.h"
#include "ui/ui_shell.h"
#include "core/fonts.h"
#include "core/theme.h"
#include "core/sys_state.h"
#include "core/ssh_key.h"
#include "hal/hal_sdcard.h"
#include "hal/hal_input.h"
#include "hal/hal_audio.h"
#include "app_config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <sys/socket.h>
#include <netdb.h>
#include <unistd.h>
#include <fcntl.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "libssh2.h"

static const char *TAG = "app_ssh";

#define SSH_RX_RING_SZ    4096
#define SSH_TX_BUF_SZ     512
#define TERM_MAX_LINES    512   /* Power-of-2 scrollback ring in PSRAM */
#define TERM_LINE_COLS    192
#define TERM_MAX_VIS_ROWS 36
#define SSH_HIST_MAX      100
#define SSH_HIST_LEN      160
#define SSH_HIST_PATH     G3K_DIR_CONFIG "/ssh_history.txt"

typedef g3k_ssh_host_t ssh_profile_t;

typedef enum {
    SSH_PROMPT_NONE = 0,
    SSH_PROMPT_USER,
    SSH_PROMPT_PASS,
} ssh_prompt_t;

typedef struct {
    char     text[TERM_LINE_COLS];
    uint16_t len;
    uint32_t gen;
} term_line_t;

/* Fast fixed-row-pool terminal viewport (zero lv_textarea!) */
static lv_obj_t    *s_term_pane   = NULL;
static lv_obj_t    *s_row_lbl[TERM_MAX_VIS_ROWS];
static size_t       s_row_logical[TERM_MAX_VIS_ROWS];
static uint32_t     s_row_gen[TERM_MAX_VIS_ROWS];
static term_line_t *s_lines       = NULL;
static size_t       s_total_lines = 1;
static uint16_t     s_cur_col     = 0;
static size_t       s_view_top    = 0;
static bool         s_follow_tail = true;
static uint32_t     s_gen_seq     = 1;
static int32_t      s_row_h       = 22;
static int32_t      s_vis_rows    = 24;
static uint16_t     s_vis_cols    = 100;
static int32_t      s_drag_y      = 0;
static bool         s_dragging    = false;

/* ANSI stream parser state */
static int s_rx_esc_state = 0; /* 0=normal, 1=got ESC, 2=CSI, 3=OSC, 4=OSC-ESC, 5=charset */
static int s_csi_param    = 0;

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

/* SSH session state */
static bool                  s_live_mode    = true;
static uint8_t               s_term_idx     = 1;
static volatile bool         s_running      = false;
static volatile bool         s_connected    = false;
static volatile bool         s_worker_alive = false;
static volatile int          s_active_sock  = -1;
static volatile ssh_prompt_t s_prompt_mode  = SSH_PROMPT_NONE;
static ssh_prompt_t          s_last_prompt  = (ssh_prompt_t)-1;
static bool                  s_last_live    = true;
static bool                  s_ssh2_inited  = false;
static int                   s_next_host    = -1;
static bool                  s_has_prof     = false;
static int                   s_last_hdr_st  = -1;

static SemaphoreHandle_t s_io_mtx     = NULL;
static SemaphoreHandle_t s_prompt_sem = NULL;
static char              s_prompt_reply[96];
static bool              s_prompt_submitted = false;
static bool              s_prompt_aborted   = false;

static uint8_t       s_rx_buf[SSH_RX_RING_SZ];
static size_t        s_rx_len = 0;
static uint8_t       s_tx_buf[SSH_TX_BUF_SZ];
static size_t        s_tx_len = 0;
static ssh_profile_t s_active_prof;

/* Keyboard-interactive auth password carrier (used strictly on ssh_worker_task) */
static const char *s_kbdint_pass = NULL;

void app_ssh_set_next_launch(int host_idx)
{
    s_next_host = host_idx;
}

static void save_ssh_prefs(void)
{
    g3k_state_lock();
    g3k_state_get()->settings.ssh_live = s_live_mode;
    g3k_state_unlock();
    g3k_state_save_settings();
}

/* ==================== FAST FIXED-ROW-POOL TERMINAL ==================== */
static inline term_line_t *line_at(size_t logical)
{
    return &s_lines[logical & (TERM_MAX_LINES - 1)];
}

static size_t oldest_line(void)
{
    return (s_total_lines > TERM_MAX_LINES) ? (s_total_lines - TERM_MAX_LINES) : 0;
}

static void term_invalidate_rows(void)
{
    for (int i = 0; i < TERM_MAX_VIS_ROWS; i++) {
        s_row_logical[i] = (size_t)-1;
        s_row_gen[i] = 0;
    }
}

static void term_clear_all(void)
{
    if (!s_lines) return;
    memset(s_lines, 0, TERM_MAX_LINES * sizeof(term_line_t));
    s_total_lines = 1;
    s_cur_col     = 0;
    s_view_top    = 0;
    s_follow_tail = true;
    s_lines[0].gen = ++s_gen_seq;
    term_invalidate_rows();
}

static void term_advance_line(void)
{
    size_t nl = s_total_lines++;
    term_line_t *ln = line_at(nl);
    ln->text[0] = '\0';
    ln->len     = 0;
    ln->gen     = ++s_gen_seq;
    s_cur_col   = 0;
}

static void term_put_byte(uint8_t b)
{
    if (!s_lines) return;
    if (b == '\r') {
        s_cur_col = 0;
        return;
    }
    if (b == '\n') {
        term_advance_line();
        return;
    }
    if (b == '\t') {
        uint16_t spaces = (uint16_t)(8 - (s_cur_col & 7));
        for (uint16_t i = 0; i < spaces; i++) term_put_byte(' ');
        return;
    }
    if (b == 0x08 || b == 0x7F) {
        term_line_t *ln = line_at(s_total_lines - 1);
        if (s_cur_col > 0) {
            s_cur_col--;
            /* Step back over UTF-8 continuation bytes */
            while (s_cur_col > 0 && ((uint8_t)ln->text[s_cur_col] & 0xC0) == 0x80) {
                s_cur_col--;
            }
            if (s_cur_col < ln->len) {
                ln->text[s_cur_col] = '\0';
                ln->len = s_cur_col;
                ln->gen = ++s_gen_seq;
            }
        }
        return;
    }
    /* Allow printable ASCII (0x20..0x7E) and UTF-8 multibyte bytes (>= 0x80) */
    if (b < 0x20) return;

    uint16_t max_c = s_vis_cols;
    if (max_c >= TERM_LINE_COLS) max_c = TERM_LINE_COLS - 1;
    if (s_cur_col >= max_c && (b < 0x80 || (b & 0xC0) == 0xC0)) {
        term_advance_line();
    }

    term_line_t *ln = line_at(s_total_lines - 1);
    while (ln->len < s_cur_col && ln->len + 1 < TERM_LINE_COLS) {
        ln->text[ln->len++] = ' ';
    }
    if (s_cur_col + 1 < TERM_LINE_COLS) {
        ln->text[s_cur_col++] = (char)b;
        if (s_cur_col > ln->len) {
            ln->len = s_cur_col;
            ln->text[ln->len] = '\0';
        }
        ln->gen = ++s_gen_seq;
    }
}

static void term_clamp_view(void)
{
    size_t old = oldest_line();
    size_t vis = (size_t)(s_vis_rows > 0 ? s_vis_rows : 1);
    size_t max_top = (s_total_lines > vis) ? (s_total_lines - vis) : old;
    if (max_top < old) max_top = old;

    if (s_follow_tail) {
        s_view_top = max_top;
    } else {
        if (s_view_top < old) s_view_top = old;
        if (s_view_top >= max_top) {
            s_view_top = max_top;
            s_follow_tail = true;
        }
    }
}

static void term_render(void)
{
    if (!s_lines || !s_term_pane) return;
    term_clamp_view();

    for (int i = 0; i < s_vis_rows && i < TERM_MAX_VIS_ROWS; i++) {
        lv_obj_t *lbl = s_row_lbl[i];
        if (!lbl) continue;
        size_t logical = s_view_top + (size_t)i;
        if (logical < s_total_lines) {
            term_line_t *ln = line_at(logical);
            if (s_row_logical[i] != logical || s_row_gen[i] != ln->gen) {
                lv_label_set_text(lbl, ln->text);
                s_row_logical[i] = logical;
                s_row_gen[i]     = ln->gen;
            }
        } else {
            if (s_row_logical[i] != (size_t)-2) {
                lv_label_set_text(lbl, "");
                s_row_logical[i] = (size_t)-2;
                s_row_gen[i]     = 0;
            }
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
    s_vis_rows = rows;

    for (int i = 0; i < TERM_MAX_VIS_ROWS; i++) {
        if (!s_row_lbl[i]) continue;
        if (i < s_vis_rows) lv_obj_remove_flag(s_row_lbl[i], LV_OBJ_FLAG_HIDDEN);
        else                lv_obj_add_flag(s_row_lbl[i], LV_OBJ_FLAG_HIDDEN);
    }
    term_invalidate_rows();
    term_render();
}

static void term_scroll_by(int32_t delta_lines)
{
    if (!s_lines) return;
    size_t old = oldest_line();
    size_t vis = (size_t)(s_vis_rows > 0 ? s_vis_rows : 1);
    size_t max_top = (s_total_lines > vis) ? (s_total_lines - vis) : old;
    if (max_top < old) max_top = old;

    int64_t nt = (int64_t)s_view_top + (int64_t)delta_lines;
    if (nt < (int64_t)old) nt = (int64_t)old;
    if (nt >= (int64_t)max_top) {
        s_view_top = max_top;
        s_follow_tail = true;
    } else {
        s_view_top = (size_t)nt;
        s_follow_tail = false;
    }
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

static void term_feed_bytes(const uint8_t *buf, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        uint8_t c = buf[i];
        if (s_rx_esc_state == 1) {
            if (c == '[') { s_rx_esc_state = 2; s_csi_param = 0; continue; }
            if (c == ']') { s_rx_esc_state = 3; continue; }
            if (c == '(' || c == ')') { s_rx_esc_state = 5; continue; }
            s_rx_esc_state = 0;
            continue;
        }
        if (s_rx_esc_state == 2) {
            if (c >= '0' && c <= '9') {
                s_csi_param = s_csi_param * 10 + (c - '0');
                continue;
            }
            if (c >= 0x40 && c <= 0x7E) {
                if (c == 'J' && (s_csi_param == 2 || s_csi_param == 3)) {
                    term_clear_all(); /* ESC[2J clear screen */
                } else if (c == 'K') {
                    term_line_t *ln = line_at(s_total_lines - 1);
                    if (s_csi_param == 2) {
                        ln->text[0] = '\0';
                        ln->len = 0;
                        s_cur_col = 0;
                        ln->gen = ++s_gen_seq;
                    } else if (s_cur_col < ln->len) {
                        ln->text[s_cur_col] = '\0';
                        ln->len = s_cur_col;
                        ln->gen = ++s_gen_seq;
                    }
                } else if (c == 'D') {
                    int step = s_csi_param > 0 ? s_csi_param : 1;
                    s_cur_col = (s_cur_col > (uint16_t)step) ? (uint16_t)(s_cur_col - step) : 0;
                } else if (c == 'C') {
                    int step = s_csi_param > 0 ? s_csi_param : 1;
                    uint16_t nc = (uint16_t)(s_cur_col + step);
                    if (nc < TERM_LINE_COLS - 1) s_cur_col = nc;
                } else if (c == 'G') {
                    s_cur_col = (s_csi_param > 1 && s_csi_param < TERM_LINE_COLS)
                                ? (uint16_t)(s_csi_param - 1) : 0;
                }
                s_rx_esc_state = 0;
            }
            continue;
        }
        if (s_rx_esc_state == 3) {
            if (c == 0x07) { s_rx_esc_state = 0; }
            else if (c == 0x1B) { s_rx_esc_state = 4; }
            continue;
        }
        if (s_rx_esc_state == 4) {
            s_rx_esc_state = 0; /* BEL/ST end of OSC */
            continue;
        }
        if (s_rx_esc_state == 5) {
            s_rx_esc_state = 0; /* Consume charset designator e.g. ESC(B */
            continue;
        }
        if (c == 0x1B) { s_rx_esc_state = 1; continue; }
        term_put_byte(c);
    }
}

/* ==================== RX / TX RING & PROMPT SYNC ==================== */
static void ssh_rx_append(const void *s, size_t n)
{
    if (!s_io_mtx || !s || n == 0) return;
    if (xSemaphoreTake(s_io_mtx, pdMS_TO_TICKS(20)) == pdTRUE) {
        size_t avail = SSH_RX_RING_SZ - s_rx_len;
        if (n > avail) n = avail;
        if (n > 0) {
            memcpy(s_rx_buf + s_rx_len, s, n);
            s_rx_len += n;
        }
        xSemaphoreGive(s_io_mtx);
    }
}

static void ssh_rx_str(const char *s)
{
    if (s && s[0]) ssh_rx_append(s, strlen(s));
}

static bool ssh_tx_queue(const void *s, size_t n)
{
    if (!s_io_mtx || !s || n == 0 || !s_connected) return false;
    bool ok = false;
    if (xSemaphoreTake(s_io_mtx, pdMS_TO_TICKS(20)) == pdTRUE) {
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

static bool wait_for_prompt(ssh_prompt_t mode, char *out, size_t out_sz)
{
    if (out && out_sz) out[0] = '\0';
    if (!s_io_mtx || !s_prompt_sem) return false;

    if (xSemaphoreTake(s_io_mtx, pdMS_TO_TICKS(50)) == pdTRUE) {
        s_prompt_submitted = false;
        s_prompt_aborted   = false;
        s_prompt_reply[0]  = '\0';
        s_prompt_mode      = mode;
        xSemaphoreGive(s_io_mtx);
    }
    while (xSemaphoreTake(s_prompt_sem, 0) == pdTRUE) {}

    bool ok = false;
    while (s_running) {
        if (xSemaphoreTake(s_prompt_sem, pdMS_TO_TICKS(100)) == pdTRUE) {
            if (xSemaphoreTake(s_io_mtx, pdMS_TO_TICKS(50)) == pdTRUE) {
                if (s_prompt_submitted && !s_prompt_aborted) {
                    if (out && out_sz > 0) snprintf(out, out_sz, "%s", s_prompt_reply);
                    ok = true;
                }
                memset(s_prompt_reply, 0, sizeof(s_prompt_reply));
                s_prompt_submitted = false;
                s_prompt_mode      = SSH_PROMPT_NONE;
                xSemaphoreGive(s_io_mtx);
            }
            return ok;
        }
    }

    if (xSemaphoreTake(s_io_mtx, pdMS_TO_TICKS(50)) == pdTRUE) {
        memset(s_prompt_reply, 0, sizeof(s_prompt_reply));
        s_prompt_submitted = false;
        s_prompt_mode      = SSH_PROMPT_NONE;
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
    (void)prompts; (void)abstract;
    if (num_prompts > 0 && s_kbdint_pass) {
        for (int i = 0; i < num_prompts; i++) {
            responses[i].text = strdup(s_kbdint_pass);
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
    s_kbdint_pass = pass;
    int rc = libssh2_userauth_keyboard_interactive(session, user, kbdint_auth_cb);
    s_kbdint_pass = NULL;
    return rc == 0;
}

/* ==================== TX COMMAND HISTORY (OH-MY-ZSH PREFIX MATCH) ==================== */
static void hist_ensure_loaded(void)
{
    if (!s_hist) {
        s_hist = heap_caps_calloc(SSH_HIST_MAX, SSH_HIST_LEN, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_hist) s_hist = calloc(SSH_HIST_MAX, SSH_HIST_LEN);
    }
    if (!s_hist || s_hist_loaded) return;
    s_hist_loaded = true;
    s_hist_cnt = 0;

    if (!hal_sdcard_is_mounted()) return;
    FILE *f = fopen(SSH_HIST_PATH, "rb");
    if (!f) return;
    char line[SSH_HIST_LEN];
    while (s_hist_cnt < SSH_HIST_MAX && fgets(line, sizeof(line), f)) {
        size_t n = strlen(line);
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = '\0';
        if (n > 0) snprintf(s_hist[s_hist_cnt++], SSH_HIST_LEN, "%s", line);
    }
    fclose(f);
}

static void hist_save_sd(void)
{
    if (!s_hist || !hal_sdcard_is_mounted()) return;
    hal_sdcard_ensure_default_dirs();
    FILE *f = fopen(SSH_HIST_PATH, "wb");
    if (!f) return;
    for (size_t i = 0; i < s_hist_cnt; i++) {
        fprintf(f, "%s\n", s_hist[i]);
    }
    fflush(f);
    fsync(fileno(f));
    fclose(f);
}

static void hist_push(const char *cmd)
{
    if (!cmd || !cmd[0]) return;
    hist_ensure_loaded();
    if (!s_hist) return;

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

/* ==================== SSH WORKER TASK ==================== */
static void ssh_worker_task(void *arg)
{
    (void)arg;
    s_worker_alive = true;
    int sock = -1;
    LIBSSH2_SESSION *session = NULL;
    LIBSSH2_CHANNEL *channel = NULL;

    char user[64] = {0};
    char pass[96] = {0};
    snprintf(user, sizeof(user), "%s", s_active_prof.user);

    /* PuTTY-style interactive username prompt when no username is saved */
    while (s_running && !user[0]) {
        ssh_rx_str("login as: ");
        if (!wait_for_prompt(SSH_PROMPT_USER, user, sizeof(user))) {
            goto cleanup;
        }
        char *p = user;
        while (*p && isspace((unsigned char)*p)) p++;
        if (p != user) memmove(user, p, strlen(p) + 1);
        size_t ul = strlen(user);
        while (ul > 0 && isspace((unsigned char)user[ul - 1])) user[--ul] = '\0';
    }
    if (!s_running) goto cleanup;

    char banner[160];
    int bn = snprintf(banner, sizeof(banner), "Connecting to %.31s@%.63s:%u...\r\n",
                      user, s_active_prof.host,
                      (unsigned)(s_active_prof.port ? s_active_prof.port : 22));
    if (bn > 0) ssh_rx_append(banner, (size_t)bn);

    g3k_state_lock();
    uint8_t  term_idx  = g3k_state_get()->settings.ssh_term_type;
    uint16_t keepalive = g3k_state_get()->settings.ssh_keepalive;
    uint16_t timeout_s = g3k_state_get()->settings.ssh_timeout;
    g3k_state_unlock();
    if (timeout_s < 3) timeout_s = 10;

    struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM };
    struct addrinfo *res = NULL;
    char port_s[16];
    snprintf(port_s, sizeof(port_s), "%u", (unsigned)(s_active_prof.port ? s_active_prof.port : 22));

    if (getaddrinfo(s_active_prof.host, port_s, &hints, &res) != 0 || !res) {
        ssh_rx_str("DNS lookup failed\r\n");
        goto cleanup;
    }
    sock = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    s_active_sock = sock;
    if (sock >= 0) {
        struct timeval tv = { .tv_sec = timeout_s, .tv_usec = 0 };
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    }
    if (sock < 0 || connect(sock, res->ai_addr, res->ai_addrlen) != 0) {
        freeaddrinfo(res);
        ssh_rx_str("TCP connect failed\r\n");
        goto cleanup;
    }
    freeaddrinfo(res);

    if (!s_ssh2_inited) {
        libssh2_init(0);
        s_ssh2_inited = true;
    }
    session = libssh2_session_init();
    if (!session) { ssh_rx_str("Session init failed\r\n"); goto cleanup; }

    libssh2_session_set_timeout(session, (long)timeout_s * 1000L);
    libssh2_session_set_blocking(session, 1);
    if (libssh2_session_handshake(session, sock) != 0) {
        ssh_rx_str("SSH handshake failed\r\n");
        goto cleanup;
    }

    char priv_path[96] = {0}, pub_path[96] = {0};
    bool has_key = g3k_ssh_key_find_pair(priv_path, sizeof(priv_path), pub_path, sizeof(pub_path));
    bool authed = false;

    /* 1. Try saved password if provided */
    if (s_active_prof.pass[0] != '\0') {
        if (try_password_auth(session, user, s_active_prof.pass)) {
            authed = true;
            ESP_LOGI(TAG, "SSH auth OK (saved password)");
        }
    }

    /* 2. Try SD card SSH key */
    if (!authed && has_key) {
        int pk_rc = libssh2_userauth_publickey_fromfile(
                session, user, pub_path[0] ? pub_path : NULL, priv_path, NULL);
        if (pk_rc == 0) {
            authed = true;
            ssh_rx_str("Authenticating with public key\r\n");
            ESP_LOGI(TAG, "SSH auth OK (publickey: %s)", priv_path);
        } else {
            char *emsg = NULL;
            int ecode = libssh2_session_last_error(session, &emsg, NULL, 0);
            ESP_LOGW(TAG, "SSH publickey failed rc=%d err=%d (%s) priv='%s' pub='%s'",
                     pk_rc, ecode, emsg ? emsg : "", priv_path, pub_path);
        }
    }

    /* 3. PuTTY-style interactive password prompt (up to 3 attempts) */
    for (int attempt = 0; !authed && s_running && attempt < 3; attempt++) {
        int err = libssh2_session_last_errno(session);
        if (err == LIBSSH2_ERROR_SOCKET_SEND || err == LIBSSH2_ERROR_SOCKET_RECV ||
            err == LIBSSH2_ERROR_SOCKET_DISCONNECT) {
            break;
        }
        char pmsg[140];
        snprintf(pmsg, sizeof(pmsg), "%.31s@%.63s's password: ", user, s_active_prof.host);
        ssh_rx_str(pmsg);

        if (!wait_for_prompt(SSH_PROMPT_PASS, pass, sizeof(pass))) {
            goto cleanup;
        }
        if (try_password_auth(session, user, pass)) {
            authed = true;
            ESP_LOGI(TAG, "SSH auth OK (interactive password)");
        } else {
            ssh_rx_str("Access denied\r\n");
        }
        memset(pass, 0, sizeof(pass));
    }

    if (!authed) {
        ssh_rx_str("Authentication failed\r\n");
        goto cleanup;
    }

    channel = libssh2_channel_open_session(session);
    if (!channel) { ssh_rx_str("Channel open failed\r\n"); goto cleanup; }

    static const char *const k_terms[3] = { "dumb", "vt100", "xterm" };
    const char *term_s = k_terms[term_idx < 3 ? term_idx : 1];
    int pty_cols = s_vis_cols > 20 ? (int)s_vis_cols : 80;
    int pty_rows = s_vis_rows > 4  ? (int)s_vis_rows : 24;
    libssh2_channel_request_pty_ex(channel, term_s, (unsigned int)strlen(term_s),
                                   NULL, 0, pty_cols, pty_rows, 0, 0);
    if (libssh2_channel_shell(channel) != 0) {
        ssh_rx_str("Shell request failed\r\n");
        goto cleanup;
    }

    if (keepalive > 0) {
        libssh2_keepalive_config(session, 1, keepalive);
    }
    libssh2_session_set_blocking(session, 0);
    s_connected = true;

    uint8_t raw[512];
    TickType_t last_ka = xTaskGetTickCount();
    while (s_running) {
        ssize_t n = libssh2_channel_read(channel, (char *)raw, sizeof(raw));
        if (n > 0) {
            ssh_rx_append(raw, (size_t)n);
        } else if (n < 0 && n != LIBSSH2_ERROR_EAGAIN) {
            break;
        }
        n = libssh2_channel_read_stderr(channel, (char *)raw, sizeof(raw));
        if (n > 0) {
            ssh_rx_append(raw, (size_t)n);
        }

        uint8_t tx_local[SSH_TX_BUF_SZ];
        size_t tx_n = 0;
        if (xSemaphoreTake(s_io_mtx, 0) == pdTRUE) {
            if (s_tx_len > 0) { tx_n = s_tx_len; memcpy(tx_local, s_tx_buf, tx_n); s_tx_len = 0; }
            xSemaphoreGive(s_io_mtx);
        }
        if (tx_n > 0) {
            size_t sent = 0;
            while (sent < tx_n && s_running) {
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
        if (libssh2_channel_eof(channel)) break;
        vTaskDelay(pdMS_TO_TICKS(10));
    }

cleanup:
    memset(pass, 0, sizeof(pass));
    s_connected   = false;
    s_running     = false;
    s_prompt_mode = SSH_PROMPT_NONE;
    if (channel) { libssh2_channel_close(channel); libssh2_channel_free(channel); }
    if (session) { libssh2_session_disconnect(session, "bye"); libssh2_session_free(session); }
    if (sock >= 0) {
        s_active_sock = -1;
        close(sock);
    }
    ssh_rx_str("\r\n[Disconnected - press Enter to reconnect]\r\n");
    ESP_LOGI(TAG, "SSH worker exited");
    s_worker_alive = false;
    vTaskDelete(NULL);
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
    char sub[96];
    if (s_has_prof) {
        snprintf(sub, sizeof(sub), "%.48s  %s", nm, st_s);
    } else {
        snprintf(sub, sizeof(sub), "NO HOST");
    }
    ui_shell_set_top_title("SSH", sub);

    static const char *const k_terms[3] = { "DUMB", "VT100", "XTERM" };
    char right[80];
    if (s_has_prof) {
        snprintf(right, sizeof(right), "%.30s:%u  %s  %s",
                 s_active_prof.host,
                 (unsigned)(s_active_prof.port ? s_active_prof.port : 22),
                 s_live_mode ? "LIVE" : "LINE",
                 k_terms[s_term_idx < 3 ? s_term_idx : 1]);
    } else {
        snprintf(right, sizeof(right), "SSH2  %s", s_live_mode ? "LIVE" : "LINE");
    }
    ui_shell_set_status_right(right);
}

static void start_session(void)
{
    if (s_running || s_worker_alive || !s_has_prof || !s_active_prof.host[0]) return;
    s_rx_len = 0;
    s_tx_len = 0;
    s_rx_esc_state = 0;
    s_csi_param    = 0;
    s_running      = true;
    s_last_hdr_st  = -1;
    s_last_prompt  = (ssh_prompt_t)-1;
    update_chrome(true);

    if (xTaskCreate(ssh_worker_task, "g3k_ssh", 16384, NULL, 5, NULL) != pdTRUE) {
        s_running = false;
        ui_shell_toast("Task error");
        update_chrome(true);
    }
}

static void stop_session(void)
{
    s_running = false;
    if (s_io_mtx && xSemaphoreTake(s_io_mtx, pdMS_TO_TICKS(20)) == pdTRUE) {
        s_prompt_aborted = true;
        xSemaphoreGive(s_io_mtx);
    }
    if (s_prompt_sem) xSemaphoreGive(s_prompt_sem);
    int sock = s_active_sock;
    if (sock >= 0) shutdown(sock, SHUT_RDWR);
    s_last_hdr_st = -1;
    update_chrome(true);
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

    if (!s_running && !s_worker_alive && s_has_prof) {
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
        s_follow_tail = true;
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
    s_follow_tail = true;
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

    if (alt || gui) return false;

    /* Ctrl+A .. Ctrl+Z -> 0x01 .. 0x1A */
    if (ctrl && lv_key >= 0x01 && lv_key <= 0x1A) {
        uint8_t b = (uint8_t)lv_key;
        send_live_bytes(&b, 1);
        return true;
    }

    if (lv_key == LV_KEY_ENTER) {
        if (!s_running && !s_worker_alive && s_has_prof) {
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
    if (lv_key == LV_KEY_NEXT || lv_key == LV_KEY_PREV) {
        uint8_t b = 0x09;
        send_live_bytes(&b, 1);
        return true;
    }
    if (lv_key == LV_KEY_ESC) {
        uint8_t b = 0x1B;
        send_live_bytes(&b, 1);
        return true;
    }

    /* Shift + PgUp/PgDn scrolls local scrollback; plain arrows/PgUp/PgDn send VT100 sequences */
    if (shift && (hid == 0x4B || lv_key == HAL_KEY_PGUP)) { term_scroll_by(-(s_vis_rows - 2)); return true; }
    if (shift && (hid == 0x4E || lv_key == HAL_KEY_PGDN)) { term_scroll_by(+(s_vis_rows - 2)); return true; }

    const char *seq = NULL;
    if (hid == 0x4B || lv_key == HAL_KEY_PGUP)      seq = "\x1b[5~";
    else if (hid == 0x4E || lv_key == HAL_KEY_PGDN) seq = "\x1b[6~";
    else switch (lv_key) {
    case LV_KEY_UP:    seq = "\x1b[A";  break;
    case LV_KEY_DOWN:  seq = "\x1b[B";  break;
    case LV_KEY_RIGHT: seq = "\x1b[C";  break;
    case LV_KEY_LEFT:  seq = "\x1b[D";  break;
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
            const g3k_hint_t hints[] = {
                { "Alt+Z", "Menu" },
                { "Alt+Q", "Exit" },
            };
            ui_shell_set_hints(hints, sizeof(hints) / sizeof(hints[0]));
        } else if (pm != SSH_PROMPT_NONE) {
            const g3k_hint_t hints[] = {
                { "Enter", "Submit" },
                { "Esc",   "Cancel" },
                { "Alt+Q", "Exit" },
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

static void open_ssh_ctx(void)
{
    const g3k_ctx_item_t items[] = {
        { s_running ? "Disconnect" : "Reconnect", "",                              ctx_toggle_conn, NULL, NULL },
        { "Send Mode",    s_live_mode ? "Live" : "Line",                           ctx_live,        NULL, adj_live },
        { "Send Ctrl+C",  "^C",                                                    ctx_ctrlc,       NULL, NULL },
        { "Clear Screen", "",                                                      ctx_clear,       NULL, NULL },
    };
    ui_shell_open_ctx("SECURE SHELL", items, sizeof(items) / sizeof(items[0]));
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
    update_chrome(false);
    sync_input_mode_ui(false);
    if (!s_io_mtx || !s_lines) return;

    uint8_t local[1024];
    size_t n = 0;
    if (xSemaphoreTake(s_io_mtx, 0) == pdTRUE) {
        if (s_rx_len > 0) {
            n = s_rx_len > sizeof(local) ? sizeof(local) : s_rx_len;
            memcpy(local, s_rx_buf, n);
            if (n < s_rx_len) memmove(s_rx_buf, s_rx_buf + n, s_rx_len - n);
            s_rx_len -= n;
        }
        xSemaphoreGive(s_io_mtx);
    }
    if (n > 0) {
        term_feed_bytes(local, n);
        term_render();
    }
}

void app_ssh_create(lv_obj_t *parent)
{
    const g3k_fonts_t *f = g3k_fonts_get();
    if (!s_io_mtx)     s_io_mtx     = xSemaphoreCreateMutex();
    if (!s_prompt_sem) s_prompt_sem = xSemaphoreCreateBinary();
    s_rx_len       = 0;
    s_tx_len       = 0;
    s_rx_esc_state = 0;
    s_csi_param    = 0;
    s_has_prof     = false;
    s_last_hdr_st  = -1;
    s_prompt_mode  = SSH_PROMPT_NONE;
    s_last_prompt  = (ssh_prompt_t)-1;
    memset(&s_active_prof, 0, sizeof(s_active_prof));

    if (!s_lines) {
        s_lines = heap_caps_calloc(TERM_MAX_LINES, sizeof(term_line_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_lines) s_lines = calloc(TERM_MAX_LINES, sizeof(term_line_t));
    }
    hist_ensure_loaded();
    s_hist_browsing = false;

    int launch_host = s_next_host;
    s_next_host = -1;

    g3k_state_lock();
    g3k_state_t *st = g3k_state_get();
    if (launch_host >= 0 && (size_t)launch_host < st->ssh_host_count) {
        s_active_prof = st->ssh_hosts[launch_host];
        s_has_prof = true;
    } else if (st->ssh_host_count > 0) {
        s_active_prof = st->ssh_hosts[0];
        s_has_prof = true;
    }
    s_live_mode = st->settings.ssh_live;
    s_term_idx  = st->settings.ssh_term_type < 3 ? st->settings.ssh_term_type : 1;
    g3k_state_unlock();

    /* Compute terminal metrics from monospace font */
    int32_t lh = lv_font_get_line_height(f->mono_sm);
    s_row_h = (lh > 0 ? lh : 18) + 4;
    int32_t gw = lv_font_get_glyph_width(f->mono_sm, 'M', 0);
    if (gw < 7) gw = 10;
    int32_t cols = (G3K_SCREEN_W - 28) / gw;
    if (cols < 40) cols = 40;
    if (cols >= TERM_LINE_COLS) cols = TERM_LINE_COLS - 1;
    s_vis_cols = (uint16_t)cols;

    term_clear_all();

    lv_obj_t *root = g3k_ui_pane(parent, G3K_COL_BG);
    lv_obj_set_size(root, LV_PCT(100), LV_PCT(100));
    lv_obj_remove_flag(root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(root, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(root, 0, 0);

    /* Zero-textarea fixed-row-pool terminal canvas */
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

    for (int i = 0; i < TERM_MAX_VIS_ROWS; i++) {
        lv_obj_t *rl = lv_label_create(s_term_pane);
        lv_label_set_text(rl, "");
        lv_label_set_long_mode(rl, LV_LABEL_LONG_CLIP);
        lv_obj_set_size(rl, G3K_SCREEN_W - 28, s_row_h);
        lv_obj_set_pos(rl, 14, 8 + i * s_row_h);
        lv_obj_set_style_text_font(rl, f->mono_sm, 0);
        lv_obj_set_style_text_color(rl, G3K_COL_TERM_FG, 0);
        lv_obj_remove_flag(rl, LV_OBJ_FLAG_CLICKABLE);
        s_row_lbl[i] = rl;
    }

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
    s_tmr = lv_timer_create(ssh_poll_cb, 30, NULL);
}

void app_ssh_destroy(void)
{
    stop_session();
    int wait = 0;
    while (s_worker_alive && wait++ < 40) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    if (s_tmr) { lv_timer_delete(s_tmr); s_tmr = NULL; }
    ui_shell_clear_custom_input(s_tx_ta);
    ui_shell_clear_custom_input(s_term_pane);
    if (s_io_mtx && xSemaphoreTake(s_io_mtx, pdMS_TO_TICKS(50)) == pdTRUE) {
        s_rx_len = 0;
        s_tx_len = 0;
        memset(s_prompt_reply, 0, sizeof(s_prompt_reply));
        s_prompt_mode = SSH_PROMPT_NONE;
        xSemaphoreGive(s_io_mtx);
    }
    free(s_lines);
    s_lines = NULL;
    for (int i = 0; i < TERM_MAX_VIS_ROWS; i++) s_row_lbl[i] = NULL;
    s_has_prof    = false;
    s_last_hdr_st = -1;
    s_last_prompt = (ssh_prompt_t)-1;
    memset(&s_active_prof, 0, sizeof(s_active_prof));
    s_term_pane = s_tx_bar = s_ps_lbl = s_tx_ta = NULL;
    ui_shell_set_top_title(NULL, NULL);
}
