#include "core/rex_client.h"

#include <ctype.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mbedtls/base64.h"

static const char *TAG = "rex_client";

#define REX_CTRL_RAW_CAP   (196 * 1024)
#define REX_CTRL_MSG_CAP   (196 * 1024)
#define REX_DATA_RAW_CAP   (96 * 1024)
#define REX_DATA_MSG_CAP   (96 * 1024)
#define REX_HOLD_CAP       (64 * 1024)
#define REX_BLOB_ACCUM_CAP (96 * 1024)
#define REX_INPUT_Q_CAP    2048
#define REX_CMD_Q_CAP      8
#define REX_PENDING_MAX    16
#define REX_FORMAT_DELAY_MS 280

/* Shell wrapper to locate `rex` even on macOS non-interactive SSH minimal PATH */
static const char *k_rex_dial_cmd =
    "sh -c '"
    "for p in \"$(command -v rex 2>/dev/null)\" "
    "\"$HOME/Library/Application Support/com.superlogical.rex/RexServer/Versions/Current/Rex Server.app/Contents/MacOS/rex\" "
    "\"/Applications/Rex.app/Contents/MacOS/rex\" "
    "/opt/homebrew/bin/rex /usr/local/bin/rex \"$HOME/.local/bin/rex\"; do "
    "if [ -n \"$p\" ] && [ -x \"$p\" ]; then exec \"$p\" __internal dial-stdio; fi; "
    "done; echo REX_NOT_FOUND >&2; exit 127'";

typedef enum {
    REX_REQ_NONE = 0,
    REX_REQ_BOOTSTRAP,
    REX_REQ_SESSION_LIST,
    REX_REQ_SESSION_ATTACH,
    REX_REQ_SESSION_VIEW,
    REX_REQ_SESSION_CREATE,
    REX_REQ_OWN_BLOCK,
    REX_REQ_RESIZE,
    REX_REQ_DATA_CONNECT,
    REX_REQ_TERM_FORMAT,
    REX_REQ_TERM_BLOB,
    REX_REQ_PROG_STATUS,
    REX_REQ_NEW_WINDOW,
    REX_REQ_NEW_SPLIT,
    REX_REQ_CLOSE_BLOCK,
    REX_REQ_IGNORE,
} rex_req_kind_t;

typedef struct {
    char           id[16];
    rex_req_kind_t kind;
    char           target_id[REX_ID_MAX];
    int            arg_int;
} rex_pending_req_t;

typedef struct {
    rex_cmd_type_t type;
    char           id1[REX_ID_MAX];
    char           id2[REX_ID_MAX];
} rex_cmd_item_t;

/* Lightweight RFC 6455 WebSocket client over a LIBSSH2 exec channel */
typedef struct {
    LIBSSH2_CHANNEL *ch;
    uint8_t         *raw;
    size_t           raw_len;
    size_t           raw_cap;
    uint8_t         *msg;
    size_t           msg_len;
    size_t           msg_cap;
    uint8_t          frag_op;
    bool             in_frag;
    bool             open;
} rex_ws_t;

typedef enum {
    DATA_PARSE_WAIT_SNAP = 0, /* Skipping initial GHOSTSNP until first ESC_rex1;<nonce>; */
    DATA_PARSE_LIVE,          /* Passing VT bytes through while stripping ESC_rex1;<nonce>;...ESC\ */
    DATA_PARSE_IN_APC,        /* Inside matched rex1;<nonce>;... waiting for ST (ESC \) */
} rex_data_parse_t;

struct rex_client {
    LIBSSH2_SESSION  *ssh;
    rex_callbacks_t   cbs;
    SemaphoreHandle_t mtx;

    rex_ws_t          ctrl;
    rex_ws_t          data;
    bool              data_welcomed;
    uint64_t          data_nonce;
    char              apc_prefix[48]; /* "\x1b_rex1;<nonce>;" */
    size_t            apc_prefix_len;

    /* Streaming APC & GHOSTSNP parser state */
    rex_data_parse_t  dparse;
    size_t            apc_match;
    bool              apc_prev_esc;
    char              apc_buf[1024];
    size_t            apc_len;

    /* Staging buffer to hold live stream bytes until initial VT format completes */
    bool              awaiting_format;
    bool              draining_for_format;
    bool              live_hold_overflow;
    uint8_t          *live_hold;
    size_t            live_hold_len;
    size_t            live_hold_cap;

    /* Multi-chunk blob_read accumulation buffer (PSRAM) */
    char             *blob_accum;
    size_t            blob_accum_len;
    size_t            blob_accum_cap;
    int               blob_id;
    int               blob_next_off;
    bool              blob_sought_mid;

    /* Owner-claim + post-resize format synchronization */
    bool              claiming_owner;
    TickType_t        claim_start_tick;
    bool              format_scheduled;
    bool              format_after_snap; /* Wait until GHOSTSNP finishes before format(vt) */
    TickType_t        format_due_tick;
    uint32_t          format_gen;        /* Incremented on every format(vt) to drop stale replies */
    bool              data_connecting;
    TickType_t        data_retry_tick;
    int               remote_cols;
    int               remote_rows;

    /* Control protocol state */
    uint32_t          next_req_id;
    int64_t           view_rev;
    uint32_t          data_gen;       /* Incremented each block switch to ignore stale responses */
    TickType_t        last_ping_tick;
    char              reconnect_token[64];
    rex_pending_req_t pending[REX_PENDING_MAX];

    /* Terminal geometry */
    int               cols;
    int               rows;
    bool              resize_dirty;

    /* Current Rex state (mirrored to UI under mtx) */
    rex_snapshot_t    snap;

    /* Queued input & commands from UI (under mtx) */
    uint8_t           in_q[REX_INPUT_Q_CAP];
    size_t            in_q_len;
    rex_cmd_item_t    cmd_q[REX_CMD_Q_CAP];
    int               cmd_q_cnt;
};

/* ==================== HELPERS ==================== */
static void *psram_alloc(size_t sz)
{
    void *p = heap_caps_malloc(sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p) p = malloc(sz);
    return p;
}

static void emit_rx_str(rex_client_t *c, const char *s)
{
    if (c && c->cbs.on_rx && s && s[0]) {
        c->cbs.on_rx((const uint8_t *)s, strlen(s), c->cbs.ctx);
    }
}

static void emit_toast(rex_client_t *c, const char *s)
{
    if (c && c->cbs.on_toast && s && s[0]) {
        c->cbs.on_toast(s, c->cbs.ctx);
    }
}

static void notify_state(rex_client_t *c)
{
    if (c && c->cbs.on_state_changed) {
        c->cbs.on_state_changed(c->cbs.ctx);
    }
}

static void copy_jstr(const cJSON *obj, const char *key, char *dst, size_t dst_sz)
{
    if (!dst || dst_sz == 0) return;
    dst[0] = '\0';
    if (!obj) return;
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (cJSON_IsString(it) && it->valuestring) {
        snprintf(dst, dst_sz, "%s", it->valuestring);
    }
}

static int b64url_decode(const char *in, uint8_t *out, size_t out_cap)
{
    if (!in || !out) return -1;
    size_t len = strlen(in);
    if (len == 0 || len > 128) return -1;
    char std[140];
    for (size_t i = 0; i < len; i++) {
        char ch = in[i];
        if (ch == '-') std[i] = '+';
        else if (ch == '_') std[i] = '/';
        else std[i] = ch;
    }
    while (len % 4 != 0) std[len++] = '=';
    std[len] = '\0';
    size_t olen = 0;
    if (mbedtls_base64_decode(out, out_cap, &olen, (const unsigned char *)std, len) != 0) {
        return -1;
    }
    return (int)olen;
}

/* ==================== LIBSSH2 + RFC 6455 WEBSOCKET TRANSPORT ==================== */
static bool ssh_write_all(LIBSSH2_CHANNEL *ch, const uint8_t *buf, size_t len,
                          int timeout_ms, volatile bool *running)
{
    size_t sent = 0;
    TickType_t start = xTaskGetTickCount();
    while (sent < len && (!running || *running)) {
        ssize_t wr = libssh2_channel_write(ch, (const char *)(buf + sent), len - sent);
        if (wr > 0) {
            sent += (size_t)wr;
        } else if (wr == LIBSSH2_ERROR_EAGAIN) {
            if ((int)pdTICKS_TO_MS(xTaskGetTickCount() - start) > timeout_ms) return false;
            vTaskDelay(pdMS_TO_TICKS(5));
        } else {
            return false;
        }
    }
    return sent == len;
}

static bool ws_init(rex_ws_t *ws, size_t raw_cap, size_t msg_cap)
{
    memset(ws, 0, sizeof(*ws));
    ws->raw = psram_alloc(raw_cap);
    ws->msg = psram_alloc(msg_cap);
    if (!ws->raw || !ws->msg) {
        free(ws->raw); free(ws->msg);
        ws->raw = ws->msg = NULL;
        return false;
    }
    ws->raw_cap = raw_cap;
    ws->msg_cap = msg_cap;
    return true;
}

static void ws_close_channel(rex_ws_t *ws, bool send_close_frame)
{
    if (ws->ch) {
        if (send_close_frame && ws->open) {
            uint8_t mask[4];
            esp_fill_random(mask, sizeof(mask));
            uint8_t frame[8] = {
                0x88, 0x82, mask[0], mask[1], mask[2], mask[3],
                (uint8_t)(0x03 ^ mask[0]), (uint8_t)(0xE8 ^ mask[1]) /* 1000 Normal */
            };
            libssh2_channel_write(ws->ch, (const char *)frame, sizeof(frame));
            vTaskDelay(pdMS_TO_TICKS(10));
        }
        /* Non-blocking safe channel close */
        int tries = 0;
        while (libssh2_channel_close(ws->ch) == LIBSSH2_ERROR_EAGAIN && tries++ < 20) {
            vTaskDelay(pdMS_TO_TICKS(5));
        }
        tries = 0;
        while (libssh2_channel_free(ws->ch) == LIBSSH2_ERROR_EAGAIN && tries++ < 20) {
            vTaskDelay(pdMS_TO_TICKS(5));
        }
        ws->ch = NULL;
    }
    ws->raw_len = 0;
    ws->msg_len = 0;
    ws->in_frag = false;
    ws->open    = false;
}

static void ws_free(rex_ws_t *ws)
{
    ws_close_channel(ws, true);
    free(ws->raw); ws->raw = NULL;
    free(ws->msg); ws->msg = NULL;
}

