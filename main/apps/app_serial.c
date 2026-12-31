#include "apps/app_serial.h"
#include "ui/ui_shell.h"
#include "core/fonts.h"
#include "core/theme.h"
#include "core/sys_state.h"
#include "core/nextcloud.h"
#include "hal/hal_usb.h"
#include "hal/hal_bt.h"
#include "hal/hal_sdcard.h"
#include "hal/hal_input.h"
#include "hal/hal_audio.h"
#include "app_config.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include <time.h>
#include <sys/time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_log.h"

static const char *TAG = "app_serial";

#define SER_RX_RING_SZ    4096
#define TERM_MAX_LINES    512   /* Power-of-2 scrollback ring in PSRAM */
#define TERM_LINE_COLS    160
#define TERM_MAX_VIS_ROWS 36
#define SER_HIST_MAX      100
#define SER_HIST_LEN      160
#define SER_HIST_PATH     G3K_DIR_CONFIG "/serial_history.txt"

#define BLE_UUID_FFE1   "0000ffe1-0000-1000-8000-00805f9b34fb"
#define BLE_UUID_FFF6   "0000fff6-0000-1000-8000-00805f9b34fb"
#define BLE_UUID_NUS_RX "6e400003-b5a3-f393-e0a9-e50e24dcca9e" /* Notify from peripheral (-r) */
#define BLE_UUID_NUS_TX "6e400002-b5a3-f393-e0a9-e50e24dcca9e" /* Write to peripheral (-w) */

typedef enum {
    SER_TRANS_USB = 0,
    SER_TRANS_BLE = 1,
} ser_transport_t;

typedef struct {
    char     text[TERM_LINE_COLS];
    uint16_t len;
    uint32_t gen;
} term_line_t;

static ser_transport_t s_trans      = SER_TRANS_USB;
static int             s_next_trans = -1;

void app_serial_set_next_transport(bool use_ble)
{
    s_next_trans = use_ble ? SER_TRANS_BLE : SER_TRANS_USB;
}

static bool   s_hex_mode       = false;
static bool   s_live_mode      = true;  /* true=minicom real-time, false=line compose */
static bool   s_local_echo     = false;
static bool   s_connected        = false;
static bool   s_ble_connecting   = false;
static bool   s_user_disconnected = false;
static int64_t s_next_reconn_us  = 0;
static int    s_last_peer_bat    = -1;
static size_t s_baud_idx         = 4; /* 115200 */
static size_t s_baud_applied_idx = 4;
static int    s_eol_idx          = 1; /* 0=CR, 1=CRLF, 2=LF, 3=None */
static int    s_rx_esc_state   = 0; /* 0=normal, 1=got ESC, 2=in CSI */
static int    s_csi_param      = 0;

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

/* Optional Line-compose TX strip + Oh-My-Zsh prefix-matched history */
static lv_obj_t   *s_tx_bar = NULL;
static lv_obj_t   *s_tx_ta  = NULL;
static lv_timer_t *s_rx_tmr = NULL;

static char  (*s_hist)[SER_HIST_LEN] = NULL;
static size_t  s_hist_cnt            = 0;
static bool    s_hist_loaded         = false;
static bool    s_hist_browsing       = false;
static int     s_hist_pos            = 0;
static char    s_hist_prefix[SER_HIST_LEN];

/* Real-time SD card session log */
static FILE   *s_log_fp            = NULL;
static int64_t s_log_last_flush_us = 0;
static bool    s_log_dirty         = false;

/* Inline BLE device scan modal */
static lv_obj_t       *s_scan_scrim = NULL;
static lv_obj_t       *s_scan_list  = NULL;
static lv_obj_t       *s_scan_hdr_r = NULL;
static hal_bt_device_t s_scan_devs[HAL_BT_MAX_DEVICES];
static size_t          s_scan_cnt   = 0;
static int             s_scan_idx   = 0;
static uint32_t        s_scan_refresh_tick = 0;

static SemaphoreHandle_t s_rx_mtx = NULL;
static uint8_t s_rx_buf[SER_RX_RING_SZ];
static size_t  s_rx_len = 0;

static const uint32_t s_bauds[] = { 9600, 19200, 38400, 57600, 115200, 230400, 460800, 921600 };
static const char    *s_eols[]  = { "CR", "CRLF", "LF", "None" };
#define BAUD_COUNT (sizeof(s_bauds) / sizeof(s_bauds[0]))
#define EOL_COUNT  4

static size_t baud_to_idx(uint32_t baud)
{
    for (size_t i = 0; i < BAUD_COUNT; i++) {
        if (s_bauds[i] == baud) return i;
    }
    return 4;
}

static const char *eol_bytes(size_t *out_len)
{
    switch (s_eol_idx) {
    case 0: *out_len = 1; return "\r";
    case 1: *out_len = 2; return "\r\n";
    case 2: *out_len = 1; return "\n";
    default: *out_len = 0; return "";
    }
}

static int ble_profile_kind(const char *rx, const char *tx)
{
    if (!rx || !tx) return 0;
    if ((strcasecmp(rx, BLE_UUID_FFE1) == 0 || strcasecmp(rx, "ffe1") == 0) &&
        (strcasecmp(tx, BLE_UUID_FFE1) == 0 || strcasecmp(tx, "ffe1") == 0)) return 0;
    if ((strcasecmp(rx, BLE_UUID_FFF6) == 0 || strcasecmp(rx, "fff6") == 0) &&
        (strcasecmp(tx, BLE_UUID_FFF6) == 0 || strcasecmp(tx, "fff6") == 0)) return 1;
    if (strcasecmp(rx, BLE_UUID_NUS_RX) == 0 && strcasecmp(tx, BLE_UUID_NUS_TX) == 0) return 2;
    return 3;
}

static const char *ble_profile_label(void)
{
    g3k_state_lock();
    int k = ble_profile_kind(g3k_state_get()->settings.serial_ble_rx,
                             g3k_state_get()->settings.serial_ble_tx);
    g3k_state_unlock();
    if (k == 0) return "FFE1";
    if (k == 1) return "FFF6";
    if (k == 2) return "NUS";
    return "Custom";
}

static void save_serial_prefs(void)
{
    g3k_state_lock();
    g3k_state_get()->settings.serial_baud       = s_bauds[s_baud_idx];
    g3k_state_get()->settings.serial_eol        = (uint8_t)s_eol_idx;
    g3k_state_get()->settings.serial_hex        = s_hex_mode;
    g3k_state_get()->settings.serial_live       = s_live_mode;
    g3k_state_get()->settings.serial_local_echo = s_local_echo;
    g3k_state_unlock();
    g3k_state_save_settings();
}

/* ==================== REAL-TIME SD SESSION LOGGING ==================== */
static void fmt_timestamp_ms(char *out, size_t sz, bool filename_fmt)
{
    struct timeval tv = {0};
    gettimeofday(&tv, NULL);
    struct tm tm_now = {0};
    localtime_r(&tv.tv_sec, &tm_now);
    unsigned ms = (unsigned)(tv.tv_usec / 1000);
    unsigned yr = (unsigned)((tm_now.tm_year + 1900) % 10000);
    unsigned mo = (unsigned)(tm_now.tm_mon + 1);
    unsigned dy = (unsigned)tm_now.tm_mday;
    unsigned hh = (unsigned)tm_now.tm_hour;
    unsigned mm = (unsigned)tm_now.tm_min;
    unsigned ss = (unsigned)tm_now.tm_sec;
    if (filename_fmt) {
        snprintf(out, sz, "%04u%02u%02u_%02u%02u%02u_%03u", yr, mo, dy, hh, mm, ss, ms);
    } else {
        snprintf(out, sz, "%04u-%02u-%02u %02u:%02u:%02u.%03u", yr, mo, dy, hh, mm, ss, ms);
    }
}

