/*
 * Lightweight Nextcloud notify_push (High Performance Backend) WebSocket client.
 *
 * Protocol:
 *   1. Discover WS endpoint via GET /ocs/v2.php/cloud/capabilities?format=json
 *      -> ocs.data.capabilities.notify_push.endpoints.websocket
 *   2. Connect RFC 6455 WebSocket over esp_tls (supports wss:// and ws://)
 *   3. Send username (text frame), then password/app-password (text frame)
 *   4. Expect "authenticated" text frame
 *   5. Listen for "notify_file" text frames -> invoke callback (caller checks
 *      remote_dir ETag via PROPFIND Depth:0 so unrelated folders are ignored).
 *
 * Power & resource safety:
 *   - Disconnects immediately & frees TLS session on HAL_PWR_SLEEP, ELF app
 *     execution, Wi-Fi disconnect, or auto_sync=false (zero sleep power penalty).
 *   - On wake / resume, reconnects and triggers one ETag check to catch missed edits.
 */

#include "core/nc_push.h"
#include "core/sys_state.h"
#include "apps/app_elf.h"
#include "hal/hal_power.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/select.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_tls.h"
#include "mbedtls/base64.h"

static const char *TAG = "g3k_nc_push";

#define PUSH_CAP_MAX_BYTES    (256 * 1024)
#define PUSH_PING_INTERVAL_US (45LL * 1000000LL)
#define PUSH_PONG_TIMEOUT_US  (15LL * 1000000LL)
#define PUSH_CAP_RETRY_US     (1800LL * 1000000LL) /* Retry capabilities discovery every 30 min if unavailable */

static TaskHandle_t     s_push_task    = NULL;
static g3k_nc_push_cb_t s_on_notify    = NULL;
static volatile const char *s_status   = "Off";

static void *push_alloc(size_t sz)
{
    void *p = heap_caps_calloc(1, sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p) p = calloc(1, sz);
    return p;
}

static bool push_should_run(g3k_nextcloud_state_t *out_nc, bool *out_paused)
{
    g3k_state_lock();
    g3k_nextcloud_state_t nc = g3k_state_get()->nextcloud;
    bool wifi_ok = g3k_state_is_online(g3k_state_get());
    bool sd_ok   = g3k_state_get()->sdcard.mounted;
    g3k_state_unlock();

    if (out_nc) *out_nc = nc;
    bool configured = nc.auto_sync && nc.url[0] && nc.username[0] && nc.password[0];
    bool paused     = (hal_power_get_state() == HAL_PWR_SLEEP) || app_elf_is_running();
    if (out_paused) *out_paused = paused;

    return configured && wifi_ok && sd_ok && !paused;
}

static void make_cfg_fingerprint(const g3k_nextcloud_state_t *nc, char *buf, size_t sz)
{
    snprintf(buf, sz, "%s|%s|%s|%s", nc->url, nc->username, nc->password, nc->remote_dir);
}