static bool ws_open(rex_ws_t *ws, LIBSSH2_SESSION *ssh, const char *path,
                    const char *subproto, volatile bool *running, char *err_out, size_t err_sz)
{
    ws_close_channel(ws, false);
    if (err_out && err_sz) err_out[0] = '\0';

    TickType_t t0 = xTaskGetTickCount();
    LIBSSH2_CHANNEL *ch = NULL;
    while ((!running || *running)) {
        ch = libssh2_channel_open_session(ssh);
        if (ch) break;
        if (libssh2_session_last_errno(ssh) != LIBSSH2_ERROR_EAGAIN) break;
        if (pdTICKS_TO_MS(xTaskGetTickCount() - t0) > 8000) break;
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    if (!ch) {
        if (err_out) snprintf(err_out, err_sz, "SSH channel open failed");
        return false;
    }

    int rc = LIBSSH2_ERROR_EAGAIN;
    t0 = xTaskGetTickCount();
    while ((!running || *running)) {
        rc = libssh2_channel_exec(ch, k_rex_dial_cmd);
        if (rc != LIBSSH2_ERROR_EAGAIN) break;
        if (pdTICKS_TO_MS(xTaskGetTickCount() - t0) > 8000) break;
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    if (rc != 0) {
        if (err_out) snprintf(err_out, err_sz, "SSH exec dial-stdio failed (%d)", rc);
        ws->ch = ch;
        ws_close_channel(ws, false);
        return false;
    }

    uint8_t rnd[16];
    esp_fill_random(rnd, sizeof(rnd));
    unsigned char key_b64[32] = {0};
    size_t key_len = 0;
    mbedtls_base64_encode(key_b64, sizeof(key_b64), &key_len, rnd, sizeof(rnd));

    char req[384];
    int rn = snprintf(req, sizeof(req),
                      "GET %s HTTP/1.1\r\n"
                      "Host: localhost\r\n"
                      "Upgrade: websocket\r\n"
                      "Connection: Upgrade\r\n"
                      "Sec-WebSocket-Key: %s\r\n"
                      "Sec-WebSocket-Version: 13\r\n"
                      "Sec-WebSocket-Protocol: %s\r\n\r\n",
                      path, (const char *)key_b64, subproto);
    if (rn <= 0 || !ssh_write_all(ch, (const uint8_t *)req, (size_t)rn, 8000, running)) {
        if (err_out) snprintf(err_out, err_sz, "WebSocket request write failed");
        ws->ch = ch;
        ws_close_channel(ws, false);
        return false;
    }

    /* Read HTTP 101 response header; any trailing bytes stay in ws->raw */
    ws->ch      = ch;
    ws->raw_len = 0;
    t0 = xTaskGetTickCount();
    size_t hdr_end = 0;
    char stderr_buf[160] = {0};
    size_t stderr_len = 0;

    while ((!running || *running)) {
        ssize_t se = libssh2_channel_read_stderr(ch, stderr_buf + stderr_len,
                                                 sizeof(stderr_buf) - 1 - stderr_len);
        if (se > 0) {
            stderr_len += (size_t)se;
            stderr_buf[stderr_len] = '\0';
        }
        size_t avail = ws->raw_cap - ws->raw_len;
        if (avail > 1024) avail = 1024;
        ssize_t rd = libssh2_channel_read(ch, (char *)(ws->raw + ws->raw_len), avail);
        if (rd > 0) {
            ws->raw_len += (size_t)rd;
            for (size_t i = 3; i < ws->raw_len; i++) {
                if (ws->raw[i - 3] == '\r' && ws->raw[i - 2] == '\n' &&
                    ws->raw[i - 1] == '\r' && ws->raw[i] == '\n') {
                    hdr_end = i + 1;
                    break;
                }
            }
            if (hdr_end > 0) break;
        } else if (rd == LIBSSH2_ERROR_EAGAIN) {
            if (libssh2_channel_eof(ch)) break;
            if (pdTICKS_TO_MS(xTaskGetTickCount() - t0) > 10000) break;
            vTaskDelay(pdMS_TO_TICKS(10));
        } else {
            break;
        }
    }

    if (hdr_end == 0) {
        if (err_out) {
            if (strstr(stderr_buf, "REX_NOT_FOUND")) {
                snprintf(err_out, err_sz, "Rex not found on remote host");
            } else if (stderr_len > 0) {
                snprintf(err_out, err_sz, "Rex error: %.100s", stderr_buf);
            } else {
                snprintf(err_out, err_sz, "Rex WebSocket handshake timeout");
            }
        }
        ws_close_channel(ws, false);
        return false;
    }

    /* Check HTTP/1.1 101 Switching Protocols */
    if (hdr_end < 12 || memcmp(ws->raw, "HTTP/1.1 101", 12) != 0) {
        char line[96] = {0};
        size_t ll = hdr_end < sizeof(line) - 1 ? hdr_end : sizeof(line) - 1;
        memcpy(line, ws->raw, ll);
        char *cr = strpbrk(line, "\r\n");
        if (cr) *cr = '\0';
        if (err_out) snprintf(err_out, err_sz, "Rex WS rejected: %.72s", line);
        ws_close_channel(ws, false);
        return false;
    }

    /* Preserve any frame bytes that arrived immediately after HTTP header */
    size_t rem = ws->raw_len - hdr_end;
    if (rem > 0) memmove(ws->raw, ws->raw + hdr_end, rem);
    ws->raw_len = rem;
    ws->open    = true;
    return true;
}

static bool ws_send_frame(rex_ws_t *ws, uint8_t opcode, const uint8_t *payload, size_t len,
                          volatile bool *running)
{
    if (!ws || !ws->open || !ws->ch) return false;
    uint8_t hdr[14];
    size_t hlen = 0;
    hdr[hlen++] = (uint8_t)(0x80U | (opcode & 0x0FU));
    if (len < 126) {
        hdr[hlen++] = (uint8_t)(0x80U | len);
    } else if (len < 65536) {
        hdr[hlen++] = 0x80U | 126U;
        hdr[hlen++] = (uint8_t)((len >> 8) & 0xFF);
        hdr[hlen++] = (uint8_t)(len & 0xFF);
    } else {
        hdr[hlen++] = 0x80U | 127U;
        uint64_t l64 = (uint64_t)len;
        for (int i = 7; i >= 0; i--) hdr[hlen++] = (uint8_t)((l64 >> (i * 8)) & 0xFF);
    }
    uint8_t mask[4];
    esp_fill_random(mask, sizeof(mask));
    memcpy(hdr + hlen, mask, 4);
    hlen += 4;

    if (!ssh_write_all(ws->ch, hdr, hlen, 5000, running)) {
        ws->open = false;
        return false;
    }
    if (len == 0) return true;

    /* Mask and write in 1 KiB chunks to avoid large heap allocs */
    uint8_t chunk[1024];
    size_t off = 0;
    while (off < len) {
        size_t n = len - off;
        if (n > sizeof(chunk)) n = sizeof(chunk);
        for (size_t i = 0; i < n; i++) {
            chunk[i] = payload[off + i] ^ mask[(off + i) & 3U];
        }
        if (!ssh_write_all(ws->ch, chunk, n, 5000, running)) {
            ws->open = false;
            return false;
        }
        off += n;
    }
    return true;
}

/* Pull available SSH bytes into ws->raw (non-blocking). Returns false if EOF/fatal error. */
static bool ws_pump_raw(rex_ws_t *ws)
{
    if (!ws || !ws->open || !ws->ch) return false;
    for (int iter = 0; iter < 8; iter++) {
        size_t avail = ws->raw_cap - ws->raw_len;
        if (avail == 0) break;
        if (avail > 8192) avail = 8192;
        ssize_t rd = libssh2_channel_read(ws->ch, (char *)(ws->raw + ws->raw_len), avail);
        if (rd > 0) {
            ws->raw_len += (size_t)rd;
        } else if (rd == LIBSSH2_ERROR_EAGAIN) {
            break;
        } else if (rd == 0) {
            if (libssh2_channel_eof(ws->ch)) {
                ws->open = false;
                return false;
            }
            break;
        } else {
            ws->open = false;
            return false;
        }
    }
    return true;
}

/* Try to pop one complete WebSocket message into ws->msg.
 * Returns: 1 = message ready (*out_op, ws->msg, ws->msg_len), 0 = need more bytes, -1 = closed/error */
static int ws_pop_msg(rex_ws_t *ws, uint8_t *out_op, volatile bool *running)
{
    if (!ws || !ws->open) return -1;
    while (ws->raw_len >= 2) {
        uint8_t b0 = ws->raw[0];
        uint8_t b1 = ws->raw[1];
        bool fin    = (b0 & 0x80U) != 0;
        uint8_t op  = (uint8_t)(b0 & 0x0FU);
        bool masked = (b1 & 0x80U) != 0;
        uint64_t plen = (uint64_t)(b1 & 0x7FU);
        size_t hdr = 2;
        if (plen == 126) {
            if (ws->raw_len < 4) return 0;
            plen = ((uint64_t)ws->raw[2] << 8) | ws->raw[3];
            hdr = 4;
        } else if (plen == 127) {
            if (ws->raw_len < 10) return 0;
            plen = 0;
            for (int i = 0; i < 8; i++) plen = (plen << 8) | ws->raw[2 + i];
            hdr = 10;
        }
        uint8_t mkey[4] = {0};
        if (masked) {
            if (ws->raw_len < hdr + 4) return 0;
            memcpy(mkey, ws->raw + hdr, 4);
            hdr += 4;
        }
        if (plen > ws->raw_cap - hdr) {
            ESP_LOGW(TAG, "WS frame too large (%" PRIu64 " > %u)", plen, (unsigned)ws->raw_cap);
            ws->open = false;
            return -1;
        }
        if (ws->raw_len < hdr + (size_t)plen) return 0;

        uint8_t *pdata = ws->raw + hdr;
        size_t   dlen  = (size_t)plen;
        if (masked) {
            for (size_t i = 0; i < dlen; i++) pdata[i] ^= mkey[i & 3U];
        }

        /* Handle control frames inline (can arrive between fragments per RFC 6455) */
        if (op == 0x09) { /* Ping -> reply Pong */
            uint8_t pbuf[125];
            size_t pn = dlen > sizeof(pbuf) ? sizeof(pbuf) : dlen;
            if (pn > 0) memcpy(pbuf, pdata, pn);
            size_t cons = hdr + dlen;
            if (ws->raw_len > cons) memmove(ws->raw, ws->raw + cons, ws->raw_len - cons);
            ws->raw_len -= cons;
            ws_send_frame(ws, 0x0A, pbuf, pn, running);
            continue;
        }
        if (op == 0x0A) { /* Pong -> ignore */
            size_t cons = hdr + dlen;
            if (ws->raw_len > cons) memmove(ws->raw, ws->raw + cons, ws->raw_len - cons);
            ws->raw_len -= cons;
            continue;
        }
        if (op == 0x08) { /* Close */
            if (dlen >= 2) {
                uint16_t code = (uint16_t)((pdata[0] << 8) | pdata[1]);
                ESP_LOGI(TAG, "WS peer closed code=%u reason='%.*s'",
                         (unsigned)code, (int)(dlen > 2 ? dlen - 2 : 0),
                         dlen > 2 ? (const char *)(pdata + 2) : "");
            }
            ws->open = false;
            return -1;
        }

        /* Data frame (text / binary / continuation) */
        if (op != 0x00) {
            ws->frag_op = op;
            ws->msg_len = 0;
            ws->in_frag = !fin;
        }
        if (ws->msg_len + dlen < ws->msg_cap) {
            if (dlen > 0) memcpy(ws->msg + ws->msg_len, pdata, dlen);
            ws->msg_len += dlen;
            ws->msg[ws->msg_len] = '\0';
        } else {
            ESP_LOGW(TAG, "WS message truncated at %u bytes", (unsigned)ws->msg_cap);
            size_t take = (ws->msg_cap - 1) - ws->msg_len;
            if (take > 0) {
                memcpy(ws->msg + ws->msg_len, pdata, take);
                ws->msg_len += take;
                ws->msg[ws->msg_len] = '\0';
            }
        }

        size_t cons = hdr + dlen;
        if (ws->raw_len > cons) memmove(ws->raw, ws->raw + cons, ws->raw_len - cons);
        ws->raw_len -= cons;

        if (fin) {
            ws->in_frag = false;
            if (out_op) *out_op = ws->frag_op;
            return 1;
        }
    }
    return 0;
}

/* ==================== CONTROL REQUEST HELPERS ==================== */
static bool send_ctrl_req(rex_client_t *c, rex_req_kind_t kind, const char *method,
                          cJSON *payload_owned, const char *target_id, int arg_int,
                          volatile bool *running)
{
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        if (payload_owned) cJSON_Delete(payload_owned);
        return false;
    }
    char id_s[16];
    snprintf(id_s, sizeof(id_s), "%lu", (unsigned long)(++c->next_req_id));
    cJSON_AddStringToObject(root, "type", "request");
    cJSON_AddStringToObject(root, "id", id_s);
    cJSON_AddStringToObject(root, "method", method);
    if (payload_owned) {
        cJSON_AddItemToObject(root, "payload", payload_owned);
    }
    char *txt = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!txt) return false;

    bool ok = ws_send_frame(&c->ctrl, 0x01, (const uint8_t *)txt, strlen(txt), running);
    free(txt);
    if (!ok) return false;

    if (kind != REX_REQ_IGNORE) {
        int slot = -1;
        for (int i = 0; i < REX_PENDING_MAX; i++) {
            if (c->pending[i].kind == REX_REQ_NONE) { slot = i; break; }
        }
        if (slot < 0) slot = 0; /* Evict oldest if full */
        snprintf(c->pending[slot].id, sizeof(c->pending[slot].id), "%s", id_s);
        c->pending[slot].kind = kind;
        snprintf(c->pending[slot].target_id, sizeof(c->pending[slot].target_id), "%s",
                 target_id ? target_id : "");
        c->pending[slot].arg_int = arg_int;
    }
    return true;
}

