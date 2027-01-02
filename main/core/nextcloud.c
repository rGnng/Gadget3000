#include "core/nextcloud.h"
#include "core/nc_push.h"
#include "core/screenshot.h"
#include "core/sys_state.h"
#include "apps/app_elf.h"
#include "apps/app_markdown.h"
#include "bsp/esp-bsp.h"
#include "ui/ui_shell.h"
#include <time.h>
#include "hal/hal_power.h"
#include "hal/hal_sdcard.h"
#include "hal/hal_tab5_kbd.h"
#include "app_config.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utime.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_timer.h"
#include "esp_log.h"

static const char *TAG = "g3k_nc";

#define NC_URL_MAX            1024
#define NC_PATH_MAX           512
#define NC_STREAM_CHUNK       8192
#define NC_UPLOAD_SNAP_MAX    (512 * 1024)
#define NC_MAX_DEPTH          8
#define NC_CACHE_INIT_CAP     256
#define NC_CACHE_HARD_MAX     16384
#define NC_DIR_CACHE_MAX      64
#define NC_SYNC_STATE_FILE    G3K_DIR_ROOT "/.nc_sync.tsv"

#define NC_AUTO_POLL_MS       15000
#define NC_IDLE_GATE_MS       5000U  /* Wait for 5s of user idle before auto-sync starts */
#define NC_MID_SYNC_IDLE_MS   3000U  /* Pause between files when user becomes active mid-sync */
#define NC_DEBOUNCE_US        (4ULL * 1000000ULL)
#define NC_REMOTE_DEBOUNCE_US (2ULL * 1000000ULL)
#define NC_WIFI_SETTLE_US     (3ULL * 1000000ULL)
#define NC_PERIODIC_US        (300ULL * 1000000ULL)  /* 5 min fallback ETag check when awake */
#define NC_ERROR_BASE_US      (60ULL * 1000000ULL)   /* Backoff: 1m -> 5m -> 15m -> 30m */

typedef struct {
    char      rel[256];
    char      etag[64];
    uint32_t  size;
    int64_t   mtime;
    bool      seen;        /* Present on local filesystem during this sync */
    bool      remote_seen; /* Present on remote server during Pass A */
    bool      handled;     /* Already resolved during Pass A (skip in Pass B) */
    bool      delete_remote; /* Candidate only, recheck after both scans */
    bool      delete_local;
} nc_cache_entry_t;

typedef struct {
    char     rel[256];
    char     etag[64];
    uint32_t size;
    int64_t  mtime;
    bool     is_dir;
} nc_remote_entry_t;

typedef struct {
    /* 1 = manual full bidirectional sync, 2 = upload single file,
     * 3 = auto sync (local + remote ETag check), 4 = remote-triggered ETag check */
    int  mode;
    char path[NC_PATH_MAX];
    bool used_caps;
} nc_job_t;

typedef struct {
    char last_etag[64];
} nc_http_ctx_t;

static volatile bool    s_busy            = false;
static volatile bool    s_net_syncing     = false;
static volatile bool    s_dirty           = false;
static volatile int64_t s_dirty_since     = 0;
static volatile bool    s_remote_dirty    = false;
static volatile int64_t s_remote_since    = 0;
static volatile int     s_err_streak      = 0;
static TaskHandle_t     s_auto_task_hdl   = NULL;
static bool             s_auto_started    = false;

static portMUX_TYPE     s_uid_mux         = portMUX_INITIALIZER_UNLOCKED;
static char             s_uid_cache_key[256] = {0};
static char             s_uid_cache_val[96]  = {0};

static void *nc_alloc(size_t sz)
{
    void *p = heap_caps_calloc(1, sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p) p = calloc(1, sz);
    return p;
}

static bool is_unreserved_pchar(unsigned char c)
{
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) return true;
    return c == '-' || c == '.' || c == '_' || c == '~' || c == '@' || c == '/';
}

/* RFC 3986 percent-encoding for WebDAV URL path components (UTF-8, spaces, #, %, +, etc.) */
static size_t url_encode_path(const char *src, char *dst, size_t dst_sz)
{
    static const char hex[] = "0123456789ABCDEF";
    if (!src || !dst || dst_sz == 0) return 0;
    size_t w = 0;
    for (const unsigned char *p = (const unsigned char *)src; *p; p++) {
        unsigned char c = *p;
        if (is_unreserved_pchar(c)) {
            if (w + 1 >= dst_sz) break;
            dst[w++] = (char)c;
        } else {
            if (w + 3 >= dst_sz) break;
            dst[w++] = '%';
            dst[w++] = hex[(c >> 4) & 0x0F];
            dst[w++] = hex[c & 0x0F];
        }
    }
    dst[w] = '\0';
    return w;
}

static int hex_val(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static size_t url_decode(const char *src, char *dst, size_t dst_sz)
{
    if (!src || !dst || dst_sz == 0) return 0;
    size_t w = 0;
    for (const char *p = src; *p && w + 1 < dst_sz; p++) {
        if (*p == '%' && p[1] && p[2]) {
            int hi = hex_val(p[1]);
            int lo = hex_val(p[2]);
            if (hi >= 0 && lo >= 0) {
                dst[w++] = (char)((hi << 4) | lo);
                p += 2;
                continue;
            }
        }
        dst[w++] = *p;
    }
    dst[w] = '\0';
    return w;
}

static void clean_etag(const char *raw, char *out, size_t out_sz)
{
    if (!out || out_sz == 0) return;
    out[0] = '\0';
    if (!raw) return;

    /* XML extraction already unescapes entities. Keep quotes and weak prefixes
     * exactly as issued. Never turn a truncated or weak tag into a write token. */
    while (*raw && isspace((unsigned char)*raw)) raw++;
    size_t n = strlen(raw);
    while (n && isspace((unsigned char)raw[n - 1])) n--;
    if (n >= out_sz || strpbrk(raw, "\r\n\t")) return;
    memcpy(out, raw, n);
    out[n] = '\0';
}

static bool strong_etag(const char *tag)
{
    size_t n = tag ? strlen(tag) : 0;
    if (n < 2 || tag[0] != '"' || tag[n - 1] != '"') return false;
    for (size_t i = 1; i + 1 < n; i++) {
        unsigned char c = tag[i];
        if (c <= 32 || c == '"' || c == 127) return false;
    }
    return true;
}

static void clear_conditions(esp_http_client_handle_t cli)
{
    esp_http_client_delete_header(cli, "If-Match");
    esp_http_client_delete_header(cli, "If-None-Match");
}

static bool set_write_condition(esp_http_client_handle_t cli, const char *tag)
{
    clear_conditions(cli);
    /* NULL explicitly means create-only. Empty means an unknown existing revision. */
    if (!tag) return esp_http_client_set_header(cli, "If-None-Match", "*") == ESP_OK;
    return strong_etag(tag) && esp_http_client_set_header(cli, "If-Match", tag) == ESP_OK;
}

/* Exact UTC civil date -> Unix timestamp (Howard Hinnant algorithm, immune to local TZ/DST) */
static int64_t days_from_civil(int y, unsigned m, unsigned d)
{
    y -= (m <= 2) ? 1 : 0;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int64_t)doe - 719468;
}

/* Parse RFC 1123 HTTP date: "Mon, 28 Dec 2026 13:15:42 GMT" -> UTC Unix seconds */
static int64_t parse_http_date(const char *s)
{
    if (!s) return 0;
    const char *comma = strchr(s, ',');
    if (comma) s = comma + 1;
    while (*s == ' ') s++;

    int day = 0, year = 0, hh = 0, mm = 0, ss = 0;
    char mon_s[8] = {0};
    if (sscanf(s, "%d %3s %d %d:%d:%d", &day, mon_s, &year, &hh, &mm, &ss) != 6) {
        return 0;
    }
    static const char *k_mon[12] = {
        "Jan","Feb","Mar","Apr","May","Jun","Jul","Aug","Sep","Oct","Nov","Dec"
    };
    int mon = 0;
    for (int i = 0; i < 12; i++) {
        if (strcasecmp(mon_s, k_mon[i]) == 0) { mon = i + 1; break; }
    }
    if (mon < 1 || day < 1 || day > 31 || year < 1970) return 0;
    int64_t days = days_from_civil(year, (unsigned)mon, (unsigned)day);
    return days * 86400LL + (int64_t)hh * 3600LL + (int64_t)mm * 60LL + (int64_t)ss;
}

static void xml_unescape(const char *src, size_t src_len, char *dst, size_t dst_sz)
{
    if (!dst || dst_sz == 0) return;
    size_t w = 0;
    size_t i = 0;
    while (i < src_len && w + 1 < dst_sz) {
        if (src[i] == '&') {
            if (i + 5 <= src_len && strncmp(src + i, "&amp;", 5) == 0)       { dst[w++] = '&';  i += 5; continue; }
            if (i + 4 <= src_len && strncmp(src + i, "&lt;", 4) == 0)        { dst[w++] = '<';  i += 4; continue; }
            if (i + 4 <= src_len && strncmp(src + i, "&gt;", 4) == 0)        { dst[w++] = '>';  i += 4; continue; }
            if (i + 6 <= src_len && strncmp(src + i, "&quot;", 6) == 0)      { dst[w++] = '"';  i += 6; continue; }
            if (i + 6 <= src_len && strncmp(src + i, "&apos;", 6) == 0)      { dst[w++] = '\''; i += 6; continue; }
        }
        dst[w++] = src[i++];
    }
    dst[w] = '\0';
}

/* Namespace-agnostic XML element extractor (matches <d:tag>, <D:tag>, <tag>) */
static bool xml_extract_tag(const char *xml, size_t xml_len, const char *local_name,
                            char *out, size_t out_sz)
{
    if (!xml || !local_name || !out || out_sz == 0) return false;
    out[0] = '\0';
    size_t tlen = strlen(local_name);

    const char *end = xml + xml_len;
    const char *p = xml;
    while (p < end) {
        const char *lt = memchr(p, '<', (size_t)(end - p));
        if (!lt) return false;
        p = lt + 1;
        if (p >= end || *p == '/' || *p == '?' || *p == '!') continue;

        /* Skip optional namespace prefix (e.g. "d:") */
        const char *name = p;
        const char *gt = memchr(p, '>', (size_t)(end - p));
        if (!gt) return false;
        const char *q = p;
        while (q < gt && *q != ' ' && *q != '\t' && *q != '/' && *q != '>') {
            if (*q == ':') name = q + 1;
            q++;
        }
        size_t nlen = (size_t)(q - name);
        if (nlen == tlen && strncasecmp(name, local_name, tlen) == 0) {
            /* Self-closing empty element like <d:getetag/> */
            if (gt > lt && *(gt - 1) == '/') {
                out[0] = '\0';
                return true;
            }
            const char *val_start = gt + 1;
            /* Find matching closing tag </[prefix:]local_name> */
            const char *s = val_start;
            while (s < end) {
                const char *clt = memchr(s, '<', (size_t)(end - s));
                if (!clt) return false;
                if (clt + 2 < end && clt[1] == '/') {
                    const char *cn = clt + 2;
                    const char *cgt = memchr(cn, '>', (size_t)(end - cn));
                    if (!cgt) return false;
                    const char *cq = cn;
                    while (cq < cgt && *cq != ' ' && *cq != '\t' && *cq != '>') {
                        if (*cq == ':') cn = cq + 1;
                        cq++;
                    }
                    if ((size_t)(cq - cn) == tlen && strncasecmp(cn, local_name, tlen) == 0) {
                        xml_unescape(val_start, (size_t)(clt - val_start), out, out_sz);
                        return true;
                    }
                }
                s = clt + 1;
            }
            return false;
        }
        p = gt + 1;
    }
    return false;
}

static bool xml_has_tag(const char *xml, size_t xml_len, const char *local_name)
{
    char dummy[4];
    return xml_extract_tag(xml, xml_len, local_name, dummy, sizeof(dummy));
}

/* RFC 3986 percent-encoding for a single URL path segment (never leaves '/' unencoded) */
static size_t url_encode_seg(const char *src, char *dst, size_t dst_sz)
{
    static const char hex[] = "0123456789ABCDEF";
    if (!src || !dst || dst_sz == 0) return 0;
    size_t w = 0;
    for (const unsigned char *p = (const unsigned char *)src; *p; p++) {
        unsigned char c = *p;
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '.' || c == '_' || c == '~') {
            if (w + 1 >= dst_sz) break;
            dst[w++] = (char)c;
        } else {
            if (w + 3 >= dst_sz) break;
            dst[w++] = '%';
            dst[w++] = hex[(c >> 4) & 0x0F];
            dst[w++] = hex[c & 0x0F];
        }
    }
    dst[w] = '\0';
    return w;
}

static bool nc_uid_cache_get(const char *base, const char *username, char *out, size_t out_sz)
{
    char key[256];
    snprintf(key, sizeof(key), "%s|%s", base, username);
    bool hit = false;
    portENTER_CRITICAL(&s_uid_mux);
    if (s_uid_cache_val[0] && strcmp(s_uid_cache_key, key) == 0) {
        snprintf(out, out_sz, "%s", s_uid_cache_val);
        hit = true;
    }
    portEXIT_CRITICAL(&s_uid_mux);
    return hit;
}

static void nc_uid_cache_set(const char *base, const char *username, const char *uid)
{
    char key[256];
    snprintf(key, sizeof(key), "%s|%s", base, username);
    portENTER_CRITICAL(&s_uid_mux);
    snprintf(s_uid_cache_key, sizeof(s_uid_cache_key), "%s", key);
    snprintf(s_uid_cache_val, sizeof(s_uid_cache_val), "%s", uid);
    portEXIT_CRITICAL(&s_uid_mux);
}