/* ==================== CAPABILITIES DISCOVERY ==================== */
/* Returns: 1 = found ws URL, 0 = server reachable but notify_push absent, -1 = network/auth error */
static int discover_ws_url(const g3k_nextcloud_state_t *nc, char *ws_url, size_t ws_url_sz)
{
    ws_url[0] = '\0';

    char base[160];
    snprintf(base, sizeof(base), "%s", nc->url);
    size_t blen = strlen(base);
    while (blen > 0 && base[blen - 1] == '/') base[--blen] = '\0';

    char url[256];
    snprintf(url, sizeof(url), "%s/ocs/v2.php/cloud/capabilities?format=json", base);

    esp_http_client_config_t cfg = {
        .url               = url,
        .username          = nc->username,
        .password          = nc->password,
        .auth_type         = HTTP_AUTH_TYPE_BASIC,
        .timeout_ms        = 15000,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .buffer_size       = 2048,
        .buffer_size_tx    = 1024,
    };
    esp_http_client_handle_t cli = esp_http_client_init(&cfg);
    if (!cli) return -1;

    esp_http_client_set_header(cli, "OCS-APIRequest", "true");
    esp_http_client_set_header(cli, "Accept", "application/json");

    int res = -1;
    if (esp_http_client_open(cli, 0) == ESP_OK) {
        int hdr = esp_http_client_fetch_headers(cli);
        int status = esp_http_client_get_status_code(cli);
        if (hdr >= 0 && status == 200) {
            size_t cap = 16384;
            size_t len = 0;
            char *body = (char *)push_alloc(cap);
            if (body) {
                bool overflow = false;
                while (1) {
                    if (len + 2048 >= cap) {
                        size_t ncap = cap * 2;
                        if (ncap > PUSH_CAP_MAX_BYTES) {
                            overflow = true;
                            break;
                        }
                        char *nb = (char *)heap_caps_realloc(body, ncap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                        if (!nb) nb = (char *)realloc(body, ncap);
                        if (!nb) {
                            overflow = true;
                            break;
                        }
                        body = nb;
                        cap = ncap;
                    }
                    int r = esp_http_client_read(cli, body + len, (int)(cap - len - 1));
                    if (r < 0) {
                        overflow = true;
                        break;
                    }
                    if (r == 0) break;
                    len += (size_t)r;
                }
                body[len] = '\0';

                if (!overflow && len > 0) {
                    cJSON *root = cJSON_Parse(body);
                    if (root) {
                        const cJSON *ocs   = cJSON_GetObjectItemCaseSensitive(root, "ocs");
                        const cJSON *data  = ocs  ? cJSON_GetObjectItemCaseSensitive(ocs, "data") : NULL;
                        const cJSON *caps  = data ? cJSON_GetObjectItemCaseSensitive(data, "capabilities") : NULL;
                        const cJSON *np    = caps ? cJSON_GetObjectItemCaseSensitive(caps, "notify_push") : NULL;
                        const cJSON *ep    = np   ? cJSON_GetObjectItemCaseSensitive(np, "endpoints") : NULL;
                        const cJSON *ws    = ep   ? cJSON_GetObjectItemCaseSensitive(ep, "websocket") : NULL;
                        if (cJSON_IsString(ws) && ws->valuestring && ws->valuestring[0]) {
                            snprintf(ws_url, ws_url_sz, "%s", ws->valuestring);
                            res = 1;
                        } else {
                            res = 0;
                        }
                        cJSON_Delete(root);
                    }
                }
                free(body);
            }
        } else {
            ESP_LOGW(TAG, "Capabilities HTTP status=%d", status);
        }
    }

    esp_http_client_close(cli);
    esp_http_client_cleanup(cli);
    return res;
}

/* ==================== MINIMAL RFC 6455 WEBSOCKET OVER ESP-TLS ==================== */
typedef struct {
    esp_tls_t *tls;
    uint8_t    rx_buf[2048];
    size_t     rx_pos;
    size_t     rx_len;
} ws_conn_t;

static bool parse_ws_url(const char *url, bool *use_tls, char *host, size_t host_sz,
                         int *port, char *path, size_t path_sz)
{
    if (!url) return false;
    const char *p = url;
    if (strncasecmp(p, "wss://", 6) == 0) {
        *use_tls = true;
        *port    = 443;
        p += 6;
    } else if (strncasecmp(p, "ws://", 5) == 0) {
        *use_tls = false;
        *port    = 80;
        p += 5;
    } else if (strncasecmp(p, "https://", 8) == 0) {
        *use_tls = true;
        *port    = 443;
        p += 8;
    } else if (strncasecmp(p, "http://", 7) == 0) {
        *use_tls = false;
        *port    = 80;
        p += 7;
    } else {
        return false;
    }

    const char *slash = strchr(p, '/');
    size_t hp_len = slash ? (size_t)(slash - p) : strlen(p);
    if (hp_len == 0 || hp_len >= host_sz) return false;

    const char *colon = memchr(p, ':', hp_len);
    if (colon) {
        size_t hlen = (size_t)(colon - p);
        if (hlen == 0 || hlen >= host_sz) return false;
        memcpy(host, p, hlen);
        host[hlen] = '\0';
        int parsed_port = atoi(colon + 1);
        if (parsed_port > 0 && parsed_port <= 65535) *port = parsed_port;
    } else {
        memcpy(host, p, hp_len);
        host[hp_len] = '\0';
    }

    if (slash) snprintf(path, path_sz, "%s", slash);
    else       snprintf(path, path_sz, "/push/ws");
    return true;
}

static bool ws_write_all(ws_conn_t *ws, const uint8_t *data, size_t len)
{
    size_t off = 0;
    while (off < len) {
        ssize_t w = esp_tls_conn_write(ws->tls, data + off, len - off);
        if (w > 0) {
            off += (size_t)w;
        } else if (w == ESP_TLS_ERR_SSL_WANT_WRITE || w == ESP_TLS_ERR_SSL_WANT_READ) {
            vTaskDelay(pdMS_TO_TICKS(10));
        } else {
            return false;
        }
    }
    return true;
}

/* Wait up to timeout_ms for at least 1 byte to become readable (checks TLS buffer first) */
static int ws_wait_readable(ws_conn_t *ws, int timeout_ms)
{
    if (ws->rx_pos < ws->rx_len) return 1;
    if (esp_tls_get_bytes_avail(ws->tls) > 0) return 1;

    int sockfd = -1;
    if (esp_tls_get_conn_sockfd(ws->tls, &sockfd) != ESP_OK || sockfd < 0) return -1;

    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(sockfd, &rfds);
    struct timeval tv = {
        .tv_sec  = timeout_ms / 1000,
        .tv_usec = (timeout_ms % 1000) * 1000,
    };
    int ret = select(sockfd + 1, &rfds, NULL, NULL, &tv);
    if (ret < 0) {
        if (errno == EINTR) return 0;
        return -1;
    }
    return ret > 0 ? 1 : 0;
}

static bool ws_read_exact(ws_conn_t *ws, uint8_t *dst, size_t len, int timeout_ms)
{
    size_t got = 0;
    int64_t deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000LL;
    while (got < len) {
        if (ws->rx_pos < ws->rx_len) {
            size_t avail = ws->rx_len - ws->rx_pos;
            size_t take  = (len - got) < avail ? (len - got) : avail;
            memcpy(dst + got, ws->rx_buf + ws->rx_pos, take);
            ws->rx_pos += take;
            got += take;
            continue;
        }
        int64_t rem_ms = (deadline - esp_timer_get_time()) / 1000LL;
        if (rem_ms <= 0) return false;
        int wr = ws_wait_readable(ws, (int)(rem_ms > 500 ? 500 : rem_ms));
        if (wr < 0) return false;
        if (wr == 0) continue;

        ssize_t r = esp_tls_conn_read(ws->tls, ws->rx_buf, sizeof(ws->rx_buf));
        if (r > 0) {
            ws->rx_pos = 0;
            ws->rx_len = (size_t)r;
        } else if (r == ESP_TLS_ERR_SSL_WANT_READ || r == ESP_TLS_ERR_SSL_WANT_WRITE) {
            vTaskDelay(pdMS_TO_TICKS(10));
        } else {
            return false;
        }
    }
    return true;
}

static bool ws_send_frame(ws_conn_t *ws, uint8_t opcode, const uint8_t *payload, size_t len)
{
    if (len > 4096) return false;
    uint8_t hdr[14];
    size_t hlen = 0;
    hdr[hlen++] = (uint8_t)(0x80u | (opcode & 0x0Fu));
    if (len < 126) {
        hdr[hlen++] = (uint8_t)(0x80u | len);
    } else {
        hdr[hlen++] = (uint8_t)(0x80u | 126u);
        hdr[hlen++] = (uint8_t)((len >> 8) & 0xFFu);
        hdr[hlen++] = (uint8_t)(len & 0xFFu);
    }
    uint8_t mask[4];
    esp_fill_random(mask, sizeof(mask));
    memcpy(hdr + hlen, mask, 4);
    hlen += 4;

    if (!ws_write_all(ws, hdr, hlen)) return false;
    if (len == 0) return true;

    uint8_t *masked = (uint8_t *)malloc(len);
    if (!masked) return false;
    for (size_t i = 0; i < len; i++) {
        masked[i] = payload[i] ^ mask[i & 3u];
    }
    bool ok = ws_write_all(ws, masked, len);
    free(masked);
    return ok;
}

/* Returns: 1 = frame read, 0 = timeout (no data yet), -1 = connection error/closed */
static int ws_recv_frame(ws_conn_t *ws, uint8_t *out_opcode, char *out_buf, size_t out_cap,
                         size_t *out_len, int wait_ms)
{
    int wr = ws_wait_readable(ws, wait_ms);
    if (wr <= 0) return wr;

    uint8_t h[2];
    if (!ws_read_exact(ws, h, 2, 5000)) return -1;

    uint8_t opcode = h[0] & 0x0Fu;
    bool    masked = (h[1] & 0x80u) != 0;
    uint64_t plen  = h[1] & 0x7Fu;

    if (plen == 126) {
        uint8_t ext[2];
        if (!ws_read_exact(ws, ext, 2, 5000)) return -1;
        plen = ((uint64_t)ext[0] << 8) | ext[1];
    } else if (plen == 127) {
        uint8_t ext[8];
        if (!ws_read_exact(ws, ext, 8, 5000)) return -1;
        plen = 0;
        for (int i = 0; i < 8; i++) plen = (plen << 8) | ext[i];
    }

    uint8_t mask[4] = {0};
    if (masked && !ws_read_exact(ws, mask, 4, 5000)) return -1;

    if (plen > 65536) return -1; /* Sanity cap for notify_push messages */

    size_t stored = 0;
    uint64_t rem = plen;
    uint8_t tmp[128];
    uint64_t idx = 0;
    while (rem > 0) {
        size_t chunk = rem > sizeof(tmp) ? sizeof(tmp) : (size_t)rem;
        if (!ws_read_exact(ws, tmp, chunk, 5000)) return -1;
        if (masked) {
            for (size_t i = 0; i < chunk; i++) tmp[i] ^= mask[(idx + i) & 3u];
        }
        if (out_buf && out_cap > 1 && stored < out_cap - 1) {
            size_t copy = (out_cap - 1 - stored) < chunk ? (out_cap - 1 - stored) : chunk;
            memcpy(out_buf + stored, tmp, copy);
            stored += copy;
        }
        idx += chunk;
        rem -= chunk;
    }
    if (out_buf && out_cap > 0) out_buf[stored] = '\0';
    if (out_opcode) *out_opcode = opcode;
    if (out_len) *out_len = stored;
    return 1;
}

static void ws_close(ws_conn_t *ws, bool polite)
{
    if (!ws || !ws->tls) return;
    if (polite) {
        ws_send_frame(ws, 0x8, NULL, 0);
    }
    esp_tls_conn_destroy(ws->tls);
    ws->tls    = NULL;
    ws->rx_pos = 0;
    ws->rx_len = 0;
}

static bool ws_connect(ws_conn_t *ws, const char *ws_url)
{
    memset(ws, 0, sizeof(*ws));

    bool use_tls = true;
    char host[160] = {0};
    char path[256] = {0};
    int  port = 443;
    if (!parse_ws_url(ws_url, &use_tls, host, sizeof(host), &port, path, sizeof(path))) {
        ESP_LOGW(TAG, "Invalid WS URL: %s", ws_url);
        return false;
    }

    tls_keep_alive_cfg_t ka = {
        .keep_alive_enable   = true,
        .keep_alive_idle     = 20,
        .keep_alive_interval = 5,
        .keep_alive_count    = 3,
    };
    esp_tls_cfg_t cfg = {
        .timeout_ms     = 10000,
        .keep_alive_cfg = &ka,
    };
    if (use_tls) {
        cfg.crt_bundle_attach = esp_crt_bundle_attach;
    } else {
        cfg.is_plain_tcp = true;
    }

    ws->tls = esp_tls_init();
    if (!ws->tls) return false;
    if (esp_tls_conn_new_sync(host, (int)strlen(host), port, &cfg, ws->tls) != 1) {
        esp_tls_conn_destroy(ws->tls);
        ws->tls = NULL;
        return false;
    }

    /* RFC 6455 HTTP Upgrade handshake */
    uint8_t nonce[16];
    esp_fill_random(nonce, sizeof(nonce));
    unsigned char b64_key[32] = {0};
    size_t b64_len = 0;
    mbedtls_base64_encode(b64_key, sizeof(b64_key) - 1, &b64_len, nonce, sizeof(nonce));

    char host_hdr[192];
    if ((use_tls && port == 443) || (!use_tls && port == 80)) {
        snprintf(host_hdr, sizeof(host_hdr), "%s", host);
    } else {
        snprintf(host_hdr, sizeof(host_hdr), "%s:%d", host, port);
    }

    char req[640];
    int rlen = snprintf(req, sizeof(req),
                        "GET %s HTTP/1.1\r\n"
                        "Host: %s\r\n"
                        "Upgrade: websocket\r\n"
                        "Connection: Upgrade\r\n"
                        "Sec-WebSocket-Key: %s\r\n"
                        "Sec-WebSocket-Version: 13\r\n"
                        "User-Agent: Gadget3000/1.0\r\n"
                        "\r\n",
                        path, host_hdr, (const char *)b64_key);
    if (rlen <= 0 || rlen >= (int)sizeof(req) || !ws_write_all(ws, (const uint8_t *)req, (size_t)rlen)) {
        ws_close(ws, false);
        return false;
    }

    /* Read upgrade response headers into ws->rx_buf, preserving any trailing WS bytes */
    size_t total = 0;
    char *hdr_end = NULL;
    int64_t deadline = esp_timer_get_time() + 10000000LL;
    while (total < sizeof(ws->rx_buf) - 1) {
        int64_t rem_ms = (deadline - esp_timer_get_time()) / 1000LL;
        if (rem_ms <= 0) break;
        int wr = ws_wait_readable(ws, (int)(rem_ms > 500 ? 500 : rem_ms));
        if (wr < 0) break;
        if (wr == 0) continue;

        ssize_t r = esp_tls_conn_read(ws->tls, ws->rx_buf + total, sizeof(ws->rx_buf) - 1 - total);
        if (r > 0) {
            total += (size_t)r;
            ws->rx_buf[total] = '\0';
            hdr_end = strstr((char *)ws->rx_buf, "\r\n\r\n");
            if (hdr_end) break;
        } else if (r == ESP_TLS_ERR_SSL_WANT_READ || r == ESP_TLS_ERR_SSL_WANT_WRITE) {
            vTaskDelay(pdMS_TO_TICKS(10));
        } else {
            break;
        }
    }

    if (!hdr_end || (strncmp((char *)ws->rx_buf, "HTTP/1.1 101", 12) != 0 &&
                     strncmp((char *)ws->rx_buf, "HTTP/1.0 101", 12) != 0)) {
        ESP_LOGW(TAG, "WS upgrade rejected (%.48s)", total ? (char *)ws->rx_buf : "timeout");
        ws_close(ws, false);
        return false;
    }

    /* Preserve any bytes that arrived after \r\n\r\n */
    ws->rx_pos = (size_t)((uint8_t *)(hdr_end + 4) - ws->rx_buf);
    ws->rx_len = total;
    return true;
}

static bool ws_authenticate(ws_conn_t *ws, const g3k_nextcloud_state_t *nc)
{
    if (!ws_send_frame(ws, 0x1, (const uint8_t *)nc->username, strlen(nc->username))) return false;
    if (!ws_send_frame(ws, 0x1, (const uint8_t *)nc->password, strlen(nc->password))) return false;

    int64_t deadline = esp_timer_get_time() + 10000000LL;
    char msg[128];
    while (esp_timer_get_time() < deadline) {
        uint8_t op = 0;
        size_t len = 0;
        int rc = ws_recv_frame(ws, &op, msg, sizeof(msg), &len, 500);
        if (rc < 0) return false;
        if (rc == 0) continue;
        if (op == 0x9) {
            ws_send_frame(ws, 0xA, (const uint8_t *)msg, len);
            continue;
        }
        if (op == 0xA) continue;
        if (op == 0x8) return false;
        if (op == 0x1) {
            if (strcmp(msg, "authenticated") == 0) {
                return true;
            }
            ESP_LOGW(TAG, "notify_push auth failed: %s", msg);
            return false;
        }
    }
    return false;
}

/* ==================== PUSH WORKER TASK ==================== */
static void nc_push_task(void *arg)
{
    (void)arg;
    char cfg_fp[320]      = {0};
    char ws_url[256]      = {0};
    bool cap_known        = false;
    bool cap_supported    = false;
    int64_t cap_retry_at  = 0;
    int  backoff_idx      = 0;
    bool was_paused       = false;
    static const uint32_t k_backoff_ms[4] = { 5000, 15000, 30000, 60000 };

    while (1) {
        g3k_nextcloud_state_t nc;
        bool paused = false;
        if (!push_should_run(&nc, &paused)) {
            s_status = (!nc.auto_sync || !nc.url[0] || !nc.username[0]) ? "Off"
                       : (paused ? "Paused" : "Waiting");
            if (paused) was_paused = true;
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
            continue;
        }

        /* Returning from sleep or ELF app -> trigger immediate remote ETag check */
        if (was_paused) {
            was_paused = false;
            if (s_on_notify) s_on_notify();
        }

        /* Reset discovery cache if server/credentials changed */
        char fp[320];
        make_cfg_fingerprint(&nc, fp, sizeof(fp));
        if (strcmp(fp, cfg_fp) != 0) {
            snprintf(cfg_fp, sizeof(cfg_fp), "%s", fp);
            ws_url[0]     = '\0';
            cap_known     = false;
            cap_supported = false;
            cap_retry_at  = 0;
            backoff_idx   = 0;
        }

        /* Step 1: Discover notify_push WS endpoint from Nextcloud capabilities */
        int64_t now = esp_timer_get_time();
        if (!cap_known || (!cap_supported && now >= cap_retry_at)) {
            s_status = "Discovering";
            int d = discover_ws_url(&nc, ws_url, sizeof(ws_url));
            if (d == 1) {
                cap_known     = true;
                cap_supported = true;
                ESP_LOGI(TAG, "Discovered notify_push WS: %s", ws_url);
            } else if (d == 0) {
                cap_known     = true;
                cap_supported = false;
                cap_retry_at  = esp_timer_get_time() + PUSH_CAP_RETRY_US;
                s_status      = "Unavailable";
                ESP_LOGI(TAG, "Server does not advertise notify_push; using ETag polling");
            } else {
                s_status = "Retrying";
                uint32_t wait = k_backoff_ms[backoff_idx < 4 ? backoff_idx++ : 3];
                ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(wait));
                continue;
            }
        }

        if (!cap_supported) {
            s_status = "Unavailable";
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(5000));
            continue;
        }

        /* Step 2: Open WebSocket & authenticate */
        s_status = "Connecting";
        ws_conn_t ws;
        if (!ws_connect(&ws, ws_url)) {
            s_status = "Retrying";
            uint32_t wait = k_backoff_ms[backoff_idx < 4 ? backoff_idx++ : 3];
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(wait));
            continue;
        }
        if (!ws_authenticate(&ws, &nc)) {
            ws_close(&ws, true);
            s_status = "Auth error";
            uint32_t wait = k_backoff_ms[backoff_idx < 4 ? backoff_idx++ : 3];
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(wait));
            continue;
        }

        backoff_idx = 0;
        s_status    = "Live";
        ESP_LOGI(TAG, "notify_push WebSocket authenticated and live");

        /* Step 3: Event loop with 500 ms poll granularity for instant sleep/ELF teardown */
        int64_t last_rx_us     = esp_timer_get_time();
        int64_t ping_sent_us   = 0;
        char    msg[256];

        while (1) {
            g3k_nextcloud_state_t cur_nc;
            bool cur_paused = false;
            if (!push_should_run(&cur_nc, &cur_paused)) {
                if (cur_paused) was_paused = true;
                ESP_LOGI(TAG, "notify_push disconnecting (%s)", cur_paused ? "sleep/ELF" : "stopped");
                break;
            }
            char cur_fp[320];
            make_cfg_fingerprint(&cur_nc, cur_fp, sizeof(cur_fp));
            if (strcmp(cur_fp, cfg_fp) != 0) {
                ESP_LOGI(TAG, "notify_push config changed, reconnecting");
                break;
            }

            uint8_t op  = 0;
            size_t  len = 0;
            int rc = ws_recv_frame(&ws, &op, msg, sizeof(msg), &len, 500);
            int64_t t = esp_timer_get_time();

            if (rc < 0) {
                ESP_LOGW(TAG, "notify_push WS closed/error, will reconnect");
                break;
            }
            if (rc > 0) {
                last_rx_us   = t;
                ping_sent_us = 0;
                if (op == 0x9) {
                    /* Server Ping -> Pong */
                    if (!ws_send_frame(&ws, 0xA, (const uint8_t *)msg, len)) break;
                } else if (op == 0x8) {
                    ESP_LOGI(TAG, "notify_push server sent Close");
                    break;
                } else if (op == 0x1 && len > 0) {
                    if (strncmp(msg, "notify_file", 11) == 0) {
                        ESP_LOGI(TAG, "notify_push event: %s", msg);
                        if (s_on_notify) s_on_notify();
                    }
                    /* Ignore notify_activity / notify_notification */
                }
            } else {
                /* Idle timeout: send periodic WS ping to detect dead NAT/proxy */
                if (ping_sent_us > 0) {
                    if ((t - ping_sent_us) >= PUSH_PONG_TIMEOUT_US) {
                        ESP_LOGW(TAG, "notify_push pong timeout");
                        break;
                    }
                } else if ((t - last_rx_us) >= PUSH_PING_INTERVAL_US) {
                    if (!ws_send_frame(&ws, 0x9, NULL, 0)) break;
                    ping_sent_us = t;
                }
            }
        }

        ws_close(&ws, true);
        if (!was_paused) {
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(2000));
        }
    }
}

esp_err_t g3k_nc_push_start(g3k_nc_push_cb_t on_file_notify)
{
    s_on_notify = on_file_notify;
    if (s_push_task) return ESP_OK;
    /* Stack in PSRAM (8 KB) — TLS buffers live on heap only while awake & connected */
    if (xTaskCreatePinnedToCoreWithCaps(nc_push_task, "g3k_nc_push", 8192, NULL, 1,
                                        &s_push_task, 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdTRUE) {
        if (xTaskCreate(nc_push_task, "g3k_nc_push", 8192, NULL, 2, &s_push_task) != pdTRUE) {
            return ESP_ERR_NO_MEM;
        }
    }
    return ESP_OK;
}

void g3k_nc_push_poke(void)
{
    if (s_push_task) xTaskNotifyGive(s_push_task);
}

const char *g3k_nc_push_status(void)
{
    return (const char *)s_status;
}