static bool send_block_method(rex_client_t *c, rex_req_kind_t kind, const char *method,
                              const char *sid, const char *bid, cJSON *args_owned,
                              int arg_int, volatile bool *running)
{
    cJSON *p = cJSON_CreateObject();
    if (!p) {
        if (args_owned) cJSON_Delete(args_owned);
        return false;
    }
    cJSON_AddStringToObject(p, "session_id", sid);
    cJSON_AddStringToObject(p, "block_id", bid);
    cJSON_AddItemToObject(p, "args", args_owned ? args_owned : cJSON_CreateObject());
    return send_ctrl_req(c, kind, method, p, bid, arg_int, running);
}

static void schedule_format_sync(rex_client_t *c, uint32_t delay_ms)
{
    if (c->dparse == DATA_PARSE_WAIT_SNAP || !c->data_welcomed) {
        /* Never run format(vt) while GHOSTSNP is still draining on /api/data,
         * otherwise stale pre-snapshot bytes will arrive AFTER format paints. */
        c->format_after_snap = true;
        c->format_scheduled  = false;
        return;
    }
    c->format_after_snap = false;
    c->format_scheduled  = true;
    c->format_due_tick   = xTaskGetTickCount() + pdMS_TO_TICKS(delay_ms);
}

static void send_terminal_resize(rex_client_t *c, volatile bool *running)
{
    if (!c->snap.session_id[0] || !c->snap.block_id[0]) {
        c->claiming_owner = false;
        return;
    }
    cJSON *rargs = cJSON_CreateObject();
    cJSON_AddNumberToObject(rargs, "columns", c->cols > 20 ? c->cols : 80);
    cJSON_AddNumberToObject(rargs, "rows", c->rows > 4 ? c->rows : 24);
    if (!send_block_method(c, REX_REQ_RESIZE, "com.superlogical.terminal.resize",
                           c->snap.session_id, c->snap.block_id, rargs,
                           (int)c->data_gen, running)) {
        c->claiming_owner = false;
    }
}

static void send_claim_and_resize(rex_client_t *c, volatile bool *running)
{
    if (!c->snap.session_id[0] || !c->snap.block_id[0]) return;

    c->claiming_owner   = true;
    c->claim_start_tick = xTaskGetTickCount();

    /* Step 1: session.own_block (mode: "take"); response chains into terminal.resize */
    cJSON *p = cJSON_CreateObject();
    cJSON_AddStringToObject(p, "session_id", c->snap.session_id);
    cJSON *arr = cJSON_AddArrayToObject(p, "block_ids");
    cJSON_AddItemToArray(arr, cJSON_CreateString(c->snap.block_id));
    cJSON_AddStringToObject(p, "mode", "take");
    if (!send_ctrl_req(c, REX_REQ_OWN_BLOCK, "session.own_block", p, c->snap.block_id,
                       (int)c->data_gen, running)) {
        c->claiming_owner = false;
    }
}

static void pump_data_ws(rex_client_t *c, volatile bool *running_flag);

static void request_format_vt(rex_client_t *c, volatile bool *running)
{
    if (!c->snap.session_id[0] || !c->snap.block_id[0]) return;
    /* Drain ALL already-queued /api/data bytes to EAGAIN BEFORE sending format(vt),
     * discarding them so pre-snapshot output never gets replayed out of live_hold. */
    if (c->data.open) {
        c->draining_for_format = true;
        for (int pass = 0; pass < 8 && c->data.open; pass++) {
            size_t before = c->data.raw_len;
            pump_data_ws(c, running);
            if (c->data.raw_len == before && before == 0) break;
        }
        c->draining_for_format = false;
    }
    c->format_scheduled   = false;
    c->format_gen++;
    c->blob_accum_len     = 0;
    c->blob_id            = 0;
    c->blob_next_off      = 0;
    c->blob_sought_mid    = false;
    c->live_hold_len      = 0;
    c->live_hold_overflow = false;
    cJSON *args = cJSON_CreateObject();
    cJSON_AddStringToObject(args, "format", "vt");
    cJSON_AddBoolToObject(args, "extra_cursor", true);
    cJSON_AddBoolToObject(args, "extra_style", true);
    cJSON_AddBoolToObject(args, "extra_modes", true);
    /* Keep initial format reply small (16 KiB): fast for small panes, and avoids
     * downloading 98 KiB of ancient scrollback just to read id/total on huge panes. */
    cJSON_AddNumberToObject(args, "max_bytes", 16384);
    c->awaiting_format = true;
    send_block_method(c, REX_REQ_TERM_FORMAT, "com.superlogical.terminal.format",
                      c->snap.session_id, c->snap.block_id, args, (int)c->format_gen, running);
}

static void request_prog_status(rex_client_t *c, volatile bool *running)
{
    if (!c->snap.session_id[0] || !c->snap.block_id[0]) return;
    send_block_method(c, REX_REQ_PROG_STATUS, "com.superlogical.terminal.program_status",
                      c->snap.session_id, c->snap.block_id, cJSON_CreateObject(),
                      (int)c->data_gen, running);
}

static void request_data_connect(rex_client_t *c, volatile bool *running)
{
    if (!c->snap.session_id[0] || !c->snap.block_id[0]) return;
    ws_close_channel(&c->data, true);
    c->data_welcomed   = false;
    c->data_connecting = true;
    c->dparse          = DATA_PARSE_WAIT_SNAP;
    c->apc_match       = 0;
    c->apc_len         = 0;
    c->apc_prev_esc    = false;
    c->data_gen++;

    cJSON *p = cJSON_CreateObject();
    cJSON_AddStringToObject(p, "session_id", c->snap.session_id);
    cJSON_AddStringToObject(p, "block_id", c->snap.block_id);
    cJSON_AddStringToObject(p, "data_ref_id", "terminal");
    cJSON_AddStringToObject(p, "subprotocol", "rex.data.terminal.v1");
    if (!send_ctrl_req(c, REX_REQ_DATA_CONNECT, "data.connect", p, c->snap.block_id,
                       (int)c->data_gen, running)) {
        c->data_connecting = false;
        c->data_retry_tick = xTaskGetTickCount() + pdMS_TO_TICKS(2000);
    }
}

static void activate_block(rex_client_t *c, const char *block_id, volatile bool *running)
{
    if (!block_id || !block_id[0]) return;

    xSemaphoreTake(c->mtx, portMAX_DELAY);
    snprintf(c->snap.block_id, sizeof(c->snap.block_id), "%s", block_id);
    c->snap.block_label[0] = '\0';
    c->snap.window_id[0]   = '\0';
    c->snap.window_label[0] = '\0';
    c->snap.prog_state[0]  = '\0';
    c->snap.prog_title[0]  = '\0';
    c->snap.is_owner       = false;
    for (int i = 0; i < c->snap.block_count; i++) {
        if (strcmp(c->snap.blocks[i].id, block_id) == 0) {
            snprintf(c->snap.block_label, sizeof(c->snap.block_label), "%s", c->snap.blocks[i].label);
            snprintf(c->snap.window_id, sizeof(c->snap.window_id), "%s", c->snap.blocks[i].window_id);
            snprintf(c->snap.window_label, sizeof(c->snap.window_label), "%s", c->snap.blocks[i].window_label);
            snprintf(c->snap.prog_state, sizeof(c->snap.prog_state), "%s", c->snap.blocks[i].prog_state);
            snprintf(c->snap.prog_title, sizeof(c->snap.prog_title), "%s", c->snap.blocks[i].prog_title);
            break;
        }
    }
    xSemaphoreGive(c->mtx);
    notify_state(c);

    /* Open Data WS first (bumps data_gen), invalidate any in-flight format, hold live
     * bytes until post-resize format paints, then run own_block -> resize -> format(vt). */
    c->format_scheduled  = false;
    c->format_after_snap = true;
    c->format_gen++;
    c->awaiting_format   = true;
    c->live_hold_len     = 0;
    c->blob_accum_len    = 0;
    request_data_connect(c, running);
    send_claim_and_resize(c, running);
    request_prog_status(c, running);
}