static void log_session_end(void)
{
    if (!s_log_fp) return;
    char ts[32];
    fmt_timestamp_ms(ts, sizeof(ts), false);
    fprintf(s_log_fp, "\n=== SESSION END   %s ===\n", ts);
    fflush(s_log_fp);
    fsync(fileno(s_log_fp));
    fclose(s_log_fp);
    s_log_fp = NULL;
    s_log_dirty = false;
    g3k_nextcloud_notify_dirty();
    ESP_LOGI(TAG, "Closed serial session log at %s", ts);
}

static void log_session_start(void)
{
    log_session_end();
    if (!hal_sdcard_is_mounted()) return;
    mkdir(G3K_DIR_CONFIG, 0775);
    mkdir(G3K_DIR_LOGS, 0775);

    char fts[32], ts[32], path[180];
    fmt_timestamp_ms(fts, sizeof(fts), true);
    fmt_timestamp_ms(ts, sizeof(ts), false);

    int fd = -1;
    for (int seq = 0; seq < 100; seq++) {
        if (seq == 0) {
            snprintf(path, sizeof(path), "%s/serial_%s.log", G3K_DIR_LOGS, fts);
        } else {
            snprintf(path, sizeof(path), "%s/serial_%s_%d.log", G3K_DIR_LOGS, fts, seq);
        }
        fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0664);
        if (fd >= 0) break;
        if (errno != EEXIST) {
            ESP_LOGW(TAG, "Failed to open log '%s' (errno=%d)", path, errno);
            return;
        }
    }
    if (fd < 0) {
        ESP_LOGW(TAG, "Failed to reserve unique log path for '%s'", fts);
        return;
    }

    s_log_fp = fdopen(fd, "wb");
    if (!s_log_fp) {
        close(fd);
        unlink(path);
        ESP_LOGW(TAG, "Failed to fdopen log '%s'", path);
        return;
    }

    if (s_trans == SER_TRANS_USB) {
        fprintf(s_log_fp, "=== SESSION START %s (USB %lu 8N1) ===\n",
                ts, (unsigned long)s_bauds[s_baud_idx]);
    } else {
        char peer[48];
        g3k_state_lock();
        snprintf(peer, sizeof(peer), "%s",
                 g3k_state_get()->bt.peer_name[0] ? g3k_state_get()->bt.peer_name :
                 g3k_state_get()->settings.serial_ble_name);
        g3k_state_unlock();
        const char *act_u = hal_bt_serial_active_uuid();
        const char *ulbl  = (act_u && act_u[0]) ? act_u : ble_profile_label();
        fprintf(s_log_fp, "=== SESSION START %s (BLE %s / %s) ===\n",
                ts, peer[0] ? peer : "Unknown", ulbl);
    }
    fflush(s_log_fp);
    s_log_last_flush_us = esp_timer_get_time();
    s_log_dirty = false;
    ESP_LOGI(TAG, "Logging serial session to %s", path);
}