void g3k_nextcloud_resolve_dav_user(const g3k_nextcloud_state_t *nc,
                                    char *out_user, size_t out_sz)
{
    if (!out_user || out_sz == 0) return;
    out_user[0] = '\0';
    if (!nc || !nc->username[0]) return;
    snprintf(out_user, out_sz, "%s", nc->username);
    if (!nc->url[0]) return;

    char base[160];
    snprintf(base, sizeof(base), "%s", nc->url);
    size_t blen = strlen(base);
    while (blen > 0 && base[blen - 1] == '/') base[--blen] = '\0';

    if (nc_uid_cache_get(base, nc->username, out_user, out_sz)) {
        return;
    }

    char url[256];
    snprintf(url, sizeof(url), "%s/ocs/v2.php/cloud/user?format=json", base);

    esp_http_client_config_t cfg = {
        .url               = url,
        .username          = nc->username,
        .password          = nc->password,
        .auth_type         = HTTP_AUTH_TYPE_BASIC,
        .timeout_ms        = 12000,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .buffer_size       = 2048,
        .buffer_size_tx    = 1024,
    };
    esp_http_client_handle_t cli = esp_http_client_init(&cfg);
    if (!cli) return;

    esp_http_client_set_header(cli, "OCS-APIRequest", "true");
    esp_http_client_set_header(cli, "Accept", "application/json");

    int status = 0;
    if (esp_http_client_open(cli, 0) == ESP_OK) {
        int hdr = esp_http_client_fetch_headers(cli);
        status = esp_http_client_get_status_code(cli);
        if (hdr >= 0 && status == 200) {
            size_t cap = 4096;
            size_t len = 0;
            char *body = nc_alloc(cap);
            if (body) {
                bool ok = true;
                while (1) {
                    if (len + 1024 >= cap) {
                        size_t ncap = cap * 2;
                        if (ncap > 32768) { ok = false; break; }
                        char *nb = heap_caps_realloc(body, ncap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                        if (!nb) nb = realloc(body, ncap);
                        if (!nb) { ok = false; break; }
                        body = nb;
                        cap = ncap;
                    }
                    int r = esp_http_client_read(cli, body + len, (int)(cap - len - 1));
                    if (r < 0) { ok = false; break; }
                    if (r == 0) break;
                    len += (size_t)r;
                }
                body[len] = '\0';

                if (ok && len > 0) {
                    cJSON *root = cJSON_Parse(body);
                    if (root) {
                        const cJSON *ocs  = cJSON_GetObjectItemCaseSensitive(root, "ocs");
                        const cJSON *data = ocs ? cJSON_GetObjectItemCaseSensitive(ocs, "data") : NULL;
                        const cJSON *id   = data ? cJSON_GetObjectItemCaseSensitive(data, "id") : NULL;
                        if (cJSON_IsString(id) && id->valuestring && id->valuestring[0] &&
                            !strchr(id->valuestring, '/') && strcmp(id->valuestring, "..") != 0) {
                            snprintf(out_user, out_sz, "%s", id->valuestring);
                            nc_uid_cache_set(base, nc->username, out_user);
                            if (strcmp(nc->username, out_user) != 0) {
                                ESP_LOGI(TAG, "Resolved Nextcloud DAV user: '%s' -> '%s'",
                                         nc->username, out_user);
                            } else {
                                ESP_LOGI(TAG, "Confirmed Nextcloud DAV user: '%s'", out_user);
                            }
                        }
                        cJSON_Delete(root);
                    }
                }
                free(body);
            }
        } else {
            char drain[256];
            while (esp_http_client_read(cli, drain, sizeof(drain)) > 0) {}
            ESP_LOGW(TAG, "OCS user lookup HTTP %d; using configured username '%s'",
                     status, nc->username);
        }
    } else {
        ESP_LOGW(TAG, "OCS user lookup failed to connect; using configured username '%s'",
                 nc->username);
    }

    esp_http_client_close(cli);
    esp_http_client_cleanup(cli);
}

static void build_dav_url(char *out, size_t out_sz, const g3k_nextcloud_state_t *nc,
                          const char *rel_subpath, bool trailing_slash)
{
    /* Nextcloud WebDAV root: <url>/remote.php/dav/files/<dav_user><remote_dir>/<rel_subpath> */
    char base[160];
    snprintf(base, sizeof(base), "%s", nc->url);
    size_t blen = strlen(base);
    while (blen > 0 && base[blen - 1] == '/') base[--blen] = '\0';

    char dav_user[96];
    if (!nc_uid_cache_get(base, nc->username, dav_user, sizeof(dav_user))) {
        snprintf(dav_user, sizeof(dav_user), "%s", nc->username);
    }

    char rdir[96];
    const char *raw_rdir = nc->remote_dir[0] ? nc->remote_dir : "/Gadget3000";
    if (raw_rdir[0] == '/') snprintf(rdir, sizeof(rdir), "%s", raw_rdir);
    else                    snprintf(rdir, sizeof(rdir), "/%s", raw_rdir);
    size_t rlen = strlen(rdir);
    while (rlen > 1 && rdir[rlen - 1] == '/') rdir[--rlen] = '\0';

    char *enc_user = nc_alloc(192);
    char *enc_rdir = nc_alloc(288);
    char *enc_sub  = nc_alloc(768);
    if (!enc_user || !enc_rdir || !enc_sub) {
        free(enc_user); free(enc_rdir); free(enc_sub);
        if (out_sz) out[0] = '\0';
        return;
    }

    url_encode_seg(dav_user, enc_user, 192);
    url_encode_path(rdir, enc_rdir, 288);

    const char *sub = (rel_subpath && rel_subpath[0]) ? rel_subpath : "";
    while (*sub == '/') sub++;
    if (sub[0]) url_encode_path(sub, enc_sub, 768);
    else        enc_sub[0] = '\0';

    if (enc_sub[0]) {
        snprintf(out, out_sz, "%s/remote.php/dav/files/%s%s/%s%s",
                 base, enc_user, enc_rdir, enc_sub, trailing_slash ? "/" : "");
    } else {
        snprintf(out, out_sz, "%s/remote.php/dav/files/%s%s%s",
                 base, enc_user, enc_rdir, trailing_slash ? "/" : "");
    }

    free(enc_user);
    free(enc_rdir);
    free(enc_sub);
}

/* Extract decoded path prefix from root_url (e.g. "/remote.php/dav/files/user/Gadget3000/") */
static void extract_decoded_url_path(const char *url, char *out, size_t out_sz)
{
    if (!out || out_sz == 0) return;
    out[0] = '\0';
    if (!url) return;
    const char *p = strstr(url, "://");
    p = p ? strchr(p + 3, '/') : url;
    if (!p) {
        snprintf(out, out_sz, "/");
        return;
    }
    url_decode(p, out, out_sz);
}

static esp_err_t nc_http_event_cb(esp_http_client_event_t *evt)
{
    nc_http_ctx_t *hctx = (nc_http_ctx_t *)evt->user_data;
    if (!hctx) return ESP_OK;
    if (evt->event_id == HTTP_EVENT_ON_HEADER && evt->header_key && evt->header_value) {
        if (strcasecmp(evt->header_key, "ETag") == 0) {
            clean_etag(evt->header_value, hctx->last_etag, sizeof(hctx->last_etag));
        }
    }
    return ESP_OK;
}

static esp_http_client_handle_t nc_session_open(const g3k_nextcloud_state_t *nc,
                                                const char *init_url,
                                                nc_http_ctx_t *hctx)
{
    esp_http_client_config_t cfg = {
        .url                 = init_url,
        .username            = nc->username,
        .password            = nc->password,
        .auth_type           = HTTP_AUTH_TYPE_BASIC,
        .timeout_ms          = 25000,
        .crt_bundle_attach   = esp_crt_bundle_attach,
        .buffer_size         = 4096,
        .buffer_size_tx      = 4096,
        .keep_alive_enable   = true,
        .keep_alive_idle     = 15,
        .keep_alive_interval = 5,
        .keep_alive_count    = 3,
        .event_handler       = nc_http_event_cb,
        .user_data           = hctx,
    };
    return esp_http_client_init(&cfg);
}

static esp_err_t nc_http_simple(esp_http_client_handle_t cli, const char *url,
                                esp_http_client_method_t method, const char *expected, int *out_status)
{
    if (out_status) *out_status = 0;
    if (!cli) return ESP_ERR_INVALID_ARG;

    esp_err_t err = ESP_FAIL;
    for (int attempt = 0; attempt < 2; attempt++) {
        esp_http_client_set_url(cli, url);
        esp_http_client_set_method(cli, method);
        clear_conditions(cli);
        if (method == HTTP_METHOD_DELETE && (!expected || !set_write_condition(cli, expected))) return ESP_FAIL;
        esp_http_client_delete_header(cli, "Depth");
        esp_http_client_delete_header(cli, "Content-Type");
        esp_http_client_delete_header(cli, "X-OC-Mtime");
        if (method == HTTP_METHOD_PROPFIND) {
            esp_http_client_set_header(cli, "Depth", "0");
        }
        err = esp_http_client_open(cli, 0);
        if (err == ESP_OK) {
            int hdr = esp_http_client_fetch_headers(cli);
            int status = esp_http_client_get_status_code(cli);
            if (hdr >= 0 && status > 0) {
                if (out_status) *out_status = status;
                char tmp[256];
                while (esp_http_client_read(cli, tmp, sizeof(tmp)) > 0) {}
                return ESP_OK;
            }
            err = ESP_FAIL;
        }
        esp_http_client_close(cli);
    }
    return err;
}

/* Lightweight PROPFIND Depth:0 to fetch ONLY <d:getetag> of remote_dir (~200 B request/response) */
static esp_err_t nc_propfind_etag(esp_http_client_handle_t cli, const char *url,
                                  char *out_etag, size_t out_etag_sz, int *out_status)
{
    if (out_etag && out_etag_sz) out_etag[0] = '\0';
    if (out_status) *out_status = 0;
    if (!cli || !url) return ESP_ERR_INVALID_ARG;

    static const char k_body[] =
        "<?xml version=\"1.0\"?>"
        "<d:propfind xmlns:d=\"DAV:\"><d:prop><d:getetag/></d:prop></d:propfind>";
    const int body_len = (int)(sizeof(k_body) - 1);

    char *buf = nc_alloc(4096);
    if (!buf) return ESP_ERR_NO_MEM;

    esp_err_t err = ESP_FAIL;
    for (int attempt = 0; attempt < 2; attempt++) {
        esp_http_client_set_url(cli, url);
        clear_conditions(cli);
        esp_http_client_set_method(cli, HTTP_METHOD_PROPFIND);
        esp_http_client_set_header(cli, "Depth", "0");
        esp_http_client_set_header(cli, "Content-Type", "application/xml; charset=utf-8");
        esp_http_client_delete_header(cli, "X-OC-Mtime");

        err = esp_http_client_open(cli, body_len);
        if (err == ESP_OK) {
            int wr = esp_http_client_write(cli, k_body, body_len);
            if (wr == body_len) {
                int hdr = esp_http_client_fetch_headers(cli);
                int status = esp_http_client_get_status_code(cli);
                if (hdr >= 0 && status > 0) {
                    if (out_status) *out_status = status;
                    size_t len = 0;
                    int r;
                    while ((r = esp_http_client_read(cli, buf + len,
                                                     (int)(4095 - len))) > 0) {
                        len += (size_t)r;
                        if (len >= 4095) break;
                    }
                    buf[len] = '\0';
                    /* Drain any trailing bytes */
                    char drain[256];
                    while (esp_http_client_read(cli, drain, sizeof(drain)) > 0) {}

                    if (status >= 200 && status < 300) {
                        char raw_etag[128] = {0};
                        if (xml_extract_tag(buf, len, "getetag", raw_etag, sizeof(raw_etag))) {
                            clean_etag(raw_etag, out_etag, out_etag_sz);
                        }
                        err = ESP_OK;
                    } else {
                        err = ESP_OK; /* Caller checks *out_status (e.g. 404) */
                    }
                    break;
                }
            }
            err = ESP_FAIL;
        }
        esp_http_client_close(cli);
    }

    free(buf);
    return err;
}

static bool should_skip_name(const char *name)
{
    if (!name || !name[0] || name[0] == '.') return true;
    /* Never sync atomic temp/backup files or SSH private keys.
     * Large non-synced static assets (dict, fonts, mpd cache) live directly under /sdcard/. */
    size_t nlen = strlen(name);
    if (nlen > 4 && (strcasecmp(name + nlen - 4, ".tmp") == 0 ||
                     strcasecmp(name + nlen - 4, ".bak") == 0)) {
        return true;
    }
    static const char *const k_num_ext[] = { ".g3k_tmp", ".g3k_bak", ".nc_tmp", ".nc_bak" };
    for (size_t i = 0; i < sizeof(k_num_ext) / sizeof(k_num_ext[0]); i++) {
        const char *p = strstr(name, k_num_ext[i]);
        if (p && p != name) {
            p += strlen(k_num_ext[i]);
            if (isdigit((unsigned char)*p)) {
                while (isdigit((unsigned char)*p)) p++;
                if (*p == '\0') return true;
            }
        }
    }
    if (strcasecmp(name, "id_ecdsa") == 0 ||
        strcasecmp(name, "id_rsa") == 0   ||
        strcasecmp(name, "id_ed25519") == 0) {
        return true;
    }
    return false;
}

static bool rel_path_is_allowed(const char *rel)
{
    if (!rel || !rel[0] || rel[0] == '/') return false;
    const char *p = rel;
    while (*p) {
        const char *sl = strchr(p, '/');
        size_t len = sl ? (size_t)(sl - p) : strlen(p);
        if (len == 0 || len >= 128) return false;
        char seg[128];
        memcpy(seg, p, len);
        seg[len] = '\0';
        if (strcmp(seg, ".") == 0 || strcmp(seg, "..") == 0 || should_skip_name(seg)) {
            return false;
        }
        if (!sl) break;
        p = sl + 1;
    }
    return true;
}

/* Streaming PROPFIND Depth:1 parser — extracts all child entries of one directory without size caps */
static bool find_response_block(const char *buf, size_t len,
                                size_t *out_start, size_t *out_end)
{
    /* Find <...response...> ... </...response> */
    const char *p = buf;
    const char *end = buf + len;
    const char *open_pos = NULL;

    while (p < end) {
        const char *lt = memchr(p, '<', (size_t)(end - p));
        if (!lt) return false;
        if (lt + 1 < end && lt[1] != '/' && lt[1] != '?' && lt[1] != '!') {
            const char *gt = memchr(lt, '>', (size_t)(end - lt));
            if (!gt) return false;
            const char *nm = lt + 1;
            const char *q = nm;
            while (q < gt && *q != ' ' && *q != '\t' && *q != '/' && *q != '>') {
                if (*q == ':') nm = q + 1;
                q++;
            }
            if ((size_t)(q - nm) == 8 && strncasecmp(nm, "response", 8) == 0) {
                open_pos = lt;
                p = gt + 1;
                break;
            }
            p = gt + 1;
        } else {
            p = lt + 1;
        }
    }
    if (!open_pos) return false;

    while (p < end) {
        const char *lt = memchr(p, '<', (size_t)(end - p));
        if (!lt) return false;
        if (lt + 2 < end && lt[1] == '/') {
            const char *gt = memchr(lt, '>', (size_t)(end - lt));
            if (!gt) return false;
            const char *nm = lt + 2;
            const char *q = nm;
            while (q < gt && *q != ' ' && *q != '\t' && *q != '>') {
                if (*q == ':') nm = q + 1;
                q++;
            }
            if ((size_t)(q - nm) == 8 && strncasecmp(nm, "response", 8) == 0) {
                *out_start = (size_t)(open_pos - buf);
                *out_end   = (size_t)((gt + 1) - buf);
                return true;
            }
            p = gt + 1;
        } else {
            p = lt + 1;
        }
    }
    return false;
}

/* Check the collection envelope and reject unparsed responses between
 * complete blocks. A Depth:1 result must account for the requested folder. */
static bool listing_boundary(const char *s, size_t len, bool first, bool last)
{
    const char *end = s + len;
    bool found = false;
    while (s < end) {
        if (isspace((unsigned char)*s)) { s++; continue; }
        if (*s != '<') return false;
        const char *gt = memchr(s, '>', (size_t)(end - s));
        if (!gt) return false;
        if (first && s + 1 < gt && s[1] == '?') { s = gt + 1; continue; }
        if ((!first && !last) || found || (s[1] == '/') != last) return false;
        const char *name = s + (last ? 2 : 1);
        const char *q = name;
        for (; q < gt && !isspace((unsigned char)*q); ++q) {
            if (*q == ':') name = q + 1;
        }
        if (q - name != 11 || strncasecmp(name, "multistatus", 11)) return false;
        found = true;
        s = gt + 1;
    }
    return found == (first || last);
}

static bool listing_properties_ok(const char *block, size_t len)
{
    char line[64];
    if (!xml_has_tag(block, len, "resourcetype") ||
        !xml_extract_tag(block, len, "status", line, sizeof(line)) ||
        strncmp(line, "HTTP/", 5)) return false;
    const char *code = strchr(line, ' ');
    if (!code || strncmp(code, " 200", 4) || (code[4] && code[4] != ' ')) return false;

    /* Servers may put unavailable optional properties in a second 404
     * propstat. Other failing properties make the inventory unreliable. */
    const char *end = block + len;
    while (block < end) {
        const char *p = memchr(block, '>', (size_t)(end - block));
        if (!p) break;
        block = p + 1;
        if (end - block < 9 || strncmp(block, "HTTP/", 5)) continue;
        const char *space = memchr(block, ' ', (size_t)(end - block));
        if (!space || end - space < 4 ||
            (strncmp(space, " 200", 4) && strncmp(space, " 404", 4))) return false;
    }
    return true;
}

static esp_err_t nc_propfind_dir(esp_http_client_handle_t cli,
                                 const char *dir_url,
                                 const char *root_decoded_path,
                                 const char *self_rel_dir,
                                 nc_remote_entry_t **out_list,
                                 size_t *out_count,
                                 int *out_status,
                                 bool *out_incomplete)
{
    *out_list  = NULL;
    *out_count = 0;
    if (out_status) *out_status = 0;
    if (out_incomplete) *out_incomplete = false;

    static const char k_body[] =
        "<?xml version=\"1.0\"?>"
        "<d:propfind xmlns:d=\"DAV:\">"
        "<d:prop><d:getetag/><d:getlastmodified/><d:getcontentlength/><d:resourcetype/></d:prop>"
        "</d:propfind>";
    const int body_len = (int)(sizeof(k_body) - 1);

    size_t pbuf_cap = 8192;
    size_t pbuf_len = 0;
    char *pbuf = nc_alloc(pbuf_cap);
    if (!pbuf) return ESP_ERR_NO_MEM;

    nc_remote_entry_t *list = NULL;
    size_t list_cnt = 0;
    size_t list_cap = 0;
    size_t root_plen = strlen(root_decoded_path);
    while (root_plen && root_decoded_path[root_plen - 1] == '/') root_plen--;
    size_t parent_len = strlen(self_rel_dir);

    esp_err_t err = ESP_FAIL;
    for (int attempt = 0; attempt < 2; attempt++) {
        list_cnt = 0;
        pbuf_len = 0;

        esp_http_client_set_url(cli, dir_url);
        clear_conditions(cli);
        esp_http_client_set_method(cli, HTTP_METHOD_PROPFIND);
        esp_http_client_set_header(cli, "Depth", "1");
        esp_http_client_set_header(cli, "Content-Type", "application/xml; charset=utf-8");
        esp_http_client_delete_header(cli, "X-OC-Mtime");

        err = esp_http_client_open(cli, body_len);
        if (err == ESP_OK) {
            if (esp_http_client_write(cli, k_body, body_len) == body_len) {
                int hdr = esp_http_client_fetch_headers(cli);
                int status = esp_http_client_get_status_code(cli);
                if (hdr >= 0 && status > 0) {
                    if (out_status) *out_status = status;
                    if (status != 207) {
                        ESP_LOGW(TAG, "PROPFIND dir failed for %s: http=%d", dir_url, status);
                        char drain[256];
                        while (esp_http_client_read(cli, drain, sizeof(drain)) > 0) {}
                        err = ESP_FAIL;
                        break;
                    }

                    bool io_ok = true;
                    bool incomplete = false;
                    bool saw_self = false;
                    bool first_block = true;
                    while (1) {
                        if (pbuf_len + 2048 >= pbuf_cap) {
                            if (pbuf_cap >= 65536) {
                                /* Fail closed: never discard XML blocks and report an incomplete listing */
                                ESP_LOGW(TAG, "PROPFIND XML buffer overflow for %s", dir_url);
                                io_ok = false;
                                break;
                            } else {
                                size_t ncap = pbuf_cap * 2;
                                char *nb = heap_caps_realloc(pbuf, ncap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                                if (!nb) nb = realloc(pbuf, ncap);
                                if (!nb) { io_ok = false; break; }
                                pbuf = nb;
                                pbuf_cap = ncap;
                            }
                        }
                        int r = esp_http_client_read(cli, pbuf + pbuf_len, 2048);
                        if (r < 0) { io_ok = false; break; }
                        if (r == 0) break;
                        pbuf_len += (size_t)r;
                        pbuf[pbuf_len] = '\0';

                        size_t bs = 0, be = 0;
                        while (find_response_block(pbuf, pbuf_len, &bs, &be)) {
                            const char *blk = pbuf + bs;
                            size_t blen = be - bs;

                            char href_raw[512] = {0};
                            char href_dec[512] = {0};
                            if (!listing_boundary(pbuf, bs, first_block, false) ||
                                !listing_properties_ok(blk, blen) ||
                                !xml_extract_tag(blk, blen, "href", href_raw, sizeof(href_raw)) ||
                                !href_raw[0]) {
                                io_ok = false;
                                break;
                            }
                            first_block = false;
                            {
                                if (strlen(href_raw) >= sizeof(href_raw) - 1) {
                                    incomplete = true;
                                }
                                size_t decoded = url_decode(href_raw, href_dec, sizeof(href_dec));
                                if (decoded != strlen(href_dec)) {
                                    io_ok = false;
                                    break;
                                }
                                /* Strip scheme+host if server returned absolute URL in <href> */
                                const char *hp = href_dec;
                                const char *sc = strstr(hp, "://");
                                if (sc) {
                                    const char *sl = strchr(sc + 3, '/');
                                    hp = sl ? sl : "";
                                }
                                /* Strip trailing slash for comparison */
                                char rel_buf[256] = {0};
                                if (strncmp(hp, root_decoded_path, root_plen) != 0 ||
                                    (hp[root_plen] && hp[root_plen] != '/')) {
                                    io_ok = false;
                                    break;
                                }
                                {
                                    const char *sub = hp + root_plen;
                                    while (*sub == '/') sub++;
                                    size_t sub_len = strlen(sub);
                                    while (sub_len > 0 && sub[sub_len - 1] == '/') sub_len--;
                                    if (sub_len >= sizeof(rel_buf)) {
                                        incomplete = true;
                                    } else {
                                        memcpy(rel_buf, sub, sub_len);
                                        rel_buf[sub_len] = '\0';
                                    }
                                }

                                bool is_dir = xml_has_tag(blk, blen, "collection");
                                bool self = !strcmp(rel_buf, self_rel_dir);
                                const char *child = rel_buf;
                                if (self) {
                                    if (!is_dir || saw_self) { io_ok = false; break; }
                                    saw_self = true;
                                } else if (parent_len) {
                                    if (strncmp(rel_buf, self_rel_dir, parent_len) ||
                                        rel_buf[parent_len] != '/') { io_ok = false; break; }
                                    child += parent_len + 1;
                                }
                                if (!self && (!*child || strchr(child, '/') || strlen(child) >= 128 ||
                                              !strcmp(child, ".") || !strcmp(child, ".."))) {
                                    io_ok = false;
                                    break;
                                }
                                if (!self && rel_path_is_allowed(rel_buf)) {
                                    char etag_raw[128] = {0};
                                    char etag_clean[64] = {0};
                                    if (xml_extract_tag(blk, blen, "getetag", etag_raw, sizeof(etag_raw))) {
                                        clean_etag(etag_raw, etag_clean, sizeof(etag_clean));
                                    }

                                    char lm_str[64] = {0};
                                    int64_t r_mtime = 0;
                                    if (xml_extract_tag(blk, blen, "getlastmodified", lm_str, sizeof(lm_str))) {
                                        r_mtime = parse_http_date(lm_str);
                                    }

                                    char cl_str[32] = {0};
                                    uint32_t r_size = 0;
                                    if (!is_dir && xml_extract_tag(blk, blen, "getcontentlength", cl_str, sizeof(cl_str))) {
                                        r_size = (uint32_t)strtoul(cl_str, NULL, 10);
                                    }

                                    if (list_cnt >= list_cap) {
                                        size_t ncap = list_cap ? list_cap * 2 : 32;
                                        nc_remote_entry_t *nl = heap_caps_realloc(
                                            list, ncap * sizeof(nc_remote_entry_t),
                                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                                        if (!nl) nl = realloc(list, ncap * sizeof(nc_remote_entry_t));
                                        if (!nl) {
                                            /* Fail closed: never drop entries and treat listing as complete */
                                            ESP_LOGW(TAG, "PROPFIND OOM growing entry list (%u)", (unsigned)ncap);
                                            io_ok = false;
                                            break;
                                        }
                                        list = nl;
                                        list_cap = ncap;
                                    }
                                    nc_remote_entry_t *e = &list[list_cnt++];
                                    memset(e, 0, sizeof(*e));
                                    snprintf(e->rel, sizeof(e->rel), "%s", rel_buf);
                                    snprintf(e->etag, sizeof(e->etag), "%s", etag_clean);
                                    e->size   = r_size;
                                    e->mtime  = r_mtime;
                                    e->is_dir = is_dir;
                                }
                            }

                            /* Shift remaining unread bytes to front of rolling buffer */
                            size_t tail = pbuf_len - be;
                            if (tail > 0) memmove(pbuf, pbuf + be, tail);
                            pbuf_len = tail;
                            pbuf[pbuf_len] = '\0';
                        }
                        if (!io_ok) break;
                    }
                    if (io_ok && (!saw_self || incomplete || !esp_http_client_is_complete_data_received(cli) ||
                                  !listing_boundary(pbuf, pbuf_len, false, true))) {
                        ESP_LOGW(TAG, "PROPFIND response truncated for %s", dir_url);
                        io_ok = false;
                    }
                    if (io_ok) {
                        if (out_incomplete && incomplete) *out_incomplete = true;
                        err = ESP_OK;
                        break;
                    }
                    err = ESP_FAIL;
                    esp_http_client_close(cli);
                    continue;
                }
            }
            err = ESP_FAIL;
        }
        esp_http_client_close(cli);
    }

    free(pbuf);
    if (err != ESP_OK) {
        free(list);
        return err;
    }
    *out_list  = list;
    *out_count = list_cnt;
    return ESP_OK;
}

static bool ensure_local_parent_dirs(const char *full_path)
{
    char tmp[NC_PATH_MAX];
    snprintf(tmp, sizeof(tmp), "%s", full_path);
    char *last_sl = strrchr(tmp, '/');
    if (!last_sl || last_sl == tmp) return true;
    *last_sl = '\0';

    /* Walk from after /sdcard/Gadget3000/ creating missing subdirectories */
    size_t root_len = strlen(G3K_DIR_ROOT);
    if (strlen(tmp) <= root_len) return true;

    for (char *p = tmp + root_len + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            struct stat st;
            if (stat(tmp, &st) != 0) mkdir(tmp, 0775);
            *p = '/';
        }
    }
    struct stat st;
    if (stat(tmp, &st) != 0) {
        if (mkdir(tmp, 0775) != 0) return false;
    }
    return true;
}

/* Keep both names representable by the cache and by the Markdown editor. */
static bool conflict_path(const char *path, char *out, size_t cap)
{
    const char *base = strrchr(path, '/');
    if (!base) return false;
    base++;
    const char *ext = strrchr(base, '.');
    if (!ext || ext == base) ext = base + strlen(base);
    time_t now = time(NULL);
    struct tm local;
    char date[24];
    if (!localtime_r(&now, &local) ||
        !strftime(date, sizeof(date), "%Y%m%d-%H%M%S", &local)) return false;
    for (int i = 0; i < 100; ++i) {
        char suffix[48];
        if (i == 0) snprintf(suffix, sizeof(suffix), "_conflict_%s", date);
        else snprintf(suffix, sizeof(suffix), "_conflict_%s_%d", date, i);
        size_t dir = (size_t)(base - path);
        size_t extra = strlen(suffix) + strlen(ext);
        size_t limit = strlen(G3K_DIR_ROOT) + 1 + 255;
        if (dir + extra >= limit || extra >= 127) return false;
        size_t stem = (size_t)(ext - base);
        if (stem + extra > 127) stem = 127 - extra;
        if (dir + stem + extra > limit) stem = limit - dir - extra;
        while (stem && ((unsigned char)base[stem] & 0xc0) == 0x80) stem--;
        if (!stem || dir + stem + extra >= cap) return false;
        snprintf(out, cap, "%.*s%s%s", (int)(dir + stem), path, suffix, ext);
        struct stat st;
        if (stat(out, &st) != 0) return errno == ENOENT;
    }
    return false;
}

static bool reserve_unique_backup_path(const char *base_path, char *out, size_t out_sz)
{
    for (int seq = 0; seq < 100; seq++) {
        int n = snprintf(out, out_sz, "%s.nc_bak%d", base_path, seq);
        if (n < 0 || (size_t)n >= out_sz) return false;
        struct stat st;
        if (stat(out, &st) != 0 && errno == ENOENT) return true;
    }
    return false;
}

static FILE *open_unique_staging_file(const char *base_path, char *out, size_t out_sz)
{
    for (int seq = 0; seq < 100; seq++) {
        int n = snprintf(out, out_sz, "%s.nc_tmp%d", base_path, seq);
        if (n < 0 || (size_t)n >= out_sz) return NULL;
        int fd = open(out, O_WRONLY | O_CREAT | O_EXCL, 0664);
        if (fd >= 0) {
            FILE *f = fdopen(fd, "wb");
            if (!f) {
                close(fd);
                unlink(out);
                return NULL;
            }
            return f;
        }
        if (errno != EEXIST) return NULL;
    }
    return NULL;
}

/* No network or streaming I/O under the display lock. Recheck the file at
 * installation so an intervening Save cannot be replaced by an older download. */
static bool install_download(const char *path, const char *tmp, char *backup,
                             const struct stat *before, bool preserve, int64_t mtime,
                             char *conflict)
{
    if (!bsp_display_lock(1000)) return false;
    bool ok = false;
    struct stat st;
    bool exists = stat(path, &st) == 0;
    if ((!exists && (errno != ENOENT || before)) || (exists && !S_ISREG(st.st_mode))) goto done;
    bool editing = app_markdown_has_path(path);
    if (editing && !exists) goto done;
    preserve = exists && (preserve || editing || !before ||
                          before->st_size != st.st_size || before->st_mtime != st.st_mtime);
    if (exists) {
        if (preserve) {
            if (!conflict_path(path, backup, NC_PATH_MAX)) goto done;
        } else if (!reserve_unique_backup_path(path, backup, NC_PATH_MAX + 16)) {
            goto done;
        }
        if (rename(path, backup)) goto done;
    }
    if (rename(tmp, path)) {
        if (exists && rename(backup, path)) ESP_LOGE(TAG, "Restore failed, saved as %s", backup);
        goto done;
    }
    if (preserve) {
        snprintf(conflict, NC_PATH_MAX, "%s", backup);
        app_markdown_retarget(path, backup);
        ui_shell_toast("Sync conflict. Local copy kept");
    } else if (exists) {
        unlink(backup);
    }
    if (mtime > 0) {
        struct utimbuf ut = { .actime = (time_t)mtime, .modtime = (time_t)mtime };
        utime(path, &ut);
    }
    ok = true;
done:
    bsp_display_unlock();
    return ok;
}

static esp_err_t nc_download_file_from_rel(esp_http_client_handle_t cli,
                                           const g3k_nextcloud_state_t *nc,
                                           const char *rel_path,
                                           const char *local_path,
                                           int64_t remote_mtime, const char *etag,
                                           const struct stat *before, bool preserve,
                                           char *conflict, int *out_http)
{
    if (out_http) *out_http = 0;
    if (!cli || !rel_path || !local_path) return ESP_ERR_INVALID_ARG;
    if (!ensure_local_parent_dirs(local_path)) return ESP_FAIL;

    char *url      = nc_alloc(NC_URL_MAX);
    char *tmp_path = nc_alloc(NC_PATH_MAX + 16);
    char *bak_path = nc_alloc(NC_PATH_MAX + 16);
    uint8_t *chunk = nc_alloc(NC_STREAM_CHUNK);
    if (!url || !tmp_path || !bak_path || !chunk) {
        free(url); free(tmp_path); free(bak_path); free(chunk);
        return ESP_ERR_NO_MEM;
    }

    build_dav_url(url, NC_URL_MAX, nc, rel_path, false);
    tmp_path[0] = '\0';
    bak_path[0] = '\0';

    esp_err_t err = ESP_FAIL;
    size_t got_total = 0;

    for (int attempt = 0; attempt < 2; attempt++) {
        esp_http_client_set_url(cli, url);
        clear_conditions(cli);
        if (strong_etag(etag) && !set_write_condition(cli, etag)) { err = ESP_FAIL; break; }
        esp_http_client_set_method(cli, HTTP_METHOD_GET);
        esp_http_client_delete_header(cli, "Depth");
        esp_http_client_delete_header(cli, "Content-Type");
        esp_http_client_delete_header(cli, "X-OC-Mtime");

        err = esp_http_client_open(cli, 0);
        if (err == ESP_OK) {
            int hdr = esp_http_client_fetch_headers(cli);
            int status = esp_http_client_get_status_code(cli);
            if (hdr >= 0 && status > 0) {
                if (out_http) *out_http = status;
                if (status != 200) {
                    ESP_LOGW(TAG, "Download failed for %s: http=%d", rel_path, status);
                    char drain[256];
                    while (esp_http_client_read(cli, drain, sizeof(drain)) > 0) {}
                    err = ESP_FAIL;
                    break;
                }

                if (!hal_sdcard_io_begin()) {
                    esp_http_client_close(cli);
                    err = ESP_FAIL;
                    break;
                }
                FILE *f = open_unique_staging_file(local_path, tmp_path, NC_PATH_MAX + 16);
                if (!f) {
                    hal_sdcard_io_end();
                    esp_http_client_close(cli);
                    err = ESP_FAIL;
                    break;
                }

                bool io_ok = true;
                got_total = 0;
                while (1) {
                    int r = esp_http_client_read(cli, (char *)chunk, NC_STREAM_CHUNK);
                    if (r < 0) { io_ok = false; break; }
                    if (r == 0) break;
                    if (fwrite(chunk, 1, (size_t)r, f) != (size_t)r) {
                        io_ok = false;
                        break;
                    }
                    got_total += (size_t)r;
                }
                if (!esp_http_client_is_complete_data_received(cli)) io_ok = false;
                if (io_ok && (ferror(f) != 0 || fflush(f) != 0 || fsync(fileno(f)) != 0)) {
                    io_ok = false;
                }
                if (fclose(f) != 0) io_ok = false;

                if (!io_ok) {
                    unlink(tmp_path);
                    hal_sdcard_io_end();
                    err = ESP_FAIL;
                    esp_http_client_close(cli);
                    continue;
                }

                if (!install_download(local_path, tmp_path, bak_path, before, preserve,
                                      remote_mtime, conflict)) {
                    unlink(tmp_path);
                    hal_sdcard_io_end();
                    err = ESP_FAIL;
                    break;
                }
                hal_sdcard_io_end();

                ESP_LOGI(TAG, "Downloaded %s (%u B) <- HTTP 200", rel_path, (unsigned)got_total);
                err = ESP_OK;
                break;
            }
            err = ESP_FAIL;
        }
        esp_http_client_close(cli);
    }

    free(chunk);
    free(bak_path);
    free(tmp_path);
    free(url);
    return err;
}

/* Upload a local file via PUT reusing the session TLS socket.
 * For files <= NC_UPLOAD_SNAP_MAX (512 KiB), snapshot into PSRAM under hal_sdcard_op_lock
 * and immediately close the SD handle before any network I/O so uploads never contend
 * with foreground screenshots or file operations. Larger files fall back to streaming. */
static esp_err_t nc_upload_file_to_rel(esp_http_client_handle_t cli,
                                       nc_http_ctx_t *hctx,
                                       const g3k_nextcloud_state_t *nc,
                                       const char *local_path, const char *rel_path,
                                       const char *expected, char *out_etag, size_t out_etag_sz,
                                       int *out_http)
{
    if (out_http) *out_http = 0;
    if (out_etag && out_etag_sz) out_etag[0] = '\0';
    if (!cli) return ESP_ERR_INVALID_ARG;

    if (!hal_sdcard_io_begin()) return ESP_ERR_INVALID_STATE;
    bool io_held = true;

    struct stat st;
    if (stat(local_path, &st) != 0 || !S_ISREG(st.st_mode)) {
        hal_sdcard_io_end();
        return ESP_ERR_NOT_FOUND;
    }

    size_t fsize = (size_t)st.st_size;
    uint8_t *snap = NULL;
    bool have_snap = false;
    FILE *f = NULL;

    if (fsize == 0) {
        have_snap = true;
        hal_sdcard_io_end();
        io_held = false;
    } else if (fsize <= NC_UPLOAD_SNAP_MAX) {
        snap = nc_alloc(fsize);
        if (snap) {
            if (!hal_sdcard_op_lock(5000)) {
                free(snap);
                hal_sdcard_io_end();
                return ESP_ERR_INVALID_STATE;
            }
            FILE *sf = fopen(local_path, "rb");
            size_t rd = sf ? fread(snap, 1, fsize, sf) : 0;
            bool ok_rd = sf && (rd == fsize) && (ferror(sf) == 0);
            if (sf) fclose(sf);
            hal_sdcard_op_unlock();
            if (!ok_rd) {
                free(snap);
                hal_sdcard_io_end();
                return ESP_ERR_NOT_FOUND;
            }
            have_snap = true;
            hal_sdcard_io_end();
            io_held = false;
        }
    }

    if (!have_snap) {
        f = fopen(local_path, "rb");
        if (!f) {
            hal_sdcard_io_end();
            return ESP_ERR_NOT_FOUND;
        }
    }

    char *url = nc_alloc(NC_URL_MAX);
    uint8_t *chunk = have_snap ? NULL : nc_alloc(NC_STREAM_CHUNK);
    if (!url || (!have_snap && !chunk)) {
        free(url); free(chunk); free(snap);
        if (f) fclose(f);
        if (io_held) hal_sdcard_io_end();
        return ESP_ERR_NO_MEM;
    }

    build_dav_url(url, NC_URL_MAX, nc, rel_path, false);

    char mtime_hdr[32];
    snprintf(mtime_hdr, sizeof(mtime_hdr), "%lld", (long long)st.st_mtime);

    esp_err_t err = ESP_FAIL;
    for (int attempt = 0; attempt < 2; attempt++) {
        if (f) fseek(f, 0, SEEK_SET);
        if (hctx) hctx->last_etag[0] = '\0';
        esp_http_client_set_url(cli, url);
        esp_http_client_set_method(cli, HTTP_METHOD_PUT);
        if (!set_write_condition(cli, expected)) { err = ESP_FAIL; break; }
        esp_http_client_delete_header(cli, "Depth");
        esp_http_client_delete_header(cli, "Content-Type");
        if (st.st_mtime > 0) {
            esp_http_client_set_header(cli, "X-OC-Mtime", mtime_hdr);
        }

        err = esp_http_client_open(cli, (int)fsize);
        if (err == ESP_OK) {
            size_t sent_total = 0;
            while (sent_total < fsize) {
                const uint8_t *src_buf = NULL;
                size_t rd = 0;
                size_t want = fsize - sent_total;
                if (want > NC_STREAM_CHUNK) want = NC_STREAM_CHUNK;

                if (have_snap) {
                    src_buf = snap + sent_total;
                    rd = want;
                } else {
                    if (!hal_sdcard_op_lock(5000)) {
                        err = ESP_FAIL;
                        break;
                    }
                    rd = fread(chunk, 1, want, f);
                    hal_sdcard_op_unlock();
                    if (rd == 0) {
                        err = ESP_FAIL;
                        break;
                    }
                    src_buf = chunk;
                }

                size_t off = 0;
                while (off < rd) {
                    int wr = esp_http_client_write(cli, (const char *)(src_buf + off), (int)(rd - off));
                    if (wr <= 0) {
                        err = ESP_FAIL;
                        break;
                    }
                    off += (size_t)wr;
                }
                if (err != ESP_OK) break;
                sent_total += rd;
            }
            if (err == ESP_OK) {
                int hdr = esp_http_client_fetch_headers(cli);
                int status = esp_http_client_get_status_code(cli);
                if (hdr >= 0 && status > 0) {
                    if (out_http) *out_http = status;
                    char tmp[256];
                    while (esp_http_client_read(cli, tmp, sizeof(tmp)) > 0) {}
                    if (status == 200 || status == 201 || status == 204) {
                        if (hctx && out_etag && out_etag_sz) {
                            snprintf(out_etag, out_etag_sz, "%s", hctx->last_etag);
                        }
                        ESP_LOGI(TAG, "Uploaded %s (%u B) -> HTTP %d", rel_path, (unsigned)fsize, status);
                    } else {
                        ESP_LOGW(TAG, "Upload failed for %s: http=%d", rel_path, status);
                        err = ESP_FAIL;
                    }
                    break;
                }
                err = ESP_FAIL;
            }
        }
        esp_http_client_close(cli);
    }

    if (f) fclose(f);
    if (io_held) hal_sdcard_io_end();
    free(snap);
    free(chunk);
    free(url);
    return err;
}

/* ==================== INCREMENTAL SYNC CACHE ==================== */
typedef struct {
    esp_http_client_handle_t cli;
    nc_http_ctx_t    *hctx;
    nc_cache_entry_t *items;
    uint16_t         *path_index;  /* 1-based item numbers, zero means unused */
    size_t            count;
    size_t            cap;
    char            (*dirs)[256];
    size_t            dir_count;
    char              root_etag[64];
    char              root_dec_path[512];
    unsigned          conflicts;
    bool              remote_incomplete; /* True if any remote dir/entry could not be fully enumerated */
    bool              local_io_err;      /* True if any SD read/mount error occurred during sync (#33) */
    bool              is_auto;           /* True for background auto-sync (modes 3/4): yield to user */
} nc_sync_ctx_t;

static void nc_yield_for_user_activity(const nc_sync_ctx_t *ctx)
{
    if (!ctx || !ctx->is_auto) return;
    int waited_ms = 0;
    while (waited_ms < 20000 && hal_sdcard_is_mounted() &&
           hal_power_get_state() != HAL_PWR_SLEEP &&
           (g3k_screenshot_is_busy() || hal_power_idle_ms() < NC_MID_SYNC_IDLE_MS)) {
        vTaskDelay(pdMS_TO_TICKS(200));
        waited_ms += 200;
    }
}

/* Both capacities are powers of two. Keep the index at most half full so
 * probes always reach an empty slot. Offsets survive reallocating items. */
_Static_assert(NC_CACHE_HARD_MAX <= UINT16_MAX, "sync index entry size");
_Static_assert((NC_CACHE_INIT_CAP & (NC_CACHE_INIT_CAP - 1)) == 0 &&
               (NC_CACHE_HARD_MAX & (NC_CACHE_HARD_MAX - 1)) == 0, "sync index capacity");

static size_t cache_slot(const nc_sync_ctx_t *ctx, const char *rel)
{
    uint32_t hash = 2166136261u;
    for (const unsigned char *p = (const unsigned char *)rel; *p; ++p) {
        hash = (hash ^ *p) * 16777619u;
    }
    const size_t mask = 2 * ctx->cap - 1;
    size_t slot = hash & mask;
    while (ctx->path_index[slot]) {
        size_t i = ctx->path_index[slot] - 1;
        if (strcmp(ctx->items[i].rel, rel) == 0) break;
        slot = (slot + 1) & mask;
    }
    return slot;
}

static void cache_index_add(nc_sync_ctx_t *ctx, size_t i)
{
    if (!ctx->path_index) return;
    size_t slot = cache_slot(ctx, ctx->items[i].rel);
    /* Preserve the first match if the cache file has duplicate paths. */
    if (!ctx->path_index[slot]) ctx->path_index[slot] = (uint16_t)(i + 1);
}

static void cache_reindex(nc_sync_ctx_t *ctx)
{
    if (!ctx->path_index) return;
    memset(ctx->path_index, 0, 2 * ctx->cap * sizeof(*ctx->path_index));
    for (size_t i = 0; i < ctx->count; i++) cache_index_add(ctx, i);
}

static void cache_free(nc_sync_ctx_t *ctx)
{
    free(ctx->path_index);
    free(ctx->items);
    ctx->path_index = NULL;
    ctx->items = NULL;
    ctx->count = ctx->cap = 0;
}

static bool cache_ensure_cap(nc_sync_ctx_t *ctx, size_t need)
{
    if (need <= ctx->cap) return true;
    if (need > NC_CACHE_HARD_MAX) return false;
    size_t ncap = ctx->cap ? ctx->cap * 2 : NC_CACHE_INIT_CAP;
    while (ncap < need) ncap *= 2;
    if (ncap > NC_CACHE_HARD_MAX) ncap = NC_CACHE_HARD_MAX;

    /* Prioritize the entries. If PSRAM is tight, retain linear lookup. */
    free(ctx->path_index);
    ctx->path_index = NULL;
    nc_cache_entry_t *ni = heap_caps_realloc(ctx->items, ncap * sizeof(nc_cache_entry_t),
                                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!ni) ni = realloc(ctx->items, ncap * sizeof(nc_cache_entry_t));
    if (!ni) return false;
    ctx->items = ni;
    ctx->cap   = ncap;
    ctx->path_index = heap_caps_malloc(2 * ncap * sizeof(*ctx->path_index),
                                       MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    cache_reindex(ctx);
    return true;
}

static bool cache_load(nc_sync_ctx_t *ctx, const char *dest_url)
{
    ctx->count        = 0;
    cache_reindex(ctx);
    ctx->root_etag[0] = '\0';
    if (!dest_url || !dest_url[0]) return false;

    FILE *f = fopen(NC_SYNC_STATE_FILE, "rb");
    if (!f) {
        if (errno != ENOENT) ctx->local_io_err = true;
        return false;
    }

    char *line = nc_alloc(NC_URL_MAX + 64);
    if (!line) {
        ctx->local_io_err = true;
        fclose(f);
        return false;
    }

    /* Require matching destination header (#DEST\t<dav_root_url>) so switching
     * servers, accounts, or remote folders invalidates stale cache entries. */
    bool dest_ok = false;
    if (fgets(line, NC_URL_MAX + 64, f)) {
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\r' || line[len - 1] == '\n')) line[--len] = '\0';
        if (strncmp(line, "#DEST\t", 6) == 0 && strcmp(line + 6, dest_url) == 0) {
            dest_ok = true;
        }
    }
    if (!dest_ok) {
        if (ferror(f)) ctx->local_io_err = true;
        ESP_LOGI(TAG, "Sync cache destination changed; rebuilding index");
        free(line);
        fclose(f);
        return false;
    }

    while (fgets(line, NC_URL_MAX + 64, f)) {
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\r' || line[len - 1] == '\n')) line[--len] = '\0';
        if (strncmp(line, "#ETAG\t", 6) == 0) {
            snprintf(ctx->root_etag, sizeof(ctx->root_etag), "%s", line + 6);
            continue;
        }
        if (line[0] == '#') continue;

        char *t1 = strchr(line, '\t');
        if (!t1) continue;
        *t1++ = '\0';
        char *t2 = strchr(t1, '\t');
        if (!t2) continue;
        *t2++ = '\0';

        char *t3 = strchr(t2, '\t');
        if (!t3) continue;
        *t3++ = '\0';
        const char *etag_s = t2;
        const char *rel_s  = t3;
        if (!rel_s[0]) continue;
        if (!cache_ensure_cap(ctx, ctx->count + 1)) {
            ctx->local_io_err = true;
            break;
        }

        nc_cache_entry_t *e = &ctx->items[ctx->count++];
        memset(e, 0, sizeof(*e));
        e->size  = (uint32_t)strtoul(line, NULL, 10);
        e->mtime = (int64_t)strtoll(t1, NULL, 10);
        snprintf(e->etag, sizeof(e->etag), "%s", etag_s);
        snprintf(e->rel,  sizeof(e->rel),  "%s", rel_s);
        cache_index_add(ctx, ctx->count - 1);
    }
    if (ferror(f)) ctx->local_io_err = true;
    free(line);
    fclose(f);
    return !ctx->local_io_err;
}

static void cache_save(const nc_sync_ctx_t *ctx, const char *dest_url)
{
    if (!dest_url || !dest_url[0]) return;
    char tmp_path[128];
    char bak_path[128];
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", NC_SYNC_STATE_FILE);
    snprintf(bak_path, sizeof(bak_path), "%s.bak", NC_SYNC_STATE_FILE);
    FILE *f = fopen(tmp_path, "wb");
    if (!f) return;

    bool io_err = (fprintf(f, "#DEST\t%s\n", dest_url) < 0);
    if (!io_err && ctx->root_etag[0]) {
        io_err = (fprintf(f, "#ETAG\t%s\n", ctx->root_etag) < 0);
    }
    for (size_t i = 0; i < ctx->count && !io_err; i++) {
        if (fprintf(f, "%lu\t%lld\t%s\t%s\n",
                    (unsigned long)ctx->items[i].size,
                    (long long)ctx->items[i].mtime,
                    ctx->items[i].etag,
                    ctx->items[i].rel) < 0) {
            io_err = true;
        }
    }
    if (!io_err && (ferror(f) != 0 || fflush(f) != 0 || fsync(fileno(f)) != 0)) {
        io_err = true;
    }
    if (fclose(f) != 0) io_err = true;
    if (io_err) {
        unlink(tmp_path);
        return;
    }

    struct stat st;
    bool had_orig = (stat(NC_SYNC_STATE_FILE, &st) == 0);
    if (had_orig) {
        unlink(bak_path);
        if (rename(NC_SYNC_STATE_FILE, bak_path) != 0) {
            unlink(tmp_path);
            return;
        }
    }
    if (rename(tmp_path, NC_SYNC_STATE_FILE) != 0) {
        if (had_orig) rename(bak_path, NC_SYNC_STATE_FILE);
        unlink(tmp_path);
        return;
    }
    if (had_orig) unlink(bak_path);
}

static nc_cache_entry_t *cache_find(nc_sync_ctx_t *ctx, const char *rel)
{
    if (ctx->path_index) {
        uint16_t entry = ctx->path_index[cache_slot(ctx, rel)];
        return entry ? &ctx->items[entry - 1] : NULL;
    }
    for (size_t i = 0; i < ctx->count; i++) {
        if (strcmp(ctx->items[i].rel, rel) == 0) return &ctx->items[i];
    }
    return NULL;
}

static bool cache_is_unchanged(nc_sync_ctx_t *ctx, const char *rel, uint32_t sz, int64_t mt)
{
    nc_cache_entry_t *e = cache_find(ctx, rel);
    if (!e) return false;
    e->seen = true;
    return (e->size == sz && e->mtime == mt);
}

static void cache_update(nc_sync_ctx_t *ctx, const char *rel, uint32_t sz, int64_t mt,
                         const char *etag, bool remote_seen, bool handled)
{
    nc_cache_entry_t *e = cache_find(ctx, rel);
    if (e) {
        e->size        = sz;
        e->mtime       = mt;
        e->seen        = true;
        e->remote_seen = remote_seen;
        e->handled     = handled;
        snprintf(e->etag, sizeof(e->etag), "%s", etag ? etag : "");
        return;
    }
    if (cache_ensure_cap(ctx, ctx->count + 1)) {
        e = &ctx->items[ctx->count++];
        memset(e, 0, sizeof(*e));
        e->size        = sz;
        e->mtime       = mt;
        e->seen        = true;
        e->remote_seen = remote_seen;
        e->handled     = handled;
        if (etag && etag[0]) snprintf(e->etag, sizeof(e->etag), "%s", etag);
        snprintf(e->rel, sizeof(e->rel), "%s", rel);
        cache_index_add(ctx, ctx->count - 1);
    }
}

/* A conflict discovered by a conditional PUT also needs a fresh GET. Keep
 * the downloaded version at the original path and upload the sibling create-only.
 * An interrupted sibling upload remains an ordinary unsynced local file. */
static bool upload_checked(nc_sync_ctx_t *ctx, const g3k_nextcloud_state_t *nc,
                           const char *path, const char *rel, const struct stat *st,
                           const char *expected, int *http)
{
    char tag[64] = {0};
    if (nc_upload_file_to_rel(ctx->cli, ctx->hctx, nc, path, rel, expected,
                              tag, sizeof(tag), http) == ESP_OK) {
        cache_update(ctx, rel, st->st_size, st->st_mtime, tag, true, true);
        return true;
    }
    if (*http != 412 || strncmp(path, G3K_DIR_ROOT "/", strlen(G3K_DIR_ROOT) + 1)) return false;
    char *copy = nc_alloc(NC_PATH_MAX);
    if (!copy) return false;
    bool ok = false;
    ctx->hctx->last_etag[0] = '\0';
    if (nc_download_file_from_rel(ctx->cli, nc, rel, path, 0, NULL,
                                  st, true, copy, http) == ESP_OK && copy[0]) {
        ctx->conflicts++;
        struct stat current;
        if (stat(path, &current) == 0) {
            cache_update(ctx, rel, current.st_size, current.st_mtime,
                         ctx->hctx->last_etag, true, true);
        }
        const char *copy_rel = copy + strlen(G3K_DIR_ROOT) + 1;
        if (stat(copy, &current) == 0 &&
            nc_upload_file_to_rel(ctx->cli, ctx->hctx, nc, copy, copy_rel, NULL,
                                  tag, sizeof(tag), http) == ESP_OK) {
            cache_update(ctx, copy_rel, current.st_size, current.st_mtime, tag, true, true);
            ok = true;
        }
    }
    free(copy);
    return ok;
}

static bool cache_has_unseen(const nc_sync_ctx_t *ctx)
{
    for (size_t i = 0; i < ctx->count; i++) {
        if (!ctx->items[i].seen) return true;
    }
    return false;
}

static esp_err_t nc_delete_remote_rel(esp_http_client_handle_t cli,
                                      const g3k_nextcloud_state_t *nc,
                                      const char *rel, const char *etag, int *out_http)
{
    char *url = nc_alloc(NC_URL_MAX);
    if (!url) return ESP_ERR_NO_MEM;
    build_dav_url(url, NC_URL_MAX, nc, rel, false);
    int st = 0;
    esp_err_t err = nc_http_simple(cli, url, HTTP_METHOD_DELETE, etag, &st);
    free(url);
    if (out_http) *out_http = st;
    /* 200/204 = deleted, 404 = already absent */
    if (err == ESP_OK && (st == 200 || st == 204 || st == 404)) {
        ESP_LOGI(TAG, "Deleted remote '%s' (HTTP %d)", rel, st);
        return ESP_OK;
    }
    ESP_LOGW(TAG, "DELETE '%s' failed: err=%d http=%d", rel, err, st);
    return ESP_FAIL;
}

static size_t cache_prune_unseen(nc_sync_ctx_t *ctx)
{
    size_t write_idx = 0;
    size_t pruned    = 0;
    for (size_t i = 0; i < ctx->count; i++) {
        if (ctx->items[i].seen) {
            if (write_idx != i) ctx->items[write_idx] = ctx->items[i];
            write_idx++;
        } else {
            pruned++;
        }
    }
    ctx->count = write_idx;
    if (pruned) cache_reindex(ctx);
    return pruned;
}

static bool ensure_remote_dir(const g3k_nextcloud_state_t *nc, nc_sync_ctx_t *ctx, const char *rel_dir)
{
    if (!rel_dir || !rel_dir[0]) return true;
    for (size_t i = 0; i < ctx->dir_count; i++) {
        if (strcmp(ctx->dirs[i], rel_dir) == 0) return true;
    }

    char *url = nc_alloc(NC_URL_MAX);
    if (!url) return false;

    char part[256] = {0};
    const char *p = rel_dir;
    bool ok = true;
    while (*p) {
        const char *sl = strchr(p, '/');
        size_t len = sl ? (size_t)(sl - rel_dir) : strlen(rel_dir);
        if (len >= sizeof(part)) len = sizeof(part) - 1;
        memcpy(part, rel_dir, len);
        part[len] = '\0';

        bool known = false;
        for (size_t i = 0; i < ctx->dir_count; i++) {
            if (strcmp(ctx->dirs[i], part) == 0) { known = true; break; }
        }
        if (!known) {
            build_dav_url(url, NC_URL_MAX, nc, part, true);
            int st = 0;
            esp_err_t err = nc_http_simple(ctx->cli, url, HTTP_METHOD_MKCOL, NULL, &st);
            if (err == ESP_OK && (st == 201 || st == 405 || st == 200 || st == 204 || st == 301)) {
                if (ctx->dir_count < NC_DIR_CACHE_MAX) {
                    snprintf(ctx->dirs[ctx->dir_count++], 256, "%s", part);
                }
            } else {
                ESP_LOGW(TAG, "MKCOL '%s' failed: err=%d http=%d", part, err, st);
                ok = false;
                break;
            }
        }
        if (!sl) break;
        p = sl + 1;
    }

    free(url);
    return ok;
}

/* Verify SD card is mounted and workspace index is readable right now before trusting
 * a local ENOENT enough to issue a destructive WebDAV DELETE on Nextcloud (#33). */
static bool nc_sd_healthy_for_remote_delete(void)
{
    if (!hal_sdcard_is_mounted()) return false;
    struct stat st;
    if (stat(G3K_DIR_ROOT, &st) != 0 || !S_ISDIR(st.st_mode)) return false;
    if (stat(NC_SYNC_STATE_FILE, &st) != 0 || !S_ISREG(st.st_mode)) return false;
    return (access(NC_SYNC_STATE_FILE, R_OK) == 0);
}

/* Scan entire local tree: marks all present cached entries as seen=true, and returns true
 * if any local file is new or modified (caller checks cache_has_unseen() for local deletions).
 * Sets *out_io_err=true on any SD read/mount error so caller never misinterprets I/O failure
 * as local file deletions (#33). */
static bool scan_local_changes(nc_sync_ctx_t *ctx,
                               const char *local_dir, const char *rel_dir, int depth,
                               bool *out_io_err)
{
    if (depth > NC_MAX_DEPTH || !hal_sdcard_is_mounted()) {
        if (out_io_err) *out_io_err = true;
        return false;
    }
    errno = 0;
    DIR *d = opendir(local_dir);
    if (!d) {
        if (errno != ENOENT && out_io_err) *out_io_err = true;
        if (depth == 0 && out_io_err) *out_io_err = true;
        return false;
    }

    char *full = nc_alloc(NC_PATH_MAX);
    char *rel  = nc_alloc(256);
    bool changed = false;

    if (!full || !rel) {
        if (out_io_err) *out_io_err = true;
    } else {
        struct dirent *ent;
        while (1) {
            errno = 0;
            ent = readdir(d);
            if (!ent) {
                if (errno != 0 && out_io_err) *out_io_err = true;
                break;
            }
            if (should_skip_name(ent->d_name)) continue;
            if (strlen(ent->d_name) >= 128 ||
                snprintf(full, NC_PATH_MAX, "%s/%s", local_dir, ent->d_name) >= NC_PATH_MAX ||
                snprintf(rel, 256, "%s%s%s", rel_dir, *rel_dir ? "/" : "", ent->d_name) >= 256) {
                if (out_io_err) *out_io_err = true;
                break;
            }

            struct stat st;
            errno = 0;
            if (stat(full, &st) != 0) {
                if (errno != ENOENT && out_io_err) *out_io_err = true;
                continue;
            }
            if (S_ISDIR(st.st_mode)) {
                if (scan_local_changes(ctx, full, rel, depth + 1, out_io_err)) changed = true;
            } else if (S_ISREG(st.st_mode)) {
                if (!cache_is_unchanged(ctx, rel, (uint32_t)st.st_size, (int64_t)st.st_mtime)) {
                    changed = true;
                }
            }
        }
    }
    free(rel);
    free(full);
    closedir(d);
    return changed;
}

/* Pass A: Walk remote_dir recursively.
 * - Pulls new or newer server files (newer overwrites local)
 * - Stages local deletions for conditional DELETE after both walks succeed */
static void sync_remote_dir_recursive(const g3k_nextcloud_state_t *nc, nc_sync_ctx_t *ctx,
                                      const char *rel_dir, int depth,
                                      int *downloaded, int *deleted_remote,
                                      int *skipped, int *failed, int *last_http)
{
    if (depth > NC_MAX_DEPTH) {
        (*failed)++;
        ctx->remote_incomplete = true;
        return;
    }

    char *dir_url = nc_alloc(NC_URL_MAX);
    if (!dir_url) { ctx->remote_incomplete = true; (*failed)++; return; }
    build_dav_url(dir_url, NC_URL_MAX, nc, rel_dir, true);

    nc_remote_entry_t *entries = NULL;
    size_t count = 0;
    int http = 0;
    bool dir_incomplete = false;
    esp_err_t err = nc_propfind_dir(ctx->cli, dir_url, ctx->root_dec_path,
                                    rel_dir, &entries, &count, &http, &dir_incomplete);
    free(dir_url);

    if (dir_incomplete) {
        free(entries);
        ctx->remote_incomplete = true;
        (*failed)++;
        return;
    }

    if (err != ESP_OK) {
        ctx->remote_incomplete = true;
        if (http > 0) *last_http = http;
        (*failed)++;
        return;
    }

    char *local_path = nc_alloc(NC_PATH_MAX);
    if (!local_path) {
        free(entries);
        ctx->remote_incomplete = true;
        (*failed)++;
        return;
    }

    for (size_t i = 0; i < count && !*failed && !ctx->remote_incomplete; i++) {
        const nc_remote_entry_t *re = &entries[i];
        if (re->is_dir) {
            if (ctx->dir_count < NC_DIR_CACHE_MAX) {
                bool known = false;
                for (size_t k = 0; k < ctx->dir_count; k++) {
                    if (strcmp(ctx->dirs[k], re->rel) == 0) { known = true; break; }
                }
                if (!known) snprintf(ctx->dirs[ctx->dir_count++], 256, "%s", re->rel);
            }
            sync_remote_dir_recursive(nc, ctx, re->rel, depth + 1,
                                      downloaded, deleted_remote, skipped, failed, last_http);
            continue;
        }

        snprintf(local_path, NC_PATH_MAX, "%s/%s", G3K_DIR_ROOT, re->rel);
        struct stat st;
        errno = 0;
        int stat_rc  = stat(local_path, &st);
        int stat_err = (stat_rc != 0) ? errno : 0;
        bool has_local = (stat_rc == 0 && S_ISREG(st.st_mode));
        nc_cache_entry_t *c = cache_find(ctx, re->rel);
        if (c) c->remote_seen = true;

        if ((stat_rc != 0 && stat_err != ENOENT) || (stat_rc == 0 && !has_local)) {
            ctx->local_io_err = true;
            (*failed)++;
            break;
        }

        /* Old caches stripped quotes. Upgrade only against the same current strong token. */
        if (c && c->etag[0] && !strong_etag(c->etag) && strong_etag(re->etag) &&
            strlen(c->etag) + 2 == strlen(re->etag) &&
            !strncmp(c->etag, re->etag + 1, strlen(c->etag))) {
            snprintf(c->etag, sizeof(c->etag), "%s", re->etag);
        }
        bool remote_changed = (!c || !c->etag[0] || !re->etag[0] || strcmp(re->etag, c->etag) != 0);

        bool should_download = false;
        bool preserve = false;
        if (!has_local) {
            if (c && !remote_changed) {
                c->delete_remote = true;
                continue;
            }
            /* New server file (!c) or server updated after local delete (remote_changed) -> pull */
            should_download = true;
        } else {
            uint32_t lsz = (uint32_t)st.st_size;
            int64_t  lmt = (int64_t)st.st_mtime;
            bool local_changed = (!c || c->size != lsz || c->mtime != lmt);

            if (!local_changed && !remote_changed) {
                /* Already in sync */
                c->seen    = true;
                c->handled = true;
                (*skipped)++;
            } else if (!local_changed && remote_changed) {
                /* Only server changed -> pull */
                should_download = true;
            } else if (local_changed && !remote_changed && strong_etag(c->etag)) {
                /* Only local changed and the server supports conditional replacement. */
            } else if (c) {
                /* Both changed, or the server supplied no usable write validator. */
                preserve = true;
                should_download = true;
            } else {
                /* First sync has no shared baseline. Keep existing FAT time tolerance. */
                if (re->mtime > lmt + 2) {
                    should_download = true;
                } else if (lmt > re->mtime + 2) {
                    /* Local is strictly newer -> leave for Pass B upload */
                } else if (re->size == lsz) {
                    /* Same mtime (within 2s) and identical size -> adopt server ETag without transfer */
                    cache_update(ctx, re->rel, lsz, lmt, re->etag, true, true);
                    (*skipped)++;
                } else if (re->mtime >= lmt) {
                    should_download = true;
                }
            }
        }

        if (should_download) {
            nc_yield_for_user_activity(ctx);
            int dhttp = 0;
            char *copy = nc_alloc(NC_PATH_MAX);
            struct stat nst;
            if (copy && nc_download_file_from_rel(ctx->cli, nc, re->rel, local_path,
                    re->mtime, re->etag, has_local ? &st : NULL, preserve, copy, &dhttp) == ESP_OK &&
                    stat(local_path, &nst) == 0) {
                cache_update(ctx, re->rel, nst.st_size, nst.st_mtime, re->etag, true, true);
                if (copy[0]) ctx->conflicts++;
                (*downloaded)++;
            } else {
                if (dhttp > 0) *last_http = dhttp;
                (*failed)++;
            }
            free(copy);
            if (*failed) break;
        }
    }

    free(local_path);
    free(entries);
}

/* Pass B: Walk local /sdcard/Gadget3000 recursively.
 * - Stages remote deletions when Pass A completed cleanly and local file is unchanged
 * - Uploads new or locally-modified files */
static void sync_local_dir_recursive(const g3k_nextcloud_state_t *nc, nc_sync_ctx_t *ctx,
                                     const char *local_dir, const char *rel_dir,
                                     bool remote_walk_complete, int depth,
                                     int *uploaded, int *deleted_local,
                                     int *skipped, int *failed, int *last_http)
{
    if (*failed || ctx->remote_incomplete) return;
    if (depth > NC_MAX_DEPTH || !hal_sdcard_is_mounted()) {
        ctx->local_io_err = true;
        (*failed)++;
        return;
    }
    errno = 0;
    DIR *d = opendir(local_dir);
    if (!d) {
        if (errno != ENOENT || depth == 0) {
            ctx->local_io_err = true;
            (*failed)++;
        }
        return;
    }

    char *full = nc_alloc(NC_PATH_MAX);
    char *rel  = nc_alloc(256);
    if (!full || !rel) {
        ctx->local_io_err = true;
        (*failed)++;
        free(full); free(rel); closedir(d);
        return;
    }

    struct dirent *ent;
    while (!*failed) {
        errno = 0;
        ent = readdir(d);
        if (!ent) {
            if (errno != 0) {
                ctx->local_io_err = true;
                (*failed)++;
            }
            break;
        }
        if (should_skip_name(ent->d_name)) continue;

        if (strlen(ent->d_name) >= 128 ||
            snprintf(full, NC_PATH_MAX, "%s/%s", local_dir, ent->d_name) >= NC_PATH_MAX ||
            snprintf(rel, 256, "%s%s%s", rel_dir, *rel_dir ? "/" : "", ent->d_name) >= 256) {
            ctx->local_io_err = true;
            (*failed)++;
            break;
        }

        struct stat st;
        errno = 0;
        if (stat(full, &st) != 0) {
            if (errno != ENOENT) {
                ctx->local_io_err = true;
                (*failed)++;
            }
            continue;
        }

        if (S_ISDIR(st.st_mode)) {
            sync_local_dir_recursive(nc, ctx, full, rel, remote_walk_complete, depth + 1,
                                     uploaded, deleted_local, skipped, failed, last_http);
        } else if (S_ISREG(st.st_mode)) {
            uint32_t fsz = (uint32_t)st.st_size;
            int64_t  fmt = (int64_t)st.st_mtime;
            nc_cache_entry_t *c = cache_find(ctx, rel);
            if (c) {
                if (c->delete_remote) {
                    /* Reappeared while scanning. Reconcile it on the next sync. */
                    (*failed)++;
                    break;
                }
                /* Never re-upload what Pass A just downloaded or confirmed identical */
                if (c->handled) {
                    c->seen = true;
                    continue;
                }
                bool local_unchanged = (c->size == fsz && c->mtime == fmt);
                if (remote_walk_complete && !c->remote_seen) {
                    if (local_unchanged) {
                        c->delete_local = true;
                        continue;
                    }
                    /* Deleted on server but edited locally -> local edit wins, re-upload below */
                } else if (local_unchanged) {
                    c->seen = true;
                    (*skipped)++;
                    continue;
                }
                c->seen = true;
            }
            nc_yield_for_user_activity(ctx);
            if (rel_dir && rel_dir[0]) {
                if (!ensure_remote_dir(nc, ctx, rel_dir)) {
                    (*failed)++;
                    continue;
                }
            }
            int http = 0;
            const char *expected = (c && (!remote_walk_complete || c->remote_seen)) ? c->etag : NULL;
            if (upload_checked(ctx, nc, full, rel, &st, expected, &http)) {
                (*uploaded)++;
            } else {
                if (http > 0) *last_http = http;
                (*failed)++;
                break;
            }
        }
    }

    free(rel);
    free(full);
    closedir(d);
}

/* Both walks must finish before the first deletion. Never hold the display
 * lock across a network request. Recheck local state immediately before commit. */
static bool commit_deletions(nc_sync_ctx_t *ctx, const g3k_nextcloud_state_t *nc,
                             int *deleted_local, int *deleted_remote, int *last_http)
{
    for (size_t i = 0; i < ctx->count; ++i) {
        nc_cache_entry_t *c = &ctx->items[i];
        if (!c->delete_local && !c->delete_remote) continue;
        char path[NC_PATH_MAX];
        snprintf(path, sizeof(path), "%s/%s", G3K_DIR_ROOT, c->rel);
        struct stat st;
        if (!nc_sd_healthy_for_remote_delete() || !bsp_display_lock(1000)) return false;
        bool ok = !app_markdown_has_path(path);
        if (ok && c->delete_local) {
            ok = stat(path, &st) == 0 && S_ISREG(st.st_mode) &&
                 st.st_size == c->size && st.st_mtime == c->mtime && unlink(path) == 0;
        } else if (ok) {
            ok = stat(path, &st) != 0 && errno == ENOENT;
        }
        bsp_display_unlock();
        if (!ok) return false;
        if (c->delete_local) {
            (*deleted_local)++;
        } else {
            if (nc_delete_remote_rel(ctx->cli, nc, c->rel, c->etag, last_http) != ESP_OK) return false;
            (*deleted_remote)++;
        }
        c->seen = false;
    }
    return true;
}

static void nc_set_status(g3k_nc_status_t st, const char *msg)
{
    g3k_state_lock();
    g3k_state_t *s = g3k_state_get();
    s->nextcloud.status = st;
    snprintf(s->nextcloud.last_sync_msg, sizeof(s->nextcloud.last_sync_msg), "%s", msg);
    g3k_state_unlock();
    if (st == G3K_NC_ERROR) {
        ESP_LOGW(TAG, "Status -> ERROR: %s", msg ? msg : "");
        hal_tab5_kbd_notify_sync_error();
    }
}

static void nc_worker_task(void *arg)
{
    nc_job_t *job = (nc_job_t *)arg;

    g3k_state_lock();
    g3k_nextcloud_state_t nc = g3k_state_get()->nextcloud;
    bool wifi_ok = g3k_state_is_online(g3k_state_get());
    bool sd_ok   = g3k_state_get()->sdcard.mounted;
    g3k_state_unlock();

    if (nc.url[0] == '\0' || nc.username[0] == '\0') {
        nc_set_status(G3K_NC_UNCONFIGURED, "Not configured");
        goto done;
    }
    if (!wifi_ok) {
        if (job->mode == 1 || job->mode == 2) nc_set_status(G3K_NC_ERROR, "No Wi-Fi");
        goto done;
    }

    char *root_url = nc_alloc(NC_URL_MAX);
    if (!root_url) {
        nc_set_status(G3K_NC_ERROR, "Out of memory");
        goto done;
    }
    char dav_user[96];
    g3k_nextcloud_resolve_dav_user(&nc, dav_user, sizeof(dav_user));
    build_dav_url(root_url, NC_URL_MAX, &nc, NULL, true);

    /* Mode 1 (manual full bi-dir), 2 (single upload),
     * 3 (auto bi-dir check: local + remote ETag), 4 (remote-only ETag check from notify_push) */
    bool check_local  = (job->mode == 1 || job->mode == 3);
    bool check_remote = (job->mode == 1 || job->mode == 3 || job->mode == 4);

    if ((check_local || check_remote) && !sd_ok) {
        if (job->mode == 1) nc_set_status(G3K_NC_ERROR, "No SD card");
        free(root_url);
        goto done;
    }

    nc_http_ctx_t hctx = {0};
    esp_http_client_handle_t session = nc_session_open(&nc, root_url, &hctx);
    if (!session) {
        free(root_url);
        nc_set_status(G3K_NC_ERROR, "Out of memory");
        goto done;
    }

    /* For automatic modes (3/4), do a silent ETag + local pre-check BEFORE flashing the spinner!
     * If remote_dir's ETag is unchanged AND no local files changed, exit cleanly with 0 UI flicker. */
    bool need_remote_walk = (job->mode == 1);
    bool need_local_walk  = (job->mode == 1);
    char live_root_etag[64] = {0};
    bool have_live_etag = false;
    bool new_collection = false;

    if (job->mode == 3 || job->mode == 4) {
        nc_sync_ctx_t pre = {0};
        bool dest_matched = cache_load(&pre, root_url);

        if (check_local) {
            bool local_io_err   = pre.local_io_err;
            bool local_modified = scan_local_changes(&pre, G3K_DIR_ROOT, "", 0, &local_io_err);
            if (local_io_err) {
                ESP_LOGW(TAG, "SD read error during local scan — aborting sync to protect remote");
                nc_set_status(G3K_NC_ERROR, "SD read error");
                if (s_err_streak < 6) s_err_streak++;
                cache_free(&pre);
                free(root_url);
                esp_http_client_close(session);
                esp_http_client_cleanup(session);
                goto done;
            }
            bool local_deleted  = dest_matched && cache_has_unseen(&pre);
            need_local_walk = local_modified || local_deleted;
            if (local_modified && !need_remote_walk) {
                /* Reconcile legacy or missing validators before a conditional upload. */
                for (size_t i = 0; i < pre.count; i++) {
                    if (!strong_etag(pre.items[i].etag)) { need_remote_walk = true; break; }
                }
            }
            if (local_deleted) {
                /* Must run Pass A to verify remote ETag before propagating local deletions */
                need_remote_walk = true;
                ESP_LOGI(TAG, "Local file deletion(s) detected, scheduling 3-way sync");
            }
        }

        if (check_remote) {
            int pstatus = 0;
            esp_err_t perr = nc_propfind_etag(session, root_url,
                                              live_root_etag, sizeof(live_root_etag), &pstatus);
            if (perr == ESP_OK && pstatus == 404) {
                ESP_LOGW(TAG, "PROPFIND root %s -> 404; attempting MKCOL", root_url);
                int mk_st = 0;
                nc_http_simple(session, root_url, HTTP_METHOD_MKCOL, NULL, &mk_st);
                new_collection = mk_st == 201;
                if (new_collection) need_remote_walk = true;
                ESP_LOGW(TAG, "MKCOL root %s -> HTTP %d", root_url, mk_st);
                perr = nc_propfind_etag(session, root_url,
                                        live_root_etag, sizeof(live_root_etag), &pstatus);
            }
            if (perr == ESP_OK && pstatus >= 200 && pstatus < 300) {
                have_live_etag = true;
                if (!dest_matched || !pre.root_etag[0] || !live_root_etag[0] ||
                    strcmp(live_root_etag, pre.root_etag) != 0) {
                    need_remote_walk = true;
                    ESP_LOGI(TAG, "Sync folder ETag changed ('%s' -> '%s'), syncing",
                             pre.root_etag, live_root_etag);
                } else {
                    ESP_LOGI(TAG, "Sync folder ETag unchanged ('%s')", live_root_etag);
                }
            } else {
                ESP_LOGW(TAG, "PROPFIND root failed for %s: err=%d http=%d", root_url, perr, pstatus);
                /* Network/auth failure on ETag check */
                char msg[64];
                snprintf(msg, sizeof(msg), "Error (HTTP %d)", pstatus);
                nc_set_status(G3K_NC_ERROR, msg);
                if (s_err_streak < 6) s_err_streak++;
                cache_free(&pre);
                free(root_url);
                esp_http_client_close(session);
                esp_http_client_cleanup(session);
                goto done;
            }
        }

        cache_free(&pre);

        if (!need_local_walk && !need_remote_walk) {
            s_err_streak = 0;
            if (nc.status != G3K_NC_SYNCED) nc_set_status(G3K_NC_SYNCED, "Up to date");
            free(root_url);
            esp_http_client_close(session);
            esp_http_client_cleanup(session);
            goto done;
        }
    }

    s_net_syncing = true;
    nc_set_status(G3K_NC_SYNCING, "Syncing...");

    /* For Manual Sync (1) or Single Upload (2), ensure remote root exists & grab ETag */
    if (!have_live_etag) {
        int status = 0;
        esp_err_t err = nc_propfind_etag(session, root_url,
                                         live_root_etag, sizeof(live_root_etag), &status);
        if (err == ESP_OK && status == 404) {
            ESP_LOGW(TAG, "PROPFIND root %s -> 404; attempting MKCOL", root_url);
            int mk_st = 0;
            nc_http_simple(session, root_url, HTTP_METHOD_MKCOL, NULL, &mk_st);
            new_collection = mk_st == 201;
            ESP_LOGW(TAG, "MKCOL root %s -> HTTP %d", root_url, mk_st);
            err = nc_propfind_etag(session, root_url,
                                   live_root_etag, sizeof(live_root_etag), &status);
        }
        if (err != ESP_OK || status < 200 || status >= 300) {
            ESP_LOGW(TAG, "PROPFIND root failed for %s: err=%d http=%d", root_url, err, status);
            char msg[64];
            snprintf(msg, sizeof(msg), "Error (HTTP %d)", status);
            nc_set_status(G3K_NC_ERROR, msg);
            if (s_err_streak < 6) s_err_streak++;
            free(root_url);
            esp_http_client_close(session);
            esp_http_client_cleanup(session);
            goto done;
        }
        have_live_etag = true;
    }

    if (job->mode == 2) {
        const char *rel = NULL;
        size_t g3k_len = strlen(G3K_DIR_ROOT);
        if (strncmp(job->path, G3K_DIR_ROOT "/", g3k_len + 1) == 0) {
            rel = job->path + g3k_len + 1;
        } else {
            const char *sl = strrchr(job->path, '/');
            rel = sl ? (sl + 1) : job->path;
        }

        nc_sync_ctx_t ctx = {
            .cli  = session,
            .hctx = &hctx,
            .dirs = nc_alloc(256 * NC_DIR_CACHE_MAX),
        };
        if (ctx.dirs) {
            if (!new_collection) cache_load(&ctx, root_url);
            const char *sl = strrchr(rel, '/');
            if (sl && sl > rel) {
                char rdir[256];
                size_t dlen = (size_t)(sl - rel);
                if (dlen >= sizeof(rdir)) dlen = sizeof(rdir) - 1;
                memcpy(rdir, rel, dlen);
                rdir[dlen] = '\0';
                ensure_remote_dir(&nc, &ctx, rdir);
            }
            int http = 0;
            struct stat st;
            nc_cache_entry_t *prior = cache_find(&ctx, rel);
            if (!ctx.local_io_err && stat(job->path, &st) == 0 &&
                upload_checked(&ctx, &nc, job->path, rel, &st, prior ? prior->etag : NULL, &http)) {
                /* Do not pair a single upload with a fresh folder ETag without walking the folder;
                 * invalidating root_etag ensures the next auto-sync catches concurrent remote edits. */
                ctx.root_etag[0] = '\0';
                cache_save(&ctx, root_url);
                s_err_streak = 0;
                nc_set_status(G3K_NC_SYNCED, ctx.conflicts ? "Kept both copies" : "Uploaded");
            } else {
                char msg[64];
                snprintf(msg, sizeof(msg), "Upload failed (%d)", http);
                nc_set_status(G3K_NC_ERROR, msg);
                if (s_err_streak < 6) s_err_streak++;
            }
        }
        cache_free(&ctx);
        free(ctx.dirs);
    } else if (job->mode == 1 || job->mode == 3 || job->mode == 4) {
        bool force = (job->mode == 1);
        nc_sync_ctx_t ctx = {
            .cli     = session,
            .hctx    = &hctx,
            .dirs    = nc_alloc(256 * NC_DIR_CACHE_MAX),
            .is_auto = (job->mode == 3 || job->mode == 4),
        };
        if (!ctx.dirs) {
            nc_set_status(G3K_NC_ERROR, "Out of memory");
            free(root_url);
            esp_http_client_close(session);
            esp_http_client_cleanup(session);
            goto done;
        }
        extract_decoded_url_path(root_url, ctx.root_dec_path, sizeof(ctx.root_dec_path));
        /* A newly created empty collection cannot confirm deletion of old files. */
        bool dest_matched = !new_collection && cache_load(&ctx, root_url);

        int downloaded = 0, uploaded = 0, deleted_remote = 0, deleted_local = 0;
        int skipped = 0, failed = ctx.local_io_err ? 1 : 0, last_http = 0;

        /* Pass A: Pull changes and stage remote deletions. */
        if (!failed && need_remote_walk) {
            sync_remote_dir_recursive(&nc, &ctx, "", 0,
                                      &downloaded, &deleted_remote, &skipped, &failed, &last_http);
        }

        /* Only allow remote-delete -> local-delete when the full remote listing succeeded cleanly */
        bool remote_walk_complete = (need_remote_walk && failed == 0 && !ctx.remote_incomplete);

        /* Pass B: Stage local deletions and push new or modified files. */
        if (!failed && !ctx.remote_incomplete && (need_local_walk || need_remote_walk)) {
            sync_local_dir_recursive(&nc, &ctx, G3K_DIR_ROOT, "", remote_walk_complete, 0,
                                     &uploaded, &deleted_local, &skipped, &failed, &last_http);
        }

        if (remote_walk_complete && !failed && !ctx.local_io_err &&
            !commit_deletions(&ctx, &nc, &deleted_local, &deleted_remote, &last_http)) {
            failed++;
        }
        /* Unseen entries can represent pending deletes. A local-only pass,
         * transport failure or partial inventory never proves disappearance. */
        size_t pruned = remote_walk_complete && !failed && !ctx.local_io_err
                        ? cache_prune_unseen(&ctx) : 0;

        /* Pass C: Only adopt live_root_etag when no remote writes occurred during this pass.
         * After local uploads or remote deletes, invalidate root_etag so the next automatic pass
         * performs a verification walk and catches any concurrent edits from other clients. */
        if (failed == 0 && !ctx.local_io_err) {
            if (uploaded > 0 || deleted_remote > 0) {
                ctx.root_etag[0] = '\0';
            } else if (have_live_etag && live_root_etag[0]) {
                snprintf(ctx.root_etag, sizeof(ctx.root_etag), "%s", live_root_etag);
            }
        }

        if (!ctx.local_io_err &&
            (ctx.conflicts || downloaded > 0 || uploaded > 0 || deleted_remote > 0 || deleted_local > 0 ||
             pruned > 0 || force || !dest_matched || (failed == 0 && ctx.root_etag[0]))) {
            cache_save(&ctx, root_url);
        }
        cache_free(&ctx);
        free(ctx.dirs);

        char msg[64];
        int total_del = deleted_remote + deleted_local;
        if (failed == 0) {
            s_err_streak = 0;
            if (ctx.conflicts) {
                snprintf(msg, sizeof(msg), "Kept both copies (%u conflicts)", ctx.conflicts);
            } else if (downloaded > 0 && uploaded > 0) {
                snprintf(msg, sizeof(msg), "Pulled %d, sent %d", downloaded, uploaded);
            } else if (downloaded > 0 && total_del > 0) {
                snprintf(msg, sizeof(msg), "Pulled %d, del %d", downloaded, total_del);
            } else if (uploaded > 0 && total_del > 0) {
                snprintf(msg, sizeof(msg), "Sent %d, del %d", uploaded, total_del);
            } else if (downloaded > 0) {
                snprintf(msg, sizeof(msg), "Pulled %d file%s", downloaded, downloaded == 1 ? "" : "s");
            } else if (uploaded > 0) {
                snprintf(msg, sizeof(msg), "Synced %d file%s", uploaded, uploaded == 1 ? "" : "s");
            } else if (total_del > 0) {
                snprintf(msg, sizeof(msg), "Removed %d file%s", total_del, total_del == 1 ? "" : "s");
            } else {
                snprintf(msg, sizeof(msg), "Up to date");
            }
            nc_set_status(G3K_NC_SYNCED, msg);
        } else {
            if (s_err_streak < 6) s_err_streak++;
            if (last_http > 0) {
                snprintf(msg, sizeof(msg), "Sync err (%d): %d ok, %d fail",
                         last_http, downloaded + uploaded + total_del, failed);
            } else {
                snprintf(msg, sizeof(msg), "Sync err: %d ok, %d fail",
                         downloaded + uploaded + total_del, failed);
            }
            nc_set_status(G3K_NC_ERROR, msg);
        }
        ESP_LOGI(TAG, "Sync complete (mode=%d): pulled=%d uploaded=%d del_rem=%d del_loc=%d skipped=%d pruned=%u failed=%d etag='%s'",
                 job->mode, downloaded, uploaded, deleted_remote, deleted_local,
                 skipped, (unsigned)pruned, failed, ctx.root_etag);
    }

    free(root_url);
    esp_http_client_close(session);
    esp_http_client_cleanup(session);

done:
    bool caps = job->used_caps;
    free(job);
    s_net_syncing = false;
    s_busy = false;
    /* If new local/remote dirty events arrived while we were busy, wake scheduler immediately */
    if ((s_dirty || s_remote_dirty) && s_auto_task_hdl) {
        xTaskNotifyGive(s_auto_task_hdl);
    }
    if (caps) vTaskDeleteWithCaps(NULL);
    else      vTaskDelete(NULL);
}

static esp_err_t spawn_job(int mode, const char *path)
{
    if (s_busy) return ESP_ERR_INVALID_STATE;
    nc_job_t *job = (nc_job_t *)nc_alloc(sizeof(nc_job_t));
    if (!job) return ESP_ERR_NO_MEM;
    job->mode      = mode;
    job->used_caps = true;
    if (path) snprintf(job->path, sizeof(job->path), "%s", path);
    s_busy = true;
    /* Run background sync at the lowest worker priority (1) so foreground SD
     * writers (screenshots, file previews, config saves) can never be preempted
     * mid-SPI-transaction on Core 1. */
    const size_t stack_bytes = 20 * 1024;
    if (xTaskCreatePinnedToCoreWithCaps(nc_worker_task, "g3k_nc", stack_bytes, job, 1, NULL, 1,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdTRUE) {
        job->used_caps = false;
        if (xTaskCreate(nc_worker_task, "g3k_nc", stack_bytes, job, 1, NULL) != pdTRUE) {
            free(job);
            s_busy = false;
            return ESP_ERR_NO_MEM;
        }
    }
    return ESP_OK;
}

static void nc_auto_task(void *arg)
{
    (void)arg;
    bool    was_ready     = false;
    int64_t ready_since   = 0;
    int64_t last_sync_us  = 0;
    bool    did_boot_sync = false;

    while (1) {
        /* Pause background sync while screen is asleep or an ELF app is running */
        if (hal_power_get_state() == HAL_PWR_SLEEP || app_elf_is_running()) {
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(2000));
            continue;
        }

        g3k_state_lock();
        bool auto_en = g3k_state_get()->nextcloud.auto_sync;
        bool cfg_ok  = g3k_state_get()->nextcloud.url[0] && g3k_state_get()->nextcloud.username[0];
        bool wifi_ok = g3k_state_is_online(g3k_state_get());
        bool sd_ok   = g3k_state_get()->sdcard.mounted;
        g3k_nc_status_t cur_st = g3k_state_get()->nextcloud.status;
        g3k_state_unlock();

        bool ready = auto_en && cfg_ok && wifi_ok && sd_ok;
        int64_t now = esp_timer_get_time();

        if (!ready) {
            was_ready = false;
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(2000));
            continue;
        }

        if (!was_ready) {
            was_ready    = true;
            ready_since  = now;
            s_err_streak = 0;
            if (!did_boot_sync) {
                s_dirty        = true;
                s_dirty_since  = now;
                s_remote_dirty = true;
                s_remote_since = now;
            }
        }

        bool user_quiet = !g3k_screenshot_is_busy() && (hal_power_idle_ms() >= NC_IDLE_GATE_MS);
        if (!s_busy && user_quiet && (now - ready_since) >= (int64_t)NC_WIFI_SETTLE_US) {
            bool local_due  = s_dirty && (now - s_dirty_since) >= (int64_t)NC_DEBOUNCE_US;
            bool remote_due = s_remote_dirty && (now - s_remote_since) >= (int64_t)NC_REMOTE_DEBOUNCE_US;
            bool periodic_due = false;

            if (did_boot_sync && !local_due && !remote_due) {
                int64_t interval = (int64_t)NC_PERIODIC_US;
                if (cur_st == G3K_NC_ERROR) {
                    static const int64_t k_backoff_s[4] = { 60, 300, 900, 1800 };
                    int idx = s_err_streak > 0 ? s_err_streak - 1 : 0;
                    if (idx > 3) idx = 3;
                    interval = k_backoff_s[idx] * 1000000LL;
                }
                if ((now - last_sync_us) >= interval) {
                    periodic_due = true;
                }
            }

            if (local_due || periodic_due) {
                s_dirty        = false;
                s_remote_dirty = false;
                if (spawn_job(3, NULL) == ESP_OK) {
                    did_boot_sync = true;
                    last_sync_us  = now;
                }
            } else if (remote_due) {
                s_remote_dirty = false;
                if (spawn_job(4, NULL) == ESP_OK) {
                    did_boot_sync = true;
                    last_sync_us  = now;
                }
            }
        }

        uint32_t wait_ms = (s_dirty || s_remote_dirty) ? 1000 : NC_AUTO_POLL_MS;
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(wait_ms));
    }
}

void g3k_nextcloud_notify_dirty(void)
{
    s_dirty       = true;
    s_dirty_since = esp_timer_get_time();
    s_err_streak  = 0;
    if (s_auto_task_hdl) xTaskNotifyGive(s_auto_task_hdl);
    g3k_nc_push_poke();
}

void g3k_nextcloud_notify_remote_change(void)
{
    s_remote_dirty = true;
    s_remote_since = esp_timer_get_time();
    s_err_streak   = 0;
    if (s_auto_task_hdl) xTaskNotifyGive(s_auto_task_hdl);
}

esp_err_t g3k_nextcloud_init(void)
{
    if (!s_auto_started) {
        s_auto_started = true;
        xTaskCreatePinnedToCoreWithCaps(nc_auto_task, "g3k_nc_auto", 4096, NULL, 1, &s_auto_task_hdl, 1,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        g3k_nc_push_start(g3k_nextcloud_notify_remote_change);
    }
    return ESP_OK;
}

bool g3k_nextcloud_is_busy(void)
{
    return s_net_syncing;
}

const char *g3k_nextcloud_push_status(void)
{
    return g3k_nc_push_status();
}

esp_err_t g3k_nextcloud_sync_async(void)
{
    s_dirty        = false;
    s_remote_dirty = false;
    s_err_streak   = 0;
    g3k_nc_push_poke();
    return spawn_job(1, NULL);
}

esp_err_t g3k_nextcloud_upload_file_async(const char *local_path)
{
    return spawn_job(2, local_path);
}