/* ==================== VIEW / SESSION PARSERS ==================== */
static void parse_sessions_array(rex_client_t *c, const cJSON *arr)
{
    if (!cJSON_IsArray(arr)) return;
    xSemaphoreTake(c->mtx, portMAX_DELAY);
    c->snap.session_count = 0;
    const cJSON *it = NULL;
    cJSON_ArrayForEach(it, arr) {
        if (!cJSON_IsObject(it) || c->snap.session_count >= REX_MAX_SESSIONS) break;
        rex_session_info_t *s = &c->snap.sessions[c->snap.session_count];
        copy_jstr(it, "session_id", s->id, sizeof(s->id));
        copy_jstr(it, "label", s->label, sizeof(s->label));
        if (s->id[0]) c->snap.session_count++;
    }
    xSemaphoreGive(c->mtx);
}

/* Parse session.view object. Returns preferred terminal block_id in out_default_block. */
static void parse_session_view(rex_client_t *c, const cJSON *view,
                               char *out_default_block, size_t out_sz)
{
    if (out_default_block && out_sz) out_default_block[0] = '\0';
    if (!cJSON_IsObject(view)) return;

    const cJSON *rev = cJSON_GetObjectItemCaseSensitive(view, "revision");
    if (cJSON_IsNumber(rev)) {
        int64_t r = (int64_t)rev->valuedouble;
        if (r > c->view_rev) c->view_rev = r;
    }

    char active_win[REX_ID_MAX] = {0};
    copy_jstr(view, "active_window_id", active_win, sizeof(active_win));

    xSemaphoreTake(c->mtx, portMAX_DELAY);
    copy_jstr(view, "session_id", c->snap.session_id, sizeof(c->snap.session_id));
    copy_jstr(view, "label", c->snap.session_label, sizeof(c->snap.session_label));
    c->snap.window_count = 0;
    c->snap.block_count  = 0;

    char focused_in_active[REX_ID_MAX] = {0};
    char first_term_block[REX_ID_MAX]  = {0};

    const cJSON *wins = cJSON_GetObjectItemCaseSensitive(view, "windows");
    const cJSON *w = NULL;
    cJSON_ArrayForEach(w, wins) {
        if (!cJSON_IsObject(w)) continue;
        char wid[REX_ID_MAX] = {0}, wlbl[REX_LABEL_MAX] = {0}, fbid[REX_ID_MAX] = {0};
        copy_jstr(w, "window_id", wid, sizeof(wid));
        copy_jstr(w, "label", wlbl, sizeof(wlbl));
        copy_jstr(w, "focused_block_id", fbid, sizeof(fbid));

        if (c->snap.window_count < REX_MAX_WINDOWS && wid[0]) {
            rex_window_info_t *wi = &c->snap.windows[c->snap.window_count++];
            snprintf(wi->id, sizeof(wi->id), "%s", wid);
            snprintf(wi->label, sizeof(wi->label), "%s", wlbl);
            snprintf(wi->focused_block_id, sizeof(wi->focused_block_id), "%s", fbid);
        }
        if (active_win[0] && strcmp(wid, active_win) == 0 && fbid[0]) {
            snprintf(focused_in_active, sizeof(focused_in_active), "%s", fbid);
        }

        const cJSON *layers = cJSON_GetObjectItemCaseSensitive(w, "layers");
        const cJSON *ly = NULL;
        cJSON_ArrayForEach(ly, layers) {
            if (!cJSON_IsObject(ly)) continue;
            const cJSON *blocks = cJSON_GetObjectItemCaseSensitive(ly, "blocks");
            const cJSON *b = NULL;
            cJSON_ArrayForEach(b, blocks) {
                if (!cJSON_IsObject(b) || c->snap.block_count >= REX_MAX_BLOCKS) break;
                char creator[40] = {0};
                copy_jstr(b, "creator_name", creator, sizeof(creator));
                /* Only list terminal blocks as attachable panes */
                if (creator[0] && strcmp(creator, "com.superlogical.terminal") != 0) continue;

                rex_block_info_t *bi = &c->snap.blocks[c->snap.block_count];
                memset(bi, 0, sizeof(*bi));
                copy_jstr(b, "block_id", bi->id, sizeof(bi->id));
                if (!bi->id[0]) continue;
                snprintf(bi->window_id, sizeof(bi->window_id), "%s", wid);
                snprintf(bi->window_label, sizeof(bi->window_label), "%s", wlbl);
                copy_jstr(b, "label", bi->label, sizeof(bi->label));
                snprintf(bi->creator, sizeof(bi->creator), "%s", creator);
                copy_jstr(b, "owner", bi->owner, sizeof(bi->owner));
                c->snap.block_count++;

                if (!first_term_block[0]) {
                    snprintf(first_term_block, sizeof(first_term_block), "%s", bi->id);
                }
            }
        }
    }

    /* Update labels of currently selected block if it still exists */
    bool cur_still_exists = false;
    for (int i = 0; i < c->snap.block_count; i++) {
        if (strcmp(c->snap.blocks[i].id, c->snap.block_id) == 0) {
            cur_still_exists = true;
            snprintf(c->snap.block_label, sizeof(c->snap.block_label), "%s", c->snap.blocks[i].label);
            snprintf(c->snap.window_id, sizeof(c->snap.window_id), "%s", c->snap.blocks[i].window_id);
            snprintf(c->snap.window_label, sizeof(c->snap.window_label), "%s", c->snap.blocks[i].window_label);
            break;
        }
    }
    xSemaphoreGive(c->mtx);
    notify_state(c);

    if (out_default_block && out_sz) {
        if (focused_in_active[0]) {
            /* Verify focused_in_active is a terminal block */
            bool is_term = false;
            xSemaphoreTake(c->mtx, portMAX_DELAY);
            for (int i = 0; i < c->snap.block_count; i++) {
                if (strcmp(c->snap.blocks[i].id, focused_in_active) == 0) { is_term = true; break; }
            }
            xSemaphoreGive(c->mtx);
            if (is_term) {
                snprintf(out_default_block, out_sz, "%s", focused_in_active);
                return;
            }
        }
        if (first_term_block[0]) {
            snprintf(out_default_block, out_sz, "%s", first_term_block);
        } else if (!cur_still_exists) {
            out_default_block[0] = '\0';
        }
    }
}

/* ==================== DATA STREAM PARSING ==================== */
static void flush_live_vt(rex_client_t *c, const uint8_t *buf, size_t len)
{
    if (!buf || len == 0) return;
    if (c->draining_for_format) return;
    if (c->awaiting_format) {
        /* If format hasn't even been sent yet (waiting on debounce), drop pre-format bytes */
        if (c->format_scheduled || c->format_after_snap) return;
        size_t avail = c->live_hold_cap - c->live_hold_len;
        if (len > avail) {
            c->live_hold_overflow = true;
            return;
        }
        memcpy(c->live_hold + c->live_hold_len, buf, len);
        c->live_hold_len += len;
    } else if (c->cbs.on_rx) {
        c->cbs.on_rx(buf, len, c->cbs.ctx);
    }
}

static void handle_rex_apc(rex_client_t *c, const char *json_str, bool live_stream)
{
    cJSON *obj = cJSON_Parse(json_str);
    if (!obj) return;
    const cJSON *tp = cJSON_GetObjectItemCaseSensitive(obj, "type");
    if (cJSON_IsString(tp) && tp->valuestring) {
        if (strcmp(tp->valuestring, "resize") == 0) {
            const cJSON *cj = cJSON_GetObjectItemCaseSensitive(obj, "cols");
            const cJSON *rj = cJSON_GetObjectItemCaseSensitive(obj, "rows");
            char owner[REX_ID_MAX] = {0};
            copy_jstr(obj, "owner", owner, sizeof(owner));
            int nc = cJSON_IsNumber(cj) ? cj->valueint : 0;
            int nr = cJSON_IsNumber(rj) ? rj->valueint : 0;
            if (nc > 0) c->remote_cols = nc;
            if (nr > 0) c->remote_rows = nr;
            bool mine = (owner[0] && c->snap.client_id[0] && strcmp(owner, c->snap.client_id) == 0);
            ESP_LOGI(TAG, "Rex APC resize %dx%d owner=%s mine=%d live=%d",
                     nc, nr, owner[0] ? owner : "none", (int)mine, (int)live_stream);
            if (!live_stream) {
                /* GHOSTSNP just finished -> we are now at the live stream boundary */
                c->dparse = DATA_PARSE_LIVE;
                if (c->format_after_snap || mine) {
                    schedule_format_sync(c, REX_FORMAT_DELAY_MS);
                }
            } else if (mine) {
                /* Server resized/confirmed our ownership at this exact stream position;
                 * re-sync after SIGWINCH settles (even if dim_changed==false, e.g. same-size steal). */
                schedule_format_sync(c, REX_FORMAT_DELAY_MS);
            }
        } else if (strcmp(tp->valuestring, "child_exited") == 0) {
            const cJSON *ec = cJSON_GetObjectItemCaseSensitive(obj, "exit_code");
            char msg[64];
            snprintf(msg, sizeof(msg), "\r\n[Process exited: %d]\r\n",
                     cJSON_IsNumber(ec) ? ec->valueint : 0);
            flush_live_vt(c, (const uint8_t *)msg, strlen(msg));
        }
    }
    cJSON_Delete(obj);
}