static void log_write_raw(const uint8_t *data, size_t len)
{
    if (!s_log_fp || !data || len == 0) return;
    fwrite(data, 1, len, s_log_fp);
    s_log_dirty = true;
    bool has_nl = (memchr(data, '\n', len) != NULL);
    int64_t now = esp_timer_get_time();
    if (has_nl || (now - s_log_last_flush_us) >= 500000) {
        fflush(s_log_fp);
        s_log_last_flush_us = now;
        s_log_dirty = false;
    }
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

static void term_put_char(char c)
{
    if (!s_lines) return;
    if (c == '\r') {
        s_cur_col = 0;
        return;
    }
    if (c == '\n') {
        term_advance_line();
        return;
    }
    if (c == '\t') {
        uint16_t spaces = (uint16_t)(8 - (s_cur_col & 7));
        for (uint16_t i = 0; i < spaces; i++) term_put_char(' ');
        return;
    }
    if (c == 0x08 || c == 0x7F) {
        term_line_t *ln = line_at(s_total_lines - 1);
        if (s_cur_col > 0) {
            s_cur_col--;
            if (s_cur_col < ln->len) {
                ln->text[s_cur_col] = '\0';
                ln->len = s_cur_col;
                ln->gen = ++s_gen_seq;
            }
        }
        return;
    }
    if ((unsigned char)c < 0x20 || (unsigned char)c > 0x7E) return;

    uint16_t max_c = s_vis_cols;
    if (max_c >= TERM_LINE_COLS) max_c = TERM_LINE_COLS - 1;
    if (s_cur_col >= max_c) {
        term_advance_line();
    }

    term_line_t *ln = line_at(s_total_lines - 1);
    while (ln->len < s_cur_col && ln->len + 1 < TERM_LINE_COLS) {
        ln->text[ln->len++] = ' ';
    }
    if (s_cur_col + 1 < TERM_LINE_COLS) {
        ln->text[s_cur_col++] = c;
        if (s_cur_col > ln->len) {
            ln->len = s_cur_col;
            ln->text[ln->len] = '\0';
        }
        ln->gen = ++s_gen_seq;
    }
}

static void term_put_str(const char *s)
{
    if (!s) return;
    for (const char *p = s; *p; p++) term_put_char(*p);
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

static void term_recalc_layout(void)
{
    if (!s_term_pane) return;
    int32_t pane_h = G3K_CONTENT_H - (s_live_mode ? 0 : 42);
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

/* ==================== RX STREAM & TX ==================== */
static void rx_push(const uint8_t *data, size_t len, void *ctx)
{
    (void)ctx;
    if (!s_rx_mtx || !data || len == 0) return;
    if (xSemaphoreTake(s_rx_mtx, pdMS_TO_TICKS(10)) == pdTRUE) {
        size_t avail = SER_RX_RING_SZ - s_rx_len;
        if (len > avail) len = avail;
        if (len > 0) {
            memcpy(s_rx_buf + s_rx_len, data, len);
            s_rx_len += len;
        }
        xSemaphoreGive(s_rx_mtx);
    }
}

static esp_err_t tx_raw(const uint8_t *buf, size_t len)
{
    if (!buf || len == 0) return ESP_OK;
    return (s_trans == SER_TRANS_USB)
           ? hal_usb_serial_write(buf, len)
           : hal_bt_serial_send(buf, len);
}

static bool serial_live_key_cb(uint32_t lv_key, uint8_t mod, uint8_t hid, void *ctx);
static void serial_live_commit_cb(const char *utf8, void *ctx);
static void focus_tx_line(void);
static void blur_tx_line(void);

/* ==================== TX COMMAND HISTORY (OH-MY-ZSH PREFIX MATCH) ==================== */
static void hist_append_unique_mem(const char *cmd)
{
    if (!s_hist || !cmd || !cmd[0]) return;
    for (size_t i = 0; i < s_hist_cnt; i++) {
        if (strcmp(s_hist[i], cmd) == 0) {
            if (i + 1 < s_hist_cnt) {
                memmove(s_hist[i], s_hist[i + 1], (s_hist_cnt - i - 1) * SER_HIST_LEN);
            }
            s_hist_cnt--;
            break;
        }
    }
    if (s_hist_cnt >= SER_HIST_MAX) {
        memmove(s_hist[0], s_hist[1], (SER_HIST_MAX - 1) * SER_HIST_LEN);
        s_hist_cnt = SER_HIST_MAX - 1;
    }
    snprintf(s_hist[s_hist_cnt++], SER_HIST_LEN, "%.*s", SER_HIST_LEN - 1, cmd);
}

static bool hist_load_from_sd(bool merge_existing)
{
    if (!s_hist) {
        s_hist = heap_caps_calloc(SER_HIST_MAX, SER_HIST_LEN, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_hist) s_hist = calloc(SER_HIST_MAX, SER_HIST_LEN);
    }
    if (!s_hist || !hal_sdcard_io_begin()) return false;

    /* Preserve pending RAM entries when reloading/merging after a prior read error */
    char (*pending)[SER_HIST_LEN] = NULL;
    size_t pending_cnt = 0;
    if (merge_existing && s_hist_cnt > 0) {
        pending = malloc(s_hist_cnt * SER_HIST_LEN);
        if (!pending) {
            hal_sdcard_io_end();
            return false;
        }
        memcpy(pending, s_hist, s_hist_cnt * SER_HIST_LEN);
        pending_cnt = s_hist_cnt;
    }

    errno = 0;
    FILE *f = fopen(SER_HIST_PATH, "rb");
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

    char (*disk_buf)[SER_HIST_LEN] = calloc(SER_HIST_MAX, SER_HIST_LEN);
    if (!disk_buf) {
        fclose(f);
        hal_sdcard_io_end();
        free(pending);
        return false;
    }
    size_t dcnt = 0;
    char line[SER_HIST_LEN];
    while (dcnt < SER_HIST_MAX && fgets(line, sizeof(line), f)) {
        size_t n = strlen(line);
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = '\0';
        if (n > 0) snprintf(disk_buf[dcnt++], SER_HIST_LEN, "%s", line);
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
    size_t cap = s_hist_cnt * (SER_HIST_LEN + 1) + 1;
    char *buf = malloc(cap);
    if (!buf) return;
    size_t pos = 0;
    for (size_t i = 0; i < s_hist_cnt; i++) {
        size_t n = strlen(s_hist[i]);
        memcpy(buf + pos, s_hist[i], n);
        pos += n;
        buf[pos++] = '\n';
    }
    hal_sdcard_write_file_atomic(SER_HIST_PATH, buf, pos);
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
    if (!s_tx_ta || !s_hist || s_hist_cnt == 0) return;

    if (!s_hist_browsing) {
        if (dir >= 0) return; /* Down does nothing when not browsing */
        snprintf(s_hist_prefix, sizeof(s_hist_prefix), "%.*s",
                 (int)sizeof(s_hist_prefix) - 1, lv_textarea_get_text(s_tx_ta));
        s_hist_pos      = (int)s_hist_cnt;
        s_hist_browsing = true;
    }

    size_t plen = strlen(s_hist_prefix);
    if (dir < 0) {
        /* Up: search older entries matching prefix */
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
        /* Down: search newer entries matching prefix, or restore original draft */
        for (int i = s_hist_pos + 1; i < (int)s_hist_cnt; i++) {
            if (plen == 0 || strncmp(s_hist[i], s_hist_prefix, plen) == 0) {
                s_hist_pos = i;
                lv_textarea_set_text(s_tx_ta, s_hist[i]);
                lv_textarea_set_cursor_pos(s_tx_ta, LV_TEXTAREA_CURSOR_LAST);
                hal_audio_play(HAL_SFX_NAV);
                return;
            }
        }
        /* Reached newest -> restore user's original typed prefix */
        s_hist_pos      = (int)s_hist_cnt;
        s_hist_browsing = false;
        lv_textarea_set_text(s_tx_ta, s_hist_prefix);
        lv_textarea_set_cursor_pos(s_tx_ta, LV_TEXTAREA_CURSOR_LAST);
        hal_audio_play(HAL_SFX_NAV);
    }
}

static void on_send_line(lv_event_t *e);

static void tx_line_commit_cb(const char *utf8, void *ctx)
{
    (void)ctx;
    if (!s_tx_ta || !utf8 || !utf8[0]) return;
    s_hist_browsing = false;
    lv_textarea_add_text(s_tx_ta, utf8);
}

static bool tx_line_key_cb(uint32_t lv_key, uint8_t mod, uint8_t hid, void *ctx)
{
    (void)ctx;
    if (!s_tx_ta) return false;
    bool ctrl = (mod & (HAL_MOD_LCTRL | HAL_MOD_RCTRL)) != 0;
    bool alt  = (mod & (HAL_MOD_LALT  | HAL_MOD_RALT))  != 0;
    bool gui  = (mod & (HAL_MOD_LGUI  | HAL_MOD_RGUI))  != 0;

    if (lv_key == LV_KEY_ESC) {
        hal_audio_play(HAL_SFX_BACK);
        blur_tx_line();
        return true;
    }
    if (lv_key == LV_KEY_UP) {
        hist_step(-1);
        return true;
    }
    if (lv_key == LV_KEY_DOWN) {
        hist_step(+1);
        return true;
    }
    if (lv_key == LV_KEY_NEXT) { /* Tab: quick-complete newest prefix match */
        if (!s_hist_browsing) hist_step(-1);
        return true;
    }
    if (lv_key == LV_KEY_ENTER) {
        s_hist_browsing = false;
        on_send_line(NULL);
        return true;
    }
    if (hid == 0x4B || lv_key == HAL_KEY_PGUP) { term_scroll_by(-(s_vis_rows - 2)); return true; }
    if (hid == 0x4E || lv_key == HAL_KEY_PGDN) { term_scroll_by(+(s_vis_rows - 2)); return true; }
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

static void focus_tx_line(void)
{
    if (!s_tx_ta || s_live_mode) return;
    lv_obj_add_state(s_tx_ta, LV_STATE_FOCUSED);
    ui_shell_set_custom_input(tx_line_key_cb, tx_line_commit_cb, s_tx_ta);
}

static void blur_tx_line(void)
{
    if (s_tx_ta) {
        lv_obj_remove_state(s_tx_ta, LV_STATE_FOCUSED);
        ui_shell_clear_custom_input(s_tx_ta);
    }
    s_hist_browsing = false;
}

static void on_tx_ta_click(lv_event_t *e)
{
    (void)e;
    focus_tx_line();
}

static void apply_input_mode_ui(void)
{
    if (s_tx_bar) {
        if (s_live_mode) lv_obj_add_flag(s_tx_bar, LV_OBJ_FLAG_HIDDEN);
        else             lv_obj_remove_flag(s_tx_bar, LV_OBJ_FLAG_HIDDEN);
    }
    term_recalc_layout();

    if (s_live_mode) {
        blur_tx_line();
        const g3k_hint_t hints[] = {
            { "Alt+Z", "Menu" },
            { "Alt+Q", "Exit" },
        };
        ui_shell_set_hints(hints, sizeof(hints) / sizeof(hints[0]));
        if (!s_scan_scrim && !ui_shell_is_ctx_open() && s_term_pane) {
            ui_shell_set_custom_input(serial_live_key_cb, serial_live_commit_cb, s_term_pane);
        }
    } else {
        ui_shell_clear_custom_input(s_term_pane);
        const g3k_hint_t hints[] = {
            { "Up/Down", "History" },
            { "Enter",   "Send" },
            { "Alt+Z",   "Menu" },
            { "Alt+Q",   "Exit" },
        };
        ui_shell_set_hints(hints, sizeof(hints) / sizeof(hints[0]));
        if (!s_scan_scrim && !ui_shell_is_ctx_open()) {
            focus_tx_line();
        }
    }
}

static void update_chrome(void)
{
    const char *st = s_connected ? "CONNECTED" :
                     (s_ble_connecting ? "CONNECTING" :
                     (s_trans == SER_TRANS_BLE && !s_user_disconnected && s_next_reconn_us > 0 ? "RECONNECTING" : "IDLE"));
    char sec[96];
    char right[96];

    if (s_trans == SER_TRANS_USB) {
        snprintf(sec, sizeof(sec), "%lu 8N1  %s", (unsigned long)s_bauds[s_baud_idx], st);
        ui_shell_set_top_title("USB Serial", sec);
        snprintf(right, sizeof(right), "USB %lu  %s  %s  %s",
                 (unsigned long)s_bauds[s_baud_idx],
                 s_live_mode ? "LIVE" : "LINE",
                 s_hex_mode ? "HEX" : "ASCII",
                 s_eols[s_eol_idx]);
    } else {
        char peer[48];
        g3k_state_lock();
        snprintf(peer, sizeof(peer), "%s",
                 g3k_state_get()->bt.peer_name[0] ? g3k_state_get()->bt.peer_name :
                 g3k_state_get()->settings.serial_ble_name);
        g3k_state_unlock();
        int bat = hal_bt_peer_battery();
        if (peer[0] && bat >= 0)      snprintf(sec, sizeof(sec), "%.28s  %d%%  %s", peer, bat, st);
        else if (peer[0])             snprintf(sec, sizeof(sec), "%.32s  %s", peer, st);
        else if (bat >= 0)            snprintf(sec, sizeof(sec), "%d%%  %s", bat, st);
        else                          snprintf(sec, sizeof(sec), "%s", st);
        ui_shell_set_top_title("BLE Serial", sec);

        const char *act_u = hal_bt_serial_active_uuid();
        const char *ulbl  = (s_connected && act_u && act_u[0]) ? act_u : ble_profile_label();
        snprintf(right, sizeof(right), "BLE %s  %s  %s  %s",
                 ulbl,
                 s_live_mode ? "LIVE" : "LINE",
                 s_hex_mode ? "HEX" : "ASCII",
                 s_eols[s_eol_idx]);
    }
    ui_shell_set_status_right(right);
}

/* ---------- Live (minicom-style) Immediate Keystroke TX ---------- */
static void send_live_bytes(const uint8_t *data, size_t len, bool echo_printable)
{
    if (len == 0) return;
    if (tx_raw(data, len) != ESP_OK) {
        hal_audio_play(HAL_SFX_ERROR);
        ui_shell_toast("Not connected");
        return;
    }
    s_follow_tail = true;
    if (s_local_echo && echo_printable) {
        for (size_t i = 0; i < len; i++) {
            uint8_t c = data[i];
            if (c == '\r') term_put_char('\n');
            else           term_put_char((char)c);
        }
        term_render();
    }
}

static void serial_live_commit_cb(const char *utf8, void *ctx)
{
    (void)ctx;
    if (!utf8 || !utf8[0]) return;
    send_live_bytes((const uint8_t *)utf8, strlen(utf8), true);
}

static bool serial_live_key_cb(uint32_t lv_key, uint8_t mod, uint8_t hid, void *ctx)
{
    (void)ctx;
    bool ctrl = (mod & (HAL_MOD_LCTRL | HAL_MOD_RCTRL)) != 0;
    bool alt  = (mod & (HAL_MOD_LALT  | HAL_MOD_RALT))  != 0;
    bool gui  = (mod & (HAL_MOD_LGUI  | HAL_MOD_RGUI))  != 0;

    if (alt || gui) return false;

    /* Ctrl+A .. Ctrl+Z -> 0x01 .. 0x1A */
    if (ctrl && lv_key >= 0x01 && lv_key <= 0x1A) {
        uint8_t b = (uint8_t)lv_key;
        send_live_bytes(&b, 1, false);
        return true;
    }

    if (lv_key == LV_KEY_ENTER) {
        size_t elen = 0;
        const char *eb = eol_bytes(&elen);
        if (elen == 0) { eb = "\r"; elen = 1; }
        send_live_bytes((const uint8_t *)eb, elen, false);
        if (s_local_echo) { term_put_char('\n'); term_render(); }
        return true;
    }
    if (lv_key == LV_KEY_BACKSPACE) {
        uint8_t b = 0x08;
        send_live_bytes(&b, 1, false);
        if (s_local_echo) { term_put_char(0x08); term_render(); }
        return true;
    }
    if (lv_key == LV_KEY_NEXT || lv_key == LV_KEY_PREV) {
        uint8_t b = 0x09;
        send_live_bytes(&b, 1, false);
        return true;
    }
    if (lv_key == LV_KEY_ESC) {
        uint8_t b = 0x1B;
        send_live_bytes(&b, 1, false);
        return true;
    }

    /* Shift + PgUp/PgDn scrolls local history; plain arrows/PgUp/PgDn send VT100 sequences */
    bool shift = (mod & (HAL_MOD_LSHIFT | HAL_MOD_RSHIFT)) != 0;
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
        send_live_bytes((const uint8_t *)seq, strlen(seq), false);
        return true;
    }

    if (!ctrl && lv_key >= 0x20 && lv_key <= 0x7E) {
        uint8_t b = (uint8_t)lv_key;
        send_live_bytes(&b, 1, true);
        return true;
    }
    return true;
}

/* ---------- Inline BLE Device Scan Modal ---------- */
static void close_scan_modal(void)
{
    hal_bt_scan_stop();
    if (s_scan_scrim) {
        lv_obj_delete(s_scan_scrim);
        s_scan_scrim = NULL;
        s_scan_list  = NULL;
        s_scan_hdr_r = NULL;
    }
    apply_input_mode_ui();
}

static void connect_ble_device(const hal_bt_device_t *dev)
{
    if (!dev) return;
    char mac[24];
    snprintf(mac, sizeof(mac), "%02X:%02X:%02X:%02X:%02X:%02X",
             dev->addr[5], dev->addr[4], dev->addr[3],
             dev->addr[2], dev->addr[1], dev->addr[0]);

    char rx_u[40], tx_u[40];
    g3k_state_lock();
    snprintf(g3k_state_get()->settings.serial_ble_mac, sizeof(g3k_state_get()->settings.serial_ble_mac), "%s", mac);
    g3k_state_get()->settings.serial_ble_atype = dev->addr_type;
    snprintf(g3k_state_get()->settings.serial_ble_name, sizeof(g3k_state_get()->settings.serial_ble_name),
             "%s", dev->name[0] ? dev->name : mac);
    snprintf(rx_u, sizeof(rx_u), "%s", g3k_state_get()->settings.serial_ble_rx);
    snprintf(tx_u, sizeof(tx_u), "%s", g3k_state_get()->settings.serial_ble_tx);
    g3k_state_unlock();
    g3k_state_save_settings();

    hal_bt_serial_set_uuids(rx_u, tx_u);
    hal_bt_serial_set_rx_cb(rx_push, NULL);
    close_scan_modal();

    if (hal_bt_connect(dev) == ESP_OK) {
        s_user_disconnected = false;
        s_ble_connecting = true;
        s_connected = false;
        s_next_reconn_us = 0;
        update_chrome();
        ui_shell_toast("Connecting BLE...");
    } else {
        hal_audio_play(HAL_SFX_ERROR);
        ui_shell_toast("BLE connect failed");
    }
}

static void on_scan_row_click(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    if (idx >= 0 && (size_t)idx < s_scan_cnt) {
        hal_audio_play(HAL_SFX_CONFIRM);
        connect_ble_device(&s_scan_devs[idx]);
    }
}

static void on_scan_scrim_click(lv_event_t *e)
{
    if (lv_event_get_target(e) == s_scan_scrim) {
        hal_audio_play(HAL_SFX_BACK);
        close_scan_modal();
    }
}

static void render_scan_rows(void)
{
    if (!s_scan_list) return;
    s_scan_cnt = hal_bt_get_devices(s_scan_devs, HAL_BT_MAX_DEVICES);
    if (s_scan_idx >= (int)s_scan_cnt) s_scan_idx = 0;

    lv_obj_clean(s_scan_list);
    lv_group_t *g = hal_input_get_group();

    if (s_scan_hdr_r) {
        g3k_state_lock();
        bool sc = g3k_state_get()->bt.scanning;
        g3k_state_unlock();
        lv_label_set_text(s_scan_hdr_r, sc ? "SCANNING" : "ESC");
    }

    if (s_scan_cnt == 0) {
        g3k_ui_menu_row(s_scan_list, "Scanning BLE devices...", "", false, false, 46, NULL, NULL);
        return;
    }

    for (size_t i = 0; i < s_scan_cnt; i++) {
        char left[64], right[32];
        char mac[24];
        snprintf(mac, sizeof(mac), "%02X:%02X:%02X:%02X:%02X:%02X",
                 s_scan_devs[i].addr[5], s_scan_devs[i].addr[4], s_scan_devs[i].addr[3],
                 s_scan_devs[i].addr[2], s_scan_devs[i].addr[1], s_scan_devs[i].addr[0]);
        if (s_scan_devs[i].name[0]) {
            snprintf(left, sizeof(left), "%.36s%s", s_scan_devs[i].name,
                     s_scan_devs[i].has_nus ? " [UART]" : "");
        } else {
            snprintf(left, sizeof(left), "%s", mac);
        }
        snprintf(right, sizeof(right), "%d dBm", (int)s_scan_devs[i].rssi);

        bool foc = ((int)i == s_scan_idx);
        lv_obj_t *row = g3k_ui_menu_row(s_scan_list, left, right, foc, false, 46,
                                        on_scan_row_click, (void *)(intptr_t)i);
        if (g) lv_group_remove_obj(row);
        if (foc) lv_obj_scroll_to_view(row, LV_ANIM_OFF);
    }
}

static void open_ble_scan_modal(void)
{
    close_scan_modal();
    ui_shell_blur_input();
    hal_audio_play(HAL_SFX_MENU);

    s_scan_cnt = 0;
    s_scan_idx = 0;
    if (!hal_bt_is_enabled()) {
        hal_bt_set_enabled(true);
    }
    hal_bt_scan_start();

    s_scan_scrim = lv_obj_create(lv_layer_top());
    lv_obj_set_size(s_scan_scrim, G3K_SCREEN_W, G3K_SCREEN_H);
    lv_obj_align(s_scan_scrim, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_remove_flag(s_scan_scrim, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(s_scan_scrim, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_scan_scrim, LV_OPA_60, 0);
    lv_obj_set_style_border_width(s_scan_scrim, 0, 0);
    lv_obj_set_style_radius(s_scan_scrim, 0, 0);
    lv_obj_set_style_pad_all(s_scan_scrim, 0, 0);
    lv_obj_add_event_cb(s_scan_scrim, on_scan_scrim_click, LV_EVENT_CLICKED, NULL);

    lv_obj_t *box = lv_obj_create(s_scan_scrim);
    lv_obj_set_size(box, 540, 440);
    lv_obj_center(box);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(box, G3K_COL_CTX_BG, 0);
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(box, G3K_COL_CTX_BORDER, 0);
    lv_obj_set_style_border_width(box, 1, 0);
    lv_obj_set_style_radius(box, 0, 0);
    lv_obj_set_style_pad_all(box, 0, 0);
    lv_obj_set_flex_flow(box, LV_FLEX_FLOW_COLUMN);

    g3k_ui_pane_hdr(box, "SELECT BLE SERIAL DEVICE", "SCANNING", &s_scan_hdr_r);

    s_scan_list = lv_obj_create(box);
    lv_obj_set_size(s_scan_list, LV_PCT(100), LV_PCT(100));
    lv_obj_set_flex_grow(s_scan_list, 1);
    lv_obj_set_style_bg_color(s_scan_list, G3K_COL_CTX_BG, 0);
    lv_obj_set_style_bg_opa(s_scan_list, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_scan_list, 0, 0);
    lv_obj_set_style_radius(s_scan_list, 0, 0);
    lv_obj_set_style_pad_all(s_scan_list, 0, 0);
    lv_obj_set_flex_flow(s_scan_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_scan_list, 0, 0);

    render_scan_rows();
}

static bool try_connect_saved_ble(bool show_toast)
{
    char mac[24], name[40], rx_u[40], tx_u[40];
    uint8_t atype = 0;
    g3k_state_lock();
    snprintf(mac, sizeof(mac), "%s", g3k_state_get()->settings.serial_ble_mac);
    snprintf(name, sizeof(name), "%s", g3k_state_get()->settings.serial_ble_name);
    atype = g3k_state_get()->settings.serial_ble_atype;
    snprintf(rx_u, sizeof(rx_u), "%s", g3k_state_get()->settings.serial_ble_rx);
    snprintf(tx_u, sizeof(tx_u), "%s", g3k_state_get()->settings.serial_ble_tx);
    g3k_state_unlock();

    if (!mac[0]) return false;
    hal_bt_serial_set_uuids(rx_u, tx_u);
    hal_bt_serial_set_rx_cb(rx_push, NULL);
    if (hal_bt_connect_addr(mac, atype, name) == ESP_OK) {
        s_ble_connecting = true;
        s_next_reconn_us = 0;
        update_chrome();
        if (show_toast) {
            char msg[64];
            snprintf(msg, sizeof(msg), "Connecting %.32s...", name[0] ? name : mac);
            ui_shell_toast(msg);
        }
        return true;
    }
    return false;
}

static void rx_poll_cb(lv_timer_t *t)
{
    (void)t;
    if (!s_rx_mtx || !s_term_pane) return;

    if (s_scan_scrim) {
        s_scan_refresh_tick++;
        if ((s_scan_refresh_tick % 12) == 0) render_scan_rows();
    }

    if (s_trans == SER_TRANS_BLE) {
        bool ready = hal_bt_serial_is_ready();
        bool busy  = hal_bt_is_connecting();
        if (ready && (!s_connected || s_ble_connecting)) {
            s_connected = true;
            s_ble_connecting = false;
            s_next_reconn_us = 0;
            hal_bt_serial_set_rx_cb(rx_push, NULL);
            log_session_start();
            update_chrome();
            ui_shell_toast("BLE Serial Connected");
        } else if (!ready && s_connected) {
            /* Live session dropped unexpectedly -> end log & schedule auto-reconnect */
            s_connected = false;
            s_ble_connecting = false;
            log_session_end();
            if (!s_user_disconnected && !s_scan_scrim) {
                s_next_reconn_us = esp_timer_get_time() + 2500000;
                ui_shell_toast("BLE lost, reconnecting...");
            }
            update_chrome();
        } else if (!ready && s_ble_connecting && !busy) {
            /* Connect attempt timed out or failed -> schedule retry */
            s_ble_connecting = false;
            if (!s_user_disconnected && !s_scan_scrim) {
                s_next_reconn_us = esp_timer_get_time() + 2500000;
            }
            update_chrome();
        } else if (!ready && !s_connected && !s_ble_connecting && !busy &&
                   !s_user_disconnected && !s_scan_scrim && s_next_reconn_us > 0) {
            if (esp_timer_get_time() >= s_next_reconn_us) {
                if (!try_connect_saved_ble(false)) {
                    s_next_reconn_us = esp_timer_get_time() + 3000000;
                }
            }
        }
        int cur_bat = hal_bt_peer_battery();
        if (cur_bat != s_last_peer_bat) {
            s_last_peer_bat = cur_bat;
            update_chrome();
        }
    }

    /* Periodic flush of live SD log */
    if (s_log_fp && s_log_dirty && (esp_timer_get_time() - s_log_last_flush_us) >= 500000) {
        fflush(s_log_fp);
        s_log_last_flush_us = esp_timer_get_time();
        s_log_dirty = false;
    }

    uint8_t local[1024];
    size_t n = 0;
    if (xSemaphoreTake(s_rx_mtx, 0) == pdTRUE) {
        if (s_rx_len > 0) {
            n = s_rx_len > sizeof(local) ? sizeof(local) : s_rx_len;
            memcpy(local, s_rx_buf, n);
            if (n < s_rx_len) memmove(s_rx_buf, s_rx_buf + n, s_rx_len - n);
            s_rx_len -= n;
        }
        xSemaphoreGive(s_rx_mtx);
    }
    if (n == 0) return;

    /* Stream raw RX bytes into real-time SD session log */
    log_write_raw(local, n);

    if (s_hex_mode) {
        char hex[4];
        for (size_t i = 0; i < n; i++) {
            snprintf(hex, sizeof(hex), "%02X ", local[i]);
            term_put_str(hex);
        }
        term_render();
        return;
    }

    /* High-speed ASCII + ANSI CSI parser feeding fixed-row ring buffer */
    for (size_t i = 0; i < n; i++) {
        uint8_t c = local[i];
        if (s_rx_esc_state == 1) {
            if (c == '[') { s_rx_esc_state = 2; s_csi_param = 0; continue; }
            s_rx_esc_state = 0;
            continue;
        }
        if (s_rx_esc_state == 2) {
            if (c >= '0' && c <= '9') {
                s_csi_param = s_csi_param * 10 + (c - '0');
                continue;
            }
            if (c >= 0x40 && c <= 0x7E) {
                if (c == 'J' && s_csi_param == 2) {
                    term_clear_all(); /* ESC[2J clear screen */
                } else if (c == 'K') {
                    /* ESC[K clear to end of line */
                    term_line_t *ln = line_at(s_total_lines - 1);
                    if (s_cur_col < ln->len) {
                        ln->text[s_cur_col] = '\0';
                        ln->len = s_cur_col;
                        ln->gen = ++s_gen_seq;
                    }
                }
                s_rx_esc_state = 0;
            }
            continue;
        }
        if (c == 0x1B) { s_rx_esc_state = 1; continue; }
        term_put_char((char)c);
    }
    term_render();
}

static void toggle_connect(void)
{
    if (s_connected || s_ble_connecting || s_next_reconn_us > 0) {
        s_user_disconnected = true;
        s_next_reconn_us    = 0;
        if (s_trans == SER_TRANS_USB) {
            hal_usb_serial_set_rx_cb(NULL, NULL);
            hal_usb_serial_close();
        } else {
            hal_bt_serial_set_rx_cb(NULL, NULL);
            hal_bt_disconnect();
        }
        s_connected = false;
        s_ble_connecting = false;
        log_session_end();
        update_chrome();
        apply_input_mode_ui();
        return;
    }

    s_user_disconnected = false;
    if (s_trans == SER_TRANS_USB) {
        hal_usb_serial_set_rx_cb(rx_push, NULL);
        if (hal_usb_serial_open(s_bauds[s_baud_idx], 8, 0, 0) == ESP_OK) {
            s_connected = true;
            s_baud_applied_idx = s_baud_idx;
            log_session_start();
            update_chrome();
            ui_shell_toast("USB Serial Connected");
        } else {
            hal_usb_serial_set_rx_cb(NULL, NULL);
            ui_shell_toast("No USB serial");
        }
        apply_input_mode_ui();
    } else {
        if (hal_bt_serial_is_ready()) {
            hal_bt_serial_set_rx_cb(rx_push, NULL);
            s_connected = true;
            log_session_start();
            update_chrome();
            apply_input_mode_ui();
            return;
        }
        if (try_connect_saved_ble(true)) {
            apply_input_mode_ui();
            return;
        }
        /* No saved BLE device yet -> open scan picker */
        open_ble_scan_modal();
    }
}

static void apply_usb_baud_if_changed(void)
{
    if (s_trans == SER_TRANS_USB && s_connected && s_baud_idx != s_baud_applied_idx) {
        if (hal_usb_serial_open(s_bauds[s_baud_idx], 8, 0, 0) == ESP_OK) {
            s_baud_applied_idx = s_baud_idx;
        }
    }
}

static void on_serial_ctx_close(void *ud)
{
    (void)ud;
    apply_usb_baud_if_changed();
}

static void step_baud(int delta)
{
    s_baud_idx = (s_baud_idx + BAUD_COUNT + (size_t)(delta > 0 ? 1 : -1)) % BAUD_COUNT;
    save_serial_prefs();
    update_chrome();
}

static void step_ble_profile(int delta)
{
    g3k_state_lock();
    int k = ble_profile_kind(g3k_state_get()->settings.serial_ble_rx,
                             g3k_state_get()->settings.serial_ble_tx);
    int nxt = (k >= 3) ? 0 : (k + (delta > 0 ? 1 : -1) + 3) % 3;
    if (nxt == 0) {
        strcpy(g3k_state_get()->settings.serial_ble_rx, BLE_UUID_FFE1);
        strcpy(g3k_state_get()->settings.serial_ble_tx, BLE_UUID_FFE1);
    } else if (nxt == 1) {
        strcpy(g3k_state_get()->settings.serial_ble_rx, BLE_UUID_FFF6);
        strcpy(g3k_state_get()->settings.serial_ble_tx, BLE_UUID_FFF6);
    } else {
        strcpy(g3k_state_get()->settings.serial_ble_rx, BLE_UUID_NUS_RX);
        strcpy(g3k_state_get()->settings.serial_ble_tx, BLE_UUID_NUS_TX);
    }
    char rx_u[40], tx_u[40];
    snprintf(rx_u, sizeof(rx_u), "%s", g3k_state_get()->settings.serial_ble_rx);
    snprintf(tx_u, sizeof(tx_u), "%s", g3k_state_get()->settings.serial_ble_tx);
    g3k_state_unlock();
    hal_bt_serial_set_uuids(rx_u, tx_u);
    g3k_state_save_settings();
    update_chrome();
}

static void toggle_live_mode(void)
{
    s_live_mode = !s_live_mode;
    save_serial_prefs();
    update_chrome();
    apply_input_mode_ui();
}

static void ctx_conn(void *ud)  { (void)ud; toggle_connect(); }
static void ctx_scan(void *ud)  { (void)ud; open_ble_scan_modal(); }
static void ctx_live(void *ud)  { (void)ud; toggle_live_mode(); }
static void ctx_baud(void *ud)  { (void)ud; step_baud(1); apply_usb_baud_if_changed(); apply_input_mode_ui(); }
static void ctx_blep(void *ud)  { (void)ud; step_ble_profile(1); apply_input_mode_ui(); }
static void ctx_hex(void *ud)   { (void)ud; s_hex_mode = !s_hex_mode; save_serial_prefs(); update_chrome(); apply_input_mode_ui(); }
static void ctx_eol(void *ud)   { (void)ud; s_eol_idx = (s_eol_idx + 1) % EOL_COUNT; save_serial_prefs(); update_chrome(); apply_input_mode_ui(); }
static void ctx_echo(void *ud)  { (void)ud; s_local_echo = !s_local_echo; save_serial_prefs(); apply_input_mode_ui(); }
static void ctx_clear(void *ud) { (void)ud; term_clear_all(); term_render(); apply_input_mode_ui(); }

static void adj_live(int delta, char *out, size_t sz, void *ud)
{
    (void)delta; (void)ud;
    s_live_mode = !s_live_mode;
    save_serial_prefs();
    update_chrome();
    if (s_tx_bar) {
        if (s_live_mode) lv_obj_add_flag(s_tx_bar, LV_OBJ_FLAG_HIDDEN);
        else             lv_obj_remove_flag(s_tx_bar, LV_OBJ_FLAG_HIDDEN);
    }
    term_recalc_layout();
    snprintf(out, sz, "%s", s_live_mode ? "Live" : "Line");
}

static void adj_baud(int delta, char *out, size_t sz, void *ud)
{
    (void)ud;
    step_baud(delta);
    snprintf(out, sz, "%lu", (unsigned long)s_bauds[s_baud_idx]);
}

static void adj_blep(int delta, char *out, size_t sz, void *ud)
{
    (void)ud;
    step_ble_profile(delta);
    snprintf(out, sz, "%s", ble_profile_label());
}

static void adj_hex(int delta, char *out, size_t sz, void *ud)
{
    (void)delta; (void)ud;
    s_hex_mode = !s_hex_mode;
    save_serial_prefs();
    update_chrome();
    snprintf(out, sz, "%s", s_hex_mode ? "HEX" : "ASCII");
}

static void adj_eol(int delta, char *out, size_t sz, void *ud)
{
    (void)ud;
    s_eol_idx = (s_eol_idx + EOL_COUNT + (delta > 0 ? 1 : -1)) % EOL_COUNT;
    save_serial_prefs();
    update_chrome();
    snprintf(out, sz, "%s", s_eols[s_eol_idx]);
}

static void adj_echo(int delta, char *out, size_t sz, void *ud)
{
    (void)delta; (void)ud;
    s_local_echo = !s_local_echo;
    save_serial_prefs();
    snprintf(out, sz, "%s", s_local_echo ? "On" : "Off");
}

static void open_serial_ctx(void)
{
    if (s_trans == SER_TRANS_USB) {
        static char baud_s[16];
        snprintf(baud_s, sizeof(baud_s), "%lu", (unsigned long)s_bauds[s_baud_idx]);
        const g3k_ctx_item_t items[] = {
            { s_connected ? "Disconnect" : "Connect", "",                       ctx_conn,  NULL, NULL },
            { "Send Mode",    s_live_mode ? "Live" : "Line",                    ctx_live,  NULL, adj_live },
            { "Baud Rate",    baud_s,                                           ctx_baud,  NULL, adj_baud },
            { "Format",       s_hex_mode ? "HEX" : "ASCII",                     ctx_hex,   NULL, adj_hex },
            { "Line Ending",  s_eols[s_eol_idx],                                ctx_eol,   NULL, adj_eol },
            { "Local Echo",   s_local_echo ? "On" : "Off",                      ctx_echo,  NULL, adj_echo },
            { "Clear Screen", "",                                               ctx_clear, NULL, NULL },
        };
        ui_shell_open_ctx("USB SERIAL", items, sizeof(items) / sizeof(items[0]));
        ui_shell_set_ctx_close_cb(on_serial_ctx_close, NULL);
    } else {
        const g3k_ctx_item_t items[] = {
            { (s_connected || s_ble_connecting) ? "Disconnect" : "Connect", "", ctx_conn,  NULL, NULL },
            { "Scan BLE Devices", "",                                           ctx_scan,  NULL, NULL },
            { "Send Mode",    s_live_mode ? "Live" : "Line",                    ctx_live,  NULL, adj_live },
            { "BLE Profile",  ble_profile_label(),                              ctx_blep,  NULL, adj_blep },
            { "Format",       s_hex_mode ? "HEX" : "ASCII",                     ctx_hex,   NULL, adj_hex },
            { "Line Ending",  s_eols[s_eol_idx],                                ctx_eol,   NULL, adj_eol },
            { "Local Echo",   s_local_echo ? "On" : "Off",                      ctx_echo,  NULL, adj_echo },
            { "Clear Screen", "",                                               ctx_clear, NULL, NULL },
        };
        ui_shell_open_ctx("BLE SERIAL", items, sizeof(items) / sizeof(items[0]));
    }
}

static void on_send_line(lv_event_t *e)
{
    (void)e;
    if (!s_tx_ta) return;
    const char *txt = lv_textarea_get_text(s_tx_ta);
    if (txt && txt[0]) {
        hist_push(txt);
    }
    s_hist_browsing = false;
    char payload[520];
    size_t elen = 0;
    const char *eb = eol_bytes(&elen);
    int len = snprintf(payload, sizeof(payload), "%s%.*s", txt ? txt : "", (int)elen, eb);
    if (len <= 0) return;

    if (tx_raw((const uint8_t *)payload, (size_t)len) == ESP_OK) {
        hal_audio_play(HAL_SFX_NAV);
        s_follow_tail = true;
        term_put_str("> ");
        term_put_str(txt ? txt : "");
        term_put_char('\n');
        term_render();
        lv_textarea_set_text(s_tx_ta, "");
    } else {
        hal_audio_play(HAL_SFX_ERROR);
        ui_shell_toast("Not connected");
    }
}

static bool serial_key_cb(uint32_t lv_key, uint8_t mod, uint8_t hid, void *ctx)
{
    (void)ctx;
    if (s_scan_scrim) {
        if (lv_key == LV_KEY_ESC) {
            hal_audio_play(HAL_SFX_BACK);
            close_scan_modal();
        } else if (lv_key == LV_KEY_DOWN && s_scan_cnt > 0) {
            s_scan_idx = (s_scan_idx + 1) % (int)s_scan_cnt;
            hal_audio_play(HAL_SFX_NAV);
            render_scan_rows();
        } else if (lv_key == LV_KEY_UP && s_scan_cnt > 0) {
            s_scan_idx = (s_scan_idx - 1 + (int)s_scan_cnt) % (int)s_scan_cnt;
            hal_audio_play(HAL_SFX_NAV);
            render_scan_rows();
        } else if (lv_key == LV_KEY_ENTER && s_scan_cnt > 0) {
            hal_audio_play(HAL_SFX_CONFIRM);
            connect_ble_device(&s_scan_devs[s_scan_idx]);
        }
        return true;
    }

    if (HAL_IS_MENU_KEY(lv_key, mod, hid)) { open_serial_ctx(); return true; }

    /* In Live mode, transparently re-arm custom input (e.g. after dismissing Alt+Z with Esc) */
    if (s_live_mode && s_term_pane) {
        ui_shell_set_custom_input(serial_live_key_cb, serial_live_commit_cb, s_term_pane);
        return serial_live_key_cb(lv_key, mod, hid, s_term_pane);
    }

    if (!s_live_mode) {
        if (hid == 0x4B || lv_key == HAL_KEY_PGUP) { term_scroll_by(-(s_vis_rows - 2)); return true; }
        if (hid == 0x4E || lv_key == HAL_KEY_PGDN) { term_scroll_by(+(s_vis_rows - 2)); return true; }
        if (lv_key == LV_KEY_UP || lv_key == LV_KEY_DOWN) {
            focus_tx_line();
            hist_step(lv_key == LV_KEY_UP ? -1 : +1);
            return true;
        }
        if (lv_key == LV_KEY_ENTER && s_tx_ta) {
            hal_audio_play(HAL_SFX_CONFIRM);
            focus_tx_line();
            return true;
        }
    }
    return false;
}

void app_serial_create(lv_obj_t *parent)
{
    const g3k_fonts_t *f = g3k_fonts_get();
    if (!s_rx_mtx) s_rx_mtx = xSemaphoreCreateMutex();
    s_rx_len = 0;
    s_rx_esc_state = 0;
    s_csi_param = 0;

    if (!s_lines) {
        s_lines = heap_caps_calloc(TERM_MAX_LINES, sizeof(term_line_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_lines) s_lines = calloc(TERM_MAX_LINES, sizeof(term_line_t));
    }
    hist_ensure_loaded();
    s_hist_browsing = false;

    /* Load persisted Serial Console settings */
    char rx_u[40], tx_u[40];
    g3k_state_lock();
    s_baud_idx   = baud_to_idx(g3k_state_get()->settings.serial_baud);
    s_eol_idx    = g3k_state_get()->settings.serial_eol < EOL_COUNT ? g3k_state_get()->settings.serial_eol : 1;
    s_hex_mode   = g3k_state_get()->settings.serial_hex;
    s_live_mode  = g3k_state_get()->settings.serial_live;
    s_local_echo = g3k_state_get()->settings.serial_local_echo;
    snprintf(rx_u, sizeof(rx_u), "%s", g3k_state_get()->settings.serial_ble_rx);
    snprintf(tx_u, sizeof(tx_u), "%s", g3k_state_get()->settings.serial_ble_tx);
    g3k_state_unlock();
    hal_bt_serial_set_uuids(rx_u, tx_u);

    /* Transport is locked for this session (no USB/BLE switching inside) */
    if (s_next_trans >= 0) {
        s_trans = (ser_transport_t)s_next_trans;
        s_next_trans = -1;
    }

    /* Compute terminal metrics from strict 1:2 monospace terminal font */
    const lv_font_t *tf = f->term_mono ? f->term_mono : f->mono_sm;
    int32_t lh = lv_font_get_line_height(tf);
    s_row_h = (lh > 0 ? lh : 18) + 4;
    int32_t gw = f->term_cell_w > 0 ? f->term_cell_w : lv_font_get_glyph_width(tf, 'M', 0);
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
        lv_obj_set_style_text_font(rl, tf, 0);
        lv_obj_set_style_text_color(rl, G3K_COL_TERM_FG, 0);
        lv_obj_remove_flag(rl, LV_OBJ_FLAG_CLICKABLE);
        s_row_lbl[i] = rl;
    }

    /* Line-compose TX strip (hidden in Live/minicom mode) */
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

    lv_obj_t *ps = lv_label_create(s_tx_bar);
    lv_label_set_text(ps, "TX>");
    lv_obj_set_style_text_font(ps, f->mono_sm, 0);
    lv_obj_set_style_text_color(ps, G3K_COL_TEXT_MUTED, 0);

    s_tx_ta = g3k_ui_input(s_tx_bar, "", false);
    lv_obj_set_flex_grow(s_tx_ta, 1);
    lv_obj_set_height(s_tx_ta, 36);
    lv_obj_set_style_border_width(s_tx_ta, 0, 0);
    lv_obj_set_style_bg_color(s_tx_ta, G3K_COL_SURFACE, 0);
    lv_obj_add_event_cb(s_tx_ta, on_tx_ta_click, LV_EVENT_CLICKED, NULL);
    lv_group_t *g = hal_input_get_group();
    if (g) lv_group_remove_obj(s_tx_ta);

    g3k_ui_tab_btn(s_tx_bar, "Send", true, on_send_line, NULL);

    /* Auto-attach if already connected or open USB port */
    s_connected = false;
    s_ble_connecting = false;
    s_user_disconnected = false;
    s_next_reconn_us = 0;
    s_last_peer_bat  = -1;
    if (s_trans == SER_TRANS_BLE && hal_bt_serial_is_ready()) {
        hal_bt_serial_set_rx_cb(rx_push, NULL);
        s_connected = true;
        log_session_start();
    } else if (s_trans == SER_TRANS_USB) {
        hal_usb_serial_set_rx_cb(rx_push, NULL);
        if (hal_usb_serial_open(s_bauds[s_baud_idx], 8, 0, 0) == ESP_OK) {
            s_connected = true;
            s_baud_applied_idx = s_baud_idx;
            log_session_start();
        } else {
            hal_usb_serial_set_rx_cb(NULL, NULL);
        }
    }

    update_chrome();
    apply_input_mode_ui();
    ui_shell_set_app_key_cb(serial_key_cb, NULL);
    s_rx_tmr = lv_timer_create(rx_poll_cb, 30, NULL);

    /* Entering BLE Serial: auto-reconnect saved peer or open BLE scan picker */
    if (s_trans == SER_TRANS_BLE && !s_connected) {
        toggle_connect();
    }
}

void app_serial_destroy(void)
{
    ui_shell_set_ctx_close_cb(NULL, NULL);
    close_scan_modal();
    blur_tx_line();
    ui_shell_clear_custom_input(s_term_pane);
    if (s_rx_tmr) { lv_timer_delete(s_rx_tmr); s_rx_tmr = NULL; }
    hal_usb_serial_set_rx_cb(NULL, NULL);
    hal_bt_serial_set_rx_cb(NULL, NULL);
    if (s_connected && s_trans == SER_TRANS_USB) {
        hal_usb_serial_close();
    } else if (s_trans == SER_TRANS_BLE && s_ble_connecting && !s_connected) {
        hal_bt_disconnect();
    }
    log_session_end();
    if (s_rx_mtx && xSemaphoreTake(s_rx_mtx, pdMS_TO_TICKS(50)) == pdTRUE) {
        s_rx_len = 0;
        xSemaphoreGive(s_rx_mtx);
    }
    free(s_lines);
    s_lines = NULL;
    for (int i = 0; i < TERM_MAX_VIS_ROWS; i++) s_row_lbl[i] = NULL;
    s_connected = false;
    s_ble_connecting = false;
    s_user_disconnected = false;
    s_next_reconn_us = 0;
    s_last_peer_bat  = -1;
    s_trans = SER_TRANS_USB;
    s_term_pane = s_tx_bar = s_tx_ta = NULL;
}