static void feed_data_stream(rex_client_t *c, const uint8_t *buf, size_t len)
{
    uint8_t out_chunk[512];
    size_t  out_n = 0;

    for (size_t i = 0; i < len; i++) {
        uint8_t ch = buf[i];
        if (c->dparse == DATA_PARSE_WAIT_SNAP) {
            /* Scan GHOSTSNP binary snapshot until the exact ESC_rex1;<nonce>; marker */
            if (ch == (uint8_t)c->apc_prefix[c->apc_match]) {
                c->apc_match++;
                if (c->apc_match == c->apc_prefix_len) {
                    c->dparse       = DATA_PARSE_IN_APC;
                    c->apc_match    = 0;
                    c->apc_len      = 0;
                    c->apc_prev_esc = false;
                }
            } else {
                c->apc_match = (ch == (uint8_t)c->apc_prefix[0]) ? 1 : 0;
            }
            continue;
        }

        if (c->dparse == DATA_PARSE_IN_APC) {
            if (c->apc_prev_esc) {
                if (ch == '\\') {
                    /* Complete APC: ESC_rex1;<nonce>;<json>ESC\ */
                    c->apc_buf[c->apc_len] = '\0';
                    bool was_live = (c->remote_cols > 0);
                    c->dparse       = DATA_PARSE_LIVE;
                    handle_rex_apc(c, c->apc_buf, was_live);
                    c->apc_len      = 0;
                    c->apc_prev_esc = false;
                    c->apc_match    = 0;
                    continue;
                }
                if (c->apc_len + 1 < sizeof(c->apc_buf)) c->apc_buf[c->apc_len++] = 0x1B;
                c->apc_prev_esc = false;
            }
            if (ch == 0x1B) {
                c->apc_prev_esc = true;
            } else if (c->apc_len + 1 < sizeof(c->apc_buf)) {
                c->apc_buf[c->apc_len++] = (char)ch;
            }
            continue;
        }

        /* DATA_PARSE_LIVE: strip embedded ESC_rex1;<nonce>;...ESC\ while passing all VT bytes */
        if (ch == (uint8_t)c->apc_prefix[c->apc_match]) {
            c->apc_match++;
            if (c->apc_match == c->apc_prefix_len) {
                if (out_n > 0) { flush_live_vt(c, out_chunk, out_n); out_n = 0; }
                c->dparse       = DATA_PARSE_IN_APC;
                c->apc_match    = 0;
                c->apc_len      = 0;
                c->apc_prev_esc = false;
            }
            continue;
        }

        if (c->apc_match > 0) {
            /* Partial prefix didn't match -> flush those buffered prefix bytes as normal VT */
            if (out_n + c->apc_match >= sizeof(out_chunk)) {
                flush_live_vt(c, out_chunk, out_n);
                out_n = 0;
            }
            memcpy(out_chunk + out_n, c->apc_prefix, c->apc_match);
            out_n += c->apc_match;
            c->apc_match = 0;
            if (ch == (uint8_t)c->apc_prefix[0]) {
                c->apc_match = 1;
                continue;
            }
        }

        out_chunk[out_n++] = ch;
        if (out_n >= sizeof(out_chunk)) {
            flush_live_vt(c, out_chunk, out_n);
            out_n = 0;
        }
    }

    if (out_n > 0) flush_live_vt(c, out_chunk, out_n);
}

/* Ghostty's VT formatter terminates every row (including the last visible row)
 * with \r\n before the trailing cursor/style CSI trailer (e.g. \x1b[11;3H\x1b[0m).
 * Removing that single final \r\n prevents scrolling the bottom row up by 1 line. */
static void send_vt_snapshot_trimmed(rex_client_t *c, const char *p, size_t len)
{
    if (!c->cbs.on_rx || !p || len == 0) return;

    /* Find start of trailing CSI cursor/style/mode sequences at end of buffer */
    size_t tail_start = len;
    while (tail_start >= 3) {
        char fin = p[tail_start - 1];
        if (fin != 'H' && fin != 'f' && fin != 'm' && fin != 'h' && fin != 'l') break;
        size_t j = tail_start - 1;
        while (j > 0 && p[j - 1] != 0x1B) {
            unsigned char ch = (unsigned char)p[j - 1];
            if (ch < 0x20 || ch > 0x3F) break;
            j--;
        }
        if (j >= 1 && p[j - 1] == 0x1B && p[j] == '[') {
            tail_start = j - 1;
        } else {
            break;
        }
    }

    size_t body_end = tail_start;
    if (body_end >= 2 && p[body_end - 2] == '\r' && p[body_end - 1] == '\n') {
        body_end -= 2;
    } else if (body_end >= 1 && p[body_end - 1] == '\n') {
        body_end -= 1;
    }

    if (body_end > 0) {
        c->cbs.on_rx((const uint8_t *)p, body_end, c->cbs.ctx);
    }
    if (tail_start < len) {
        c->cbs.on_rx((const uint8_t *)(p + tail_start), len - tail_start, c->cbs.ctx);
    }
}

static void finish_format_and_flush(rex_client_t *c, const char *vt_text, bool sought_mid)
{
    /* CAN (0x18) aborts any partial escape sequence, ESC c (RIS) resets scrollback,
     * scroll_off, DECSTBM scroll region, alt-screen, and charset state cleanly. */
    emit_rx_str(c, "\x18\x1b" "c");
    size_t sent_len = 0;
    if (vt_text && vt_text[0]) {
        const char *p = vt_text;
        if (sought_mid) {
            /* Skip partial line/escape at seek boundary */
            const char *nl = strchr(p, '\n');
            if (nl && nl[1]) p = nl + 1;
        }
        if (p[0]) {
            sent_len = strlen(p);
            send_vt_snapshot_trimmed(c, p, sent_len);
        }
    }
    size_t held = c->live_hold_len;
    bool overflowed = c->live_hold_overflow;
    c->awaiting_format    = false;
    c->live_hold_overflow = false;
    if (overflowed) {
        /* Never replay a truncated mid-escape buffer; schedule a fresh clean sync */
        c->live_hold_len = 0;
        schedule_format_sync(c, REX_FORMAT_DELAY_MS);
    } else if (c->live_hold_len > 0 && c->cbs.on_rx) {
        c->cbs.on_rx(c->live_hold, c->live_hold_len, c->cbs.ctx);
        c->live_hold_len = 0;
    }
    ESP_LOGI(TAG, "Rex format painted (gen=%lu, vt=%u, held=%u, ovf=%d, mid=%d)",
             (unsigned long)c->format_gen, (unsigned)sent_len, (unsigned)held,
             (int)overflowed, (int)sought_mid);
}

/* ==================== CONTROL MESSAGE DISPATCH ==================== */
static void handle_ctrl_response(rex_client_t *c, const cJSON *msg, volatile bool *running)
{
    const cJSON *id_j = cJSON_GetObjectItemCaseSensitive(msg, "id");
    if (!cJSON_IsString(id_j) || !id_j->valuestring) return;

    rex_pending_req_t req = {0};
    for (int i = 0; i < REX_PENDING_MAX; i++) {
        if (c->pending[i].kind != REX_REQ_NONE &&
            strcmp(c->pending[i].id, id_j->valuestring) == 0) {
            req = c->pending[i];
            c->pending[i].kind = REX_REQ_NONE;
            break;
        }
    }
    if (req.kind == REX_REQ_NONE) return;

    const cJSON *err = cJSON_GetObjectItemCaseSensitive(msg, "error");
    const cJSON *pay = cJSON_GetObjectItemCaseSensitive(msg, "payload");
    if (cJSON_IsObject(err)) {
        char emsg[96] = {0};
        copy_jstr(err, "message", emsg, sizeof(emsg));
        ESP_LOGW(TAG, "Rex RPC kind=%d error: %s", (int)req.kind, emsg);
        if (req.kind == REX_REQ_OWN_BLOCK || req.kind == REX_REQ_RESIZE) {
            c->claiming_owner = false;
            if (c->awaiting_format) schedule_format_sync(c, 50);
        } else if (req.kind == REX_REQ_DATA_CONNECT) {
            c->data_connecting = false;
            c->data_retry_tick = xTaskGetTickCount() + pdMS_TO_TICKS(2000);
        } else if ((req.kind == REX_REQ_TERM_FORMAT || req.kind == REX_REQ_TERM_BLOB) &&
                   (uint32_t)req.arg_int == c->format_gen) {
            finish_format_and_flush(c, NULL, false);
        }
        return;
    }
    if (!cJSON_IsObject(pay)) return;

    switch (req.kind) {
    case REX_REQ_BOOTSTRAP: {
        const cJSON *aa = cJSON_GetObjectItemCaseSensitive(pay, "attach_all");
        if (cJSON_IsObject(aa)) {
            parse_sessions_array(c, cJSON_GetObjectItemCaseSensitive(aa, "sessions"));
        }
        const cJSON *sel = cJSON_GetObjectItemCaseSensitive(pay, "selected_session");
        const cJSON *view = cJSON_IsObject(sel) ? cJSON_GetObjectItemCaseSensitive(sel, "view") : NULL;
        if (cJSON_IsObject(view)) {
            char def_bid[REX_ID_MAX] = {0};
            parse_session_view(c, view, def_bid, sizeof(def_bid));
            if (def_bid[0]) {
                activate_block(c, def_bid, running);
            } else if (c->snap.session_id[0]) {
                /* Session exists but has no terminal window -> create one */
                cJSON *np = cJSON_CreateObject();
                cJSON_AddStringToObject(np, "session_id", c->snap.session_id);
                cJSON *ly = cJSON_AddObjectToObject(np, "layout");
                cJSON *bk = cJSON_AddObjectToObject(ly, "block");
                cJSON_AddStringToObject(bk, "flavor", "com.superlogical.terminal.shell");
                cJSON_AddBoolToObject(np, "focus", true);
                send_ctrl_req(c, REX_REQ_NEW_WINDOW, "session.new_window", np, NULL, 0, running);
            }
        } else {
            /* No session exists on server -> create a fresh shell session */
            cJSON *cp = cJSON_CreateObject();
            cJSON_AddStringToObject(cp, "label", "gadget3000");
            cJSON *iw = cJSON_AddArrayToObject(cp, "initial_windows");
            cJSON *w0 = cJSON_CreateObject();
            cJSON *ly = cJSON_AddObjectToObject(w0, "layout");
            cJSON *bk = cJSON_AddObjectToObject(ly, "block");
            cJSON_AddStringToObject(bk, "flavor", "com.superlogical.terminal.shell");
            cJSON_AddItemToArray(iw, w0);
            send_ctrl_req(c, REX_REQ_SESSION_CREATE, "session.create", cp, NULL, 0, running);
        }
        break;
    }

    case REX_REQ_SESSION_CREATE: {
        char sid[REX_ID_MAX] = {0};
        copy_jstr(pay, "session_id", sid, sizeof(sid));
        if (sid[0]) {
            cJSON *ap = cJSON_CreateObject();
            cJSON_AddStringToObject(ap, "session_id", sid);
            send_ctrl_req(c, REX_REQ_SESSION_ATTACH, "session.attach", ap, sid, 0, running);
            send_ctrl_req(c, REX_REQ_SESSION_LIST, "session.list", NULL, NULL, 0, running);
        }
        break;
    }

    case REX_REQ_SESSION_LIST: {
        parse_sessions_array(c, cJSON_GetObjectItemCaseSensitive(pay, "sessions"));
        notify_state(c);
        break;
    }

    case REX_REQ_SESSION_ATTACH: {
        const cJSON *view = cJSON_GetObjectItemCaseSensitive(pay, "view");
        if (!cJSON_IsObject(view)) view = pay;
        c->view_rev = 0;
        char def_bid[REX_ID_MAX] = {0};
        parse_session_view(c, view, def_bid, sizeof(def_bid));
        if (def_bid[0]) {
            activate_block(c, def_bid, running);
        }
        break;
    }

    case REX_REQ_SESSION_VIEW: {
        char def_bid[REX_ID_MAX] = {0};
        parse_session_view(c, pay, def_bid, sizeof(def_bid));
        /* If our current block was closed, automatically move to another block if available */
        bool cur_ok = false;
        xSemaphoreTake(c->mtx, portMAX_DELAY);
        for (int i = 0; i < c->snap.block_count; i++) {
            if (strcmp(c->snap.blocks[i].id, c->snap.block_id) == 0) { cur_ok = true; break; }
        }
        xSemaphoreGive(c->mtx);
        if (!cur_ok && def_bid[0]) {
            activate_block(c, def_bid, running);
        }
        break;
    }

    case REX_REQ_OWN_BLOCK: {
        if ((uint32_t)req.arg_int != c->data_gen) break;
        xSemaphoreTake(c->mtx, portMAX_DELAY);
        c->snap.is_owner = true;
        xSemaphoreGive(c->mtx);
        notify_state(c);
        /* Step 2 of claim chain: now that we are confirmed owner, apply our dimensions */
        send_terminal_resize(c, running);
        break;
    }

    case REX_REQ_RESIZE: {
        if ((uint32_t)req.arg_int != c->data_gen) break;
        c->claiming_owner = false;
        /* Server resized PTY & sent SIGWINCH; re-sync full VT screen after app redraws */
        schedule_format_sync(c, REX_FORMAT_DELAY_MS);
        break;
    }

    case REX_REQ_DATA_CONNECT: {
        if ((uint32_t)req.arg_int != c->data_gen) break; /* Stale switch */
        c->data_connecting = false;
        char tkt_str[64] = {0};
        copy_jstr(pay, "ticket", tkt_str, sizeof(tkt_str));
        uint8_t tkt[24] = {0};
        int tlen = b64url_decode(tkt_str, tkt, sizeof(tkt));
        if (tlen != 16) {
            ESP_LOGW(TAG, "Invalid data ticket len=%d", tlen);
            c->data_retry_tick = xTaskGetTickCount() + pdMS_TO_TICKS(2000);
            break;
        }
        char derr[96] = {0};
        if (!ws_open(&c->data, c->ssh, "/api/data", "rex.data.terminal.v1",
                     running, derr, sizeof(derr))) {
            ESP_LOGW(TAG, "Data WS open failed: %s", derr);
            c->data_retry_tick = xTaskGetTickCount() + pdMS_TO_TICKS(2000);
            emit_toast(c, "Rex stream failed");
            break;
        }
        uint8_t hello[17];
        hello[0] = 0x01;
        memcpy(hello + 1, tkt, 16);
        if (!ws_send_frame(&c->data, 0x02, hello, sizeof(hello), running)) {
            ws_close_channel(&c->data, false);
            c->data_retry_tick = xTaskGetTickCount() + pdMS_TO_TICKS(2000);
        }
        break;
    }

    case REX_REQ_TERM_FORMAT: {
        if ((uint32_t)req.arg_int != c->format_gen) break; /* Drop stale format! */
        const cJSON *id_num = cJSON_GetObjectItemCaseSensitive(pay, "id");
        const cJSON *tot    = cJSON_GetObjectItemCaseSensitive(pay, "total");
        const cJSON *cnt    = cJSON_GetObjectItemCaseSensitive(pay, "content");
        const char  *ctext  = cJSON_IsString(cnt) ? cnt->valuestring : "";
        size_t clen         = strlen(ctext);
        int total_bytes     = cJSON_IsNumber(tot) ? tot->valueint : (int)clen;

        if (cJSON_IsNumber(id_num) && total_bytes > (int)clen) {
            /* Large scrollback: jump directly to bottom ~24 KiB via blob_read */
            int offset = total_bytes > 24576 ? (total_bytes - 24576) : 0;
            c->blob_accum_len  = 0;
            c->blob_id         = id_num->valueint;
            c->blob_next_off   = offset;
            c->blob_sought_mid = (offset > 0);
            cJSON *bargs = cJSON_CreateObject();
            cJSON_AddNumberToObject(bargs, "id", c->blob_id);
            cJSON_AddNumberToObject(bargs, "offset", offset);
            cJSON_AddNumberToObject(bargs, "max_bytes", 98304);
            send_block_method(c, REX_REQ_TERM_BLOB, "com.superlogical.terminal.blob_read",
                              c->snap.session_id, c->snap.block_id, bargs,
                              (int)c->format_gen, running);
        } else {
            finish_format_and_flush(c, ctext, false);
        }
        break;
    }

    case REX_REQ_TERM_BLOB: {
        if ((uint32_t)req.arg_int != c->format_gen) break; /* Drop stale blob_read! */
        const cJSON *dt  = cJSON_GetObjectItemCaseSensitive(pay, "data");
        const cJSON *eof = cJSON_GetObjectItemCaseSensitive(pay, "eof");
        const cJSON *tot = cJSON_GetObjectItemCaseSensitive(pay, "total");
        const char  *s   = cJSON_IsString(dt) ? dt->valuestring : "";
        size_t slen      = strlen(s);
        if (c->blob_accum && slen > 0 && c->blob_accum_len + 1 < c->blob_accum_cap) {
            size_t avail = c->blob_accum_cap - 1 - c->blob_accum_len;
            size_t take  = slen > avail ? avail : slen;
            if (take > 0) {
                memcpy(c->blob_accum + c->blob_accum_len, s, take);
                c->blob_accum_len += take;
                c->blob_accum[c->blob_accum_len] = '\0';
            }
        }
        c->blob_next_off += (int)slen;
        bool is_eof = cJSON_IsBool(eof) ? cJSON_IsTrue(eof)
                                        : (!cJSON_IsNumber(tot) || c->blob_next_off >= tot->valueint);
        if (!is_eof && slen > 0 && c->blob_accum && c->blob_accum_len + 1024 < c->blob_accum_cap) {
            cJSON *bargs = cJSON_CreateObject();
            cJSON_AddNumberToObject(bargs, "id", c->blob_id);
            cJSON_AddNumberToObject(bargs, "offset", c->blob_next_off);
            cJSON_AddNumberToObject(bargs, "max_bytes", 98304);
            send_block_method(c, REX_REQ_TERM_BLOB, "com.superlogical.terminal.blob_read",
                              c->snap.session_id, c->snap.block_id, bargs,
                              (int)c->format_gen, running);
        } else {
            finish_format_and_flush(c, c->blob_accum ? c->blob_accum : s, c->blob_sought_mid);
        }
        break;
    }

    case REX_REQ_PROG_STATUS: {
        if ((uint32_t)req.arg_int != c->data_gen) break;
        const cJSON *recs = cJSON_GetObjectItemCaseSensitive(pay, "records");
        char st_s[16] = {0}, ti_s[48] = {0};
        if (cJSON_IsArray(recs) && cJSON_GetArraySize(recs) > 0) {
            const cJSON *r0 = cJSON_GetArrayItem(recs, 0);
            if (cJSON_IsObject(r0)) {
                copy_jstr(r0, "state", st_s, sizeof(st_s));
                copy_jstr(r0, "title", ti_s, sizeof(ti_s));
            }
        }
        xSemaphoreTake(c->mtx, portMAX_DELAY);
        snprintf(c->snap.prog_state, sizeof(c->snap.prog_state), "%s", st_s);
        snprintf(c->snap.prog_title, sizeof(c->snap.prog_title), "%s", ti_s);
        xSemaphoreGive(c->mtx);
        notify_state(c);
        break;
    }

    case REX_REQ_NEW_WINDOW:
    case REX_REQ_NEW_SPLIT: {
        const cJSON *bids = cJSON_GetObjectItemCaseSensitive(pay, "block_ids");
        char new_bid[REX_ID_MAX] = {0};
        if (cJSON_IsArray(bids) && cJSON_GetArraySize(bids) > 0) {
            const cJSON *b0 = cJSON_GetArrayItem(bids, 0);
            if (cJSON_IsString(b0) && b0->valuestring) {
                snprintf(new_bid, sizeof(new_bid), "%s", b0->valuestring);
            }
        }
        /* Refresh view and immediately switch to the newly created terminal block */
        cJSON *vp = cJSON_CreateObject();
        cJSON_AddStringToObject(vp, "session_id", c->snap.session_id);
        send_ctrl_req(c, REX_REQ_SESSION_VIEW, "session.view", vp, NULL, 0, running);
        if (new_bid[0]) {
            activate_block(c, new_bid, running);
        }
        break;
    }

    case REX_REQ_CLOSE_BLOCK: {
        cJSON *vp = cJSON_CreateObject();
        cJSON_AddStringToObject(vp, "session_id", c->snap.session_id);
        send_ctrl_req(c, REX_REQ_SESSION_VIEW, "session.view", vp, NULL, 0, running);
        break;
    }

    default:
        break;
    }
}

static void handle_ctrl_event(rex_client_t *c, const cJSON *msg, volatile bool *running)
{
    const cJSON *outer = cJSON_GetObjectItemCaseSensitive(msg, "payload");
    if (!cJSON_IsObject(outer)) return;
    const cJSON *otype = cJSON_GetObjectItemCaseSensitive(outer, "type");
    const cJSON *opay  = cJSON_GetObjectItemCaseSensitive(outer, "payload");
    if (!cJSON_IsString(otype) || !otype->valuestring) return;

    if (strcmp(otype->valuestring, "session_created") == 0 ||
        strcmp(otype->valuestring, "session_destroyed") == 0) {
        send_ctrl_req(c, REX_REQ_SESSION_LIST, "session.list", NULL, NULL, 0, running);
        return;
    }

    if (strcmp(otype->valuestring, "session_event") != 0 || !cJSON_IsObject(opay)) return;
    char sid[REX_ID_MAX] = {0};
    copy_jstr(opay, "session_id", sid, sizeof(sid));
    if (!sid[0] || strcmp(sid, c->snap.session_id) != 0) return;

    const cJSON *ev = cJSON_GetObjectItemCaseSensitive(opay, "event");
    if (!cJSON_IsObject(ev)) return;
    const cJSON *etype = cJSON_GetObjectItemCaseSensitive(ev, "type");
    const cJSON *epay  = cJSON_GetObjectItemCaseSensitive(ev, "payload");
    if (!cJSON_IsString(etype) || !etype->valuestring) return;

    if (strcmp(etype->valuestring, "block_owner_changed") == 0 && cJSON_IsObject(epay)) {
        char bid[REX_ID_MAX] = {0}, owner[REX_ID_MAX] = {0};
        copy_jstr(epay, "block_id", bid, sizeof(bid));
        copy_jstr(epay, "owner", owner, sizeof(owner));
        if (bid[0] && strcmp(bid, c->snap.block_id) == 0) {
            bool mine = (owner[0] && strcmp(owner, c->snap.client_id) == 0);
            /* Per spec: if stolen by another client, DO NOT auto-reclaim; wait until user types */
            xSemaphoreTake(c->mtx, portMAX_DELAY);
            bool changed = (c->snap.is_owner != mine);
            c->snap.is_owner = mine;
            xSemaphoreGive(c->mtx);
            if (changed) {
                ESP_LOGI(TAG, "Block owner changed -> %s (mine=%d)", owner[0] ? owner : "none", (int)mine);
                notify_state(c);
            }
        }
        return;
    }

    if (strcmp(etype->valuestring, "session_view_changed") == 0 && cJSON_IsObject(epay)) {
        const cJSON *rev = cJSON_GetObjectItemCaseSensitive(epay, "revision");
        int64_t r = cJSON_IsNumber(rev) ? (int64_t)rev->valuedouble : 0;
        if (r > c->view_rev) {
            cJSON *vp = cJSON_CreateObject();
            cJSON_AddStringToObject(vp, "session_id", c->snap.session_id);
            send_ctrl_req(c, REX_REQ_SESSION_VIEW, "session.view", vp, NULL, 0, running);
        }
        return;
    }

    if (strcmp(etype->valuestring, "block_closed") == 0 && cJSON_IsObject(epay)) {
        cJSON *vp = cJSON_CreateObject();
        cJSON_AddStringToObject(vp, "session_id", c->snap.session_id);
        send_ctrl_req(c, REX_REQ_SESSION_VIEW, "session.view", vp, NULL, 0, running);
        return;
    }

    if (strcmp(etype->valuestring, "block_event") == 0 && cJSON_IsObject(epay)) {
        char bid[REX_ID_MAX] = {0}, ename[48] = {0};
        copy_jstr(epay, "block_id", bid, sizeof(bid));
        copy_jstr(epay, "name", ename, sizeof(ename));
        if (bid[0] && strcmp(bid, c->snap.block_id) == 0 &&
            strstr(ename, "program_status") != NULL) {
            request_prog_status(c, running);
        }
    }
}

static void process_ctrl_json(rex_client_t *c, const char *json_str, volatile bool *running)
{
    cJSON *msg = cJSON_Parse(json_str);
    if (!msg) return;
    const cJSON *tp = cJSON_GetObjectItemCaseSensitive(msg, "type");
    if (cJSON_IsString(tp) && tp->valuestring) {
        if (strcmp(tp->valuestring, "response") == 0) {
            handle_ctrl_response(c, msg, running);
        } else if (strcmp(tp->valuestring, "event") == 0) {
            handle_ctrl_event(c, msg, running);
        }
    }
    cJSON_Delete(msg);
}

/* ==================== PUBLIC API ==================== */
rex_client_t *rex_client_create(LIBSSH2_SESSION *ssh, const rex_callbacks_t *cbs, int cols, int rows)
{
    rex_client_t *c = calloc(1, sizeof(rex_client_t));
    if (!c) return NULL;
    c->ssh  = ssh;
    c->cols = cols > 20 ? cols : 80;
    c->rows = rows > 4  ? rows : 24;
    if (cbs) c->cbs = *cbs;
    c->mtx = xSemaphoreCreateMutex();
    c->live_hold = psram_alloc(REX_HOLD_CAP);
    c->live_hold_cap = c->live_hold ? REX_HOLD_CAP : 0;
    c->blob_accum = psram_alloc(REX_BLOB_ACCUM_CAP);
    c->blob_accum_cap = c->blob_accum ? REX_BLOB_ACCUM_CAP : 0;

    if (!c->mtx || !c->live_hold || !c->blob_accum ||
        !ws_init(&c->ctrl, REX_CTRL_RAW_CAP, REX_CTRL_MSG_CAP) ||
        !ws_init(&c->data, REX_DATA_RAW_CAP, REX_DATA_MSG_CAP)) {
        rex_client_destroy(c);
        return NULL;
    }
    return c;
}

void rex_client_destroy(rex_client_t *c)
{
    if (!c) return;
    ws_free(&c->data);
    ws_free(&c->ctrl);
    free(c->live_hold);
    free(c->blob_accum);
    if (c->mtx) vSemaphoreDelete(c->mtx);
    free(c);
}

bool rex_client_start(rex_client_t *c, volatile bool *running_flag)
{
    if (!c || !c->ssh) return false;
    libssh2_session_set_blocking(c->ssh, 0);

    emit_rx_str(c, "Opening Rex control channel...\r\n");
    char err[128] = {0};
    if (!ws_open(&c->ctrl, c->ssh, "/api/control", "rex.control.v1",
                 running_flag, err, sizeof(err))) {
        char msg[160];
        snprintf(msg, sizeof(msg), "%s\r\n", err[0] ? err : "Rex connect failed");
        emit_rx_str(c, msg);
        return false;
    }

    /* Send Control HELLO (<512 bytes, uncompressed) */
    const char *hello =
        "{\"type\":\"hello\",\"api_revision\":31,"
        "\"client\":{\"kind\":\"app\",\"platform\":\"other\",\"name\":\"Gadget3000\",\"version\":\"1.0\"}}";
    if (!ws_send_frame(&c->ctrl, 0x01, (const uint8_t *)hello, strlen(hello), running_flag)) {
        emit_rx_str(c, "Rex hello send failed\r\n");
        return false;
    }

    /* Wait up to 8s for WELCOME */
    TickType_t t0 = xTaskGetTickCount();
    bool got_welcome = false;
    while ((!running_flag || *running_flag) && c->ctrl.open) {
        if (!ws_pump_raw(&c->ctrl)) break;
        uint8_t op = 0;
        int r = ws_pop_msg(&c->ctrl, &op, running_flag);
        if (r > 0 && op == 0x01) {
            cJSON *w = cJSON_Parse((const char *)c->ctrl.msg);
            if (w) {
                const cJSON *tp = cJSON_GetObjectItemCaseSensitive(w, "type");
                if (cJSON_IsString(tp) && tp->valuestring && strcmp(tp->valuestring, "welcome") == 0) {
                    const cJSON *cl = cJSON_GetObjectItemCaseSensitive(w, "client");
                    if (cJSON_IsObject(cl)) {
                        xSemaphoreTake(c->mtx, portMAX_DELAY);
                        copy_jstr(cl, "id", c->snap.client_id, sizeof(c->snap.client_id));
                        xSemaphoreGive(c->mtx);
                        copy_jstr(cl, "reconnect_token", c->reconnect_token, sizeof(c->reconnect_token));
                    }
                    got_welcome = true;
                }
                cJSON_Delete(w);
            }
            if (got_welcome) break;
        } else if (r < 0) {
            break;
        }
        if (pdTICKS_TO_MS(xTaskGetTickCount() - t0) > 8000) break;
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    if (!got_welcome) {
        emit_rx_str(c, "Rex welcome timeout\r\n");
        return false;
    }

    xSemaphoreTake(c->mtx, portMAX_DELAY);
    c->snap.connected = true;
    xSemaphoreGive(c->mtx);
    c->last_ping_tick = xTaskGetTickCount();
    notify_state(c);

    /* Bootstrap sessions & attach to active session */
    cJSON *bp = cJSON_CreateObject();
    cJSON_AddStringToObject(bp, "event_scope", "all");
    if (!send_ctrl_req(c, REX_REQ_BOOTSTRAP, "session.bootstrap", bp, NULL, 0, running_flag)) {
        return false;
    }
    return true;
}

static void exec_queued_cmd(rex_client_t *c, const rex_cmd_item_t *cmd, volatile bool *running)
{
    switch (cmd->type) {
    case REX_CMD_SWITCH_SESSION: {
        if (!cmd->id1[0]) break;
        cJSON *ap = cJSON_CreateObject();
        cJSON_AddStringToObject(ap, "session_id", cmd->id1);
        send_ctrl_req(c, REX_REQ_SESSION_ATTACH, "session.attach", ap, cmd->id1, 0, running);
        break;
    }
    case REX_CMD_SWITCH_BLOCK: {
        if (cmd->id1[0]) activate_block(c, cmd->id1, running);
        break;
    }
    case REX_CMD_NEXT_BLOCK:
    case REX_CMD_PREV_BLOCK: {
        char next_id[REX_ID_MAX] = {0};
        xSemaphoreTake(c->mtx, portMAX_DELAY);
        int cnt = c->snap.block_count;
        if (cnt > 1) {
            int cur = 0;
            for (int i = 0; i < cnt; i++) {
                if (strcmp(c->snap.blocks[i].id, c->snap.block_id) == 0) { cur = i; break; }
            }
            int dst = (cmd->type == REX_CMD_NEXT_BLOCK) ? ((cur + 1) % cnt) : ((cur + cnt - 1) % cnt);
            snprintf(next_id, sizeof(next_id), "%s", c->snap.blocks[dst].id);
        }
        xSemaphoreGive(c->mtx);
        if (next_id[0]) activate_block(c, next_id, running);
        break;
    }
    case REX_CMD_NEW_WINDOW: {
        if (!c->snap.session_id[0]) break;
        cJSON *np = cJSON_CreateObject();
        cJSON_AddStringToObject(np, "session_id", c->snap.session_id);
        cJSON *ly = cJSON_AddObjectToObject(np, "layout");
        cJSON *bk = cJSON_AddObjectToObject(ly, "block");
        cJSON_AddStringToObject(bk, "flavor", "com.superlogical.terminal.shell");
        cJSON_AddBoolToObject(np, "focus", true);
        send_ctrl_req(c, REX_REQ_NEW_WINDOW, "session.new_window", np, NULL, 0, running);
        break;
    }
    case REX_CMD_NEW_SPLIT: {
        if (!c->snap.session_id[0] || !c->snap.block_id[0]) break;
        cJSON *np = cJSON_CreateObject();
        cJSON_AddStringToObject(np, "session_id", c->snap.session_id);
        cJSON_AddStringToObject(np, "anchor_id", c->snap.block_id);
        cJSON_AddStringToObject(np, "direction", "horizontal");
        cJSON_AddStringToObject(np, "side", "after");
        cJSON *ly = cJSON_AddObjectToObject(np, "layout");
        cJSON *bk = cJSON_AddObjectToObject(ly, "block");
        cJSON_AddStringToObject(bk, "flavor", "com.superlogical.terminal.shell");
        cJSON_AddBoolToObject(np, "focus", true);
        send_ctrl_req(c, REX_REQ_NEW_SPLIT, "session.new_split", np, NULL, 0, running);
        break;
    }
    case REX_CMD_CLOSE_BLOCK: {
        if (!c->snap.session_id[0] || !c->snap.block_id[0]) break;
        cJSON *cp = cJSON_CreateObject();
        cJSON_AddStringToObject(cp, "session_id", c->snap.session_id);
        cJSON_AddStringToObject(cp, "block_id", c->snap.block_id);
        send_ctrl_req(c, REX_REQ_CLOSE_BLOCK, "block.close", cp, NULL, 0, running);
        break;
    }
    case REX_CMD_CLAIM_OWNER: {
        send_claim_and_resize(c, running);
        break;
    }
    default:
        break;
    }
}

static void pump_data_ws(rex_client_t *c, volatile bool *running_flag)
{
    if (!c || !c->data.open) return;
    if (!ws_pump_raw(&c->data)) {
        ws_close_channel(&c->data, false);
        c->data_welcomed   = false;
        c->data_retry_tick = xTaskGetTickCount() + pdMS_TO_TICKS(1500);
        return;
    }
    for (int i = 0; i < 16 && c->data.open; i++) {
        uint8_t op = 0;
        int r = ws_pop_msg(&c->data, &op, running_flag);
        if (r < 0) {
            ws_close_channel(&c->data, false);
            c->data_welcomed   = false;
            c->data_retry_tick = xTaskGetTickCount() + pdMS_TO_TICKS(1500);
            break;
        }
        if (r == 0) break;
        if (op == 0x02) {
            if (!c->data_welcomed) {
                if (c->data.msg_len == 32 && c->data.msg[0] == 0x81) {
                    uint64_t nonce = 0;
                    for (int b = 0; b < 8; b++) {
                        nonce |= ((uint64_t)c->data.msg[24 + b]) << (b * 8);
                    }
                    c->data_nonce    = nonce;
                    c->data_welcomed = true;
                    c->dparse        = DATA_PARSE_WAIT_SNAP;
                    c->remote_cols   = 0;
                    c->remote_rows   = 0;
                    c->apc_match     = 0;
                    c->apc_prefix_len = (size_t)snprintf(
                        c->apc_prefix, sizeof(c->apc_prefix),
                        "\x1b_rex1;%" PRIu64 ";", nonce);
                    ESP_LOGI(TAG, "Rex data stream ready (nonce=%" PRIu64 ")", nonce);
                } else {
                    ESP_LOGW(TAG, "Rex data handshake rejected (len=%u, b0=0x%02x)",
                             (unsigned)c->data.msg_len,
                             c->data.msg_len > 0 ? c->data.msg[0] : 0);
                    ws_close_channel(&c->data, false);
                    c->data_retry_tick = xTaskGetTickCount() + pdMS_TO_TICKS(2000);
                }
            } else if (c->data.msg_len > 0) {
                feed_data_stream(c, c->data.msg, c->data.msg_len);
            }
        }
    }
}

bool rex_client_poll(rex_client_t *c, volatile bool *running_flag)
{
    if (!c || !c->ctrl.open) return false;

    /* 1. Pump and process Control WS messages */
    if (!ws_pump_raw(&c->ctrl)) return false;
    for (int i = 0; i < 8 && c->ctrl.open; i++) {
        uint8_t op = 0;
        int r = ws_pop_msg(&c->ctrl, &op, running_flag);
        if (r < 0) return false;
        if (r == 0) break;
        if (op == 0x01) {
            process_ctrl_json(c, (const char *)c->ctrl.msg, running_flag);
        }
    }

    /* 2. Pump Data WS frames; auto-reconnect if Data WS dropped while attached to a block */
    if (c->data.open) {
        pump_data_ws(c, running_flag);
    } else if (!c->data_connecting && c->snap.session_id[0] && c->snap.block_id[0] &&
               (int32_t)(xTaskGetTickCount() - c->data_retry_tick) >= 0) {
        ESP_LOGW(TAG, "Reconnecting dropped Rex data stream...");
        request_data_connect(c, running_flag);
        schedule_format_sync(c, REX_FORMAT_DELAY_MS);
    }

    /* 3. Execute queued UI commands & check scheduled post-resize format sync */
    rex_cmd_item_t cmd_local[REX_CMD_Q_CAP];
    int cmd_n = 0;
    uint8_t in_local[REX_INPUT_Q_CAP];
    size_t  in_n = 0;
    bool    do_resize = false;
    bool    is_owner_now = false;
    bool    has_queued_in = false;

    /* Safety timeout so claiming_owner can never stall input */
    if (c->claiming_owner && pdTICKS_TO_MS(xTaskGetTickCount() - c->claim_start_tick) > 1500) {
        c->claiming_owner = false;
    }

    xSemaphoreTake(c->mtx, portMAX_DELAY);
    if (c->cmd_q_cnt > 0) {
        cmd_n = c->cmd_q_cnt;
        memcpy(cmd_local, c->cmd_q, (size_t)cmd_n * sizeof(rex_cmd_item_t));
        c->cmd_q_cnt = 0;
    }
    is_owner_now  = c->snap.is_owner;
    has_queued_in = (c->in_q_len > 0);
    if (has_queued_in && is_owner_now && !c->claiming_owner) {
        in_n = c->in_q_len;
        memcpy(in_local, c->in_q, in_n);
        c->in_q_len = 0;
    }
    if (c->resize_dirty) {
        do_resize = true;
        c->resize_dirty = false;
    }
    xSemaphoreGive(c->mtx);

    for (int i = 0; i < cmd_n && c->ctrl.open; i++) {
        exec_queued_cmd(c, &cmd_local[i], running_flag);
    }

    /* 4. Apply local terminal geometry change (e.g. toggling Live/Line bar) only while owner */
    if (do_resize && is_owner_now && !c->claiming_owner &&
        c->snap.session_id[0] && c->snap.block_id[0]) {
        send_terminal_resize(c, running_flag);
    }

    /* 5. If user typed while owner was stolen, run own_block -> resize first;
     *    queued input flushes cleanly right after REX_REQ_RESIZE completes! */
    if (has_queued_in && !is_owner_now && !c->claiming_owner &&
        c->snap.session_id[0] && c->snap.block_id[0]) {
        ESP_LOGI(TAG, "Reclaiming Rex block owner on keypress");
        send_claim_and_resize(c, running_flag);
    }

    if (in_n > 0 && c->snap.session_id[0] && c->snap.block_id[0]) {
        /* Filter embedded NULs for JSON string safety */
        char *txt = malloc(in_n + 1);
        if (txt) {
            size_t o = 0;
            for (size_t i = 0; i < in_n; i++) {
                if (in_local[i] != 0) txt[o++] = (char)in_local[i];
            }
            txt[o] = '\0';
            if (o > 0) {
                cJSON *wargs = cJSON_CreateObject();
                cJSON_AddStringToObject(wargs, "data", txt);
                send_block_method(c, REX_REQ_IGNORE, "com.superlogical.terminal.write",
                                  c->snap.session_id, c->snap.block_id, wargs, 0, running_flag);
            }
            free(txt);
        }
    }

    /* 5b. Fire debounced post-resize VT format sync once SIGWINCH redraw has settled */
    if (c->format_scheduled && (int32_t)(xTaskGetTickCount() - c->format_due_tick) >= 0) {
        request_format_vt(c, running_flag);
    }

    /* 6. Periodic WebSocket ping (every 60s) on BOTH Control and Data channels */
    if (pdTICKS_TO_MS(xTaskGetTickCount() - c->last_ping_tick) >= 60000) {
        c->last_ping_tick = xTaskGetTickCount();
        ws_send_frame(&c->ctrl, 0x09, NULL, 0, running_flag);
        if (c->data.open && c->data_welcomed) {
            ws_send_frame(&c->data, 0x09, NULL, 0, running_flag);
        }
    }

    return c->ctrl.open;
}

void rex_client_get_snapshot(rex_client_t *c, rex_snapshot_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!c || !c->mtx) return;
    xSemaphoreTake(c->mtx, portMAX_DELAY);
    *out = c->snap;
    xSemaphoreGive(c->mtx);
}

bool rex_client_queue_input(rex_client_t *c, const uint8_t *data, size_t len)
{
    if (!c || !c->mtx || !data || len == 0) return false;
    bool ok = false;
    if (xSemaphoreTake(c->mtx, pdMS_TO_TICKS(20)) == pdTRUE) {
        if (c->snap.connected) {
            size_t avail = REX_INPUT_Q_CAP - c->in_q_len;
            if (len > avail) len = avail;
            if (len > 0) {
                memcpy(c->in_q + c->in_q_len, data, len);
                c->in_q_len += len;
                ok = true;
            }
        }
        xSemaphoreGive(c->mtx);
    }
    return ok;
}

void rex_client_queue_resize(rex_client_t *c, int cols, int rows)
{
    if (!c || !c->mtx) return;
    if (xSemaphoreTake(c->mtx, pdMS_TO_TICKS(20)) == pdTRUE) {
        c->cols = cols > 20 ? cols : 80;
        c->rows = rows > 4  ? rows : 24;
        c->resize_dirty = true;
        xSemaphoreGive(c->mtx);
    }
}

void rex_client_queue_cmd(rex_client_t *c, rex_cmd_type_t type,
                          const char *id1, const char *id2)
{
    if (!c || !c->mtx || type == REX_CMD_NONE) return;
    if (xSemaphoreTake(c->mtx, pdMS_TO_TICKS(20)) == pdTRUE) {
        if (c->cmd_q_cnt < REX_CMD_Q_CAP) {
            rex_cmd_item_t *it = &c->cmd_q[c->cmd_q_cnt++];
            memset(it, 0, sizeof(*it));
            it->type = type;
            if (id1) snprintf(it->id1, sizeof(it->id1), "%s", id1);
            if (id2) snprintf(it->id2, sizeof(it->id2), "%s", id2);
        }
        xSemaphoreGive(c->mtx);
    }
}
