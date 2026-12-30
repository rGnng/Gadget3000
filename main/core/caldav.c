#include "core/caldav.h"
#include "core/nextcloud.h"
#include "core/sys_state.h"
#include "hal/hal_tab5_kbd.h"
#include "hal/hal_sdcard.h"
#include "hal/hal_power.h"
#include "app_config.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>

#include "cJSON.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_log.h"

static const char *TAG = "g3k_caldav";

#define CALDAV_TODO_CACHE_PATH  G3K_DIR_ROOT "/.nc_todo_cache.json"
#define CALDAV_CAL_CACHE_PATH   G3K_DIR_ROOT "/.nc_cal_cache.json"
#define CALDAV_HTTP_MAX_RESP    (2 * 1024 * 1024)       /* 2 MiB PSRAM cap; overflow fails closed */
#define CALDAV_TODO_TTL_US      (300ULL * 1000000ULL)   /* 5 min freshness cooldown */
#define CALDAV_CAL_TTL_US       (900ULL * 1000000ULL)   /* 15 min freshness cooldown */

static SemaphoreHandle_t s_mtx = NULL;
static volatile bool     s_busy = false;
static volatile bool     s_net_syncing = false;
static volatile uint32_t s_gen  = 1;
static bool              s_cache_loaded = false;
static int64_t           s_last_tasks_sync_us  = 0;
static int64_t           s_last_events_sync_us = 0;
static int64_t           s_tasks_next_retry_us = 0;
static int64_t           s_events_next_retry_us = 0;
static uint8_t           s_tasks_fail_cnt      = 0;
static uint8_t           s_events_fail_cnt     = 0;
static char              s_tasks_synced_ctag[96]  = "";
static char              s_tasks_snap_account[160] = "";
static char              s_tasks_snap_href[160]    = "";
static char              s_tasks_snap_name[48]     = "";
static uint32_t          s_tasks_req_seq           = 0;
static bool              s_tasks_list_persist_pending = false;
static char              s_status[96] = "Not synced";

static g3k_caldav_list_t  *s_lists    = NULL;
static size_t              s_list_n   = 0;
static g3k_caldav_task_t  *s_tasks    = NULL;
static size_t              s_task_n   = 0;
static size_t              s_task_cap = 0;
static g3k_caldav_event_t *s_events   = NULL;
static size_t              s_event_n  = 0;
static int                 s_ev_year  = 0;
static int                 s_ev_month = 0;

static void *ps_calloc(size_t n, size_t sz)
{
    void *p = heap_caps_calloc(n, sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p) p = calloc(n, sz);
    return p;
}

static bool tasks_vec_ensure_cap(g3k_caldav_task_t **vec, size_t *cap, size_t need)
{
    if (need <= *cap) return true;
    if (need > G3K_CALDAV_HARD_MAX_TASKS) return false;
    size_t ncap = *cap ? *cap * 2 : G3K_CALDAV_MAX_TASKS;
    while (ncap < need) ncap *= 2;
    if (ncap > G3K_CALDAV_HARD_MAX_TASKS) ncap = G3K_CALDAV_HARD_MAX_TASKS;
    g3k_caldav_task_t *nv = heap_caps_realloc(*vec, ncap * sizeof(g3k_caldav_task_t),
                                              MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!nv) nv = realloc(*vec, ncap * sizeof(g3k_caldav_task_t));
    if (!nv) return false;
    memset(nv + *cap, 0, (ncap - *cap) * sizeof(g3k_caldav_task_t));
    *vec = nv;
    *cap = ncap;
    return true;
}

static void ensure_init(void)
{
    if (!s_mtx) s_mtx = xSemaphoreCreateMutex();
    if (!s_lists)  s_lists  = ps_calloc(G3K_CALDAV_MAX_LISTS,  sizeof(g3k_caldav_list_t));
    if (!s_tasks)  tasks_vec_ensure_cap(&s_tasks, &s_task_cap, G3K_CALDAV_MAX_TASKS);
    if (!s_events) s_events = ps_calloc(G3K_CALDAV_MAX_EVENTS, sizeof(g3k_caldav_event_t));
}

static void set_status(const char *msg)
{
    ensure_init();
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    snprintf(s_status, sizeof(s_status), "%s", msg ? msg : "");
    s_gen++;
    xSemaphoreGive(s_mtx);
}

static bool caldav_strong_etag(const char *etag)
{
    if (!etag) return false;
    size_t len = strlen(etag);
    if (len < 2 || etag[0] != '"' || etag[len - 1] != '"' || len >= 95) return false;
    return memchr(etag + 1, '"', len - 2) == NULL;
}

static bool tasks_snapshot_matches_locked(const char *req_account, const char *req_href)
{
    if (!req_href || !req_href[0] || !s_tasks_snap_href[0]) return false;
    if (strcmp(s_tasks_snap_href, req_href) != 0) return false;
    if (req_account && req_account[0] && strcmp(s_tasks_snap_account, req_account) != 0) return false;
    return true;
}

/* ==================== URL & HTTP HELPERS ==================== */
static void strip_trailing_slash(char *s)
{
    size_t n = strlen(s);
    while (n > 0 && s[n - 1] == '/') s[--n] = '\0';
}

static void extract_origin(const char *url, char *out, size_t sz)
{
    /* Given "https://host:port/nextcloud", return "https://host:port" */
    const char *p = strstr(url, "://");
    if (!p) { snprintf(out, sz, "%s", url); strip_trailing_slash(out); return; }
    const char *slash = strchr(p + 3, '/');
    if (!slash) { snprintf(out, sz, "%s", url); strip_trailing_slash(out); return; }
    size_t len = (size_t)(slash - url);
    if (len >= sz) len = sz - 1;
    memcpy(out, url, len);
    out[len] = '\0';
}

static void build_full_url(char *out, size_t sz, const char *nc_url, const char *href)
{
    if (strncmp(href, "http://", 7) == 0 || strncmp(href, "https://", 8) == 0) {
        snprintf(out, sz, "%s", href);
        return;
    }
    char origin[160];
    extract_origin(nc_url, origin, sizeof(origin));
    if (href[0] == '/') snprintf(out, sz, "%s%s", origin, href);
    else                snprintf(out, sz, "%s/%s", origin, href);
}

static void url_encode_seg(const char *src, char *dst, size_t sz)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t w = 0;
    for (const unsigned char *p = (const unsigned char *)src; *p && w + 4 < sz; p++) {
        unsigned char c = *p;
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '.' || c == '_' || c == '~') {
            dst[w++] = (char)c;
        } else {
            dst[w++] = '%';
            dst[w++] = hex[(c >> 4) & 0x0F];
            dst[w++] = hex[c & 0x0F];
        }
    }
    dst[w] = '\0';
}

typedef struct {
    char  *buf;
    size_t len;
    size_t cap;
    bool   truncated;
    char   etag[96];
} resp_buf_t;

static resp_buf_t *s_active_rb = NULL;

static esp_err_t http_evt_cb(esp_http_client_event_t *evt)
{
    resp_buf_t *rb = s_active_rb;
    if (!rb) return ESP_OK;

    if (evt->event_id == HTTP_EVENT_ON_HEADER && evt->header_key && evt->header_value) {
        if (strcasecmp(evt->header_key, "ETag") == 0) {
            snprintf(rb->etag, sizeof(rb->etag), "%s",
                     strlen(evt->header_value) < sizeof(rb->etag) ? evt->header_value : "");
        }
        return ESP_OK;
    }

    if (evt->event_id == HTTP_EVENT_ON_DATA && evt->data && evt->data_len > 0) {
        if (rb->truncated) return ESP_FAIL;
        size_t need = rb->len + (size_t)evt->data_len + 1;
        if (need > CALDAV_HTTP_MAX_RESP) {
            rb->truncated = true;
            ESP_LOGW(TAG, "CalDAV response exceeded %u bytes limit — aborting to prevent truncation",
                     (unsigned)CALDAV_HTTP_MAX_RESP);
            return ESP_FAIL;
        }
        if (need > rb->cap) {
            size_t ncap = rb->cap ? rb->cap * 2 : 8192;
            while (ncap < need) {
                if (ncap >= CALDAV_HTTP_MAX_RESP) { ncap = CALDAV_HTTP_MAX_RESP; break; }
                ncap *= 2;
            }
            if (ncap > CALDAV_HTTP_MAX_RESP) ncap = CALDAV_HTTP_MAX_RESP;
            char *nb = heap_caps_realloc(rb->buf, ncap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (!nb) nb = realloc(rb->buf, ncap);
            if (!nb) {
                rb->truncated = true;
                ESP_LOGW(TAG, "CalDAV response OOM (%u bytes)", (unsigned)ncap);
                return ESP_FAIL;
            }
            rb->buf = nb;
            rb->cap = ncap;
        }
        memcpy(rb->buf + rb->len, evt->data, (size_t)evt->data_len);
        rb->len += (size_t)evt->data_len;
        rb->buf[rb->len] = '\0';
    }
    return ESP_OK;
}

static esp_http_client_handle_t caldav_session_open(const g3k_nextcloud_state_t *nc, const char *init_url)
{
    esp_http_client_config_t cfg = {
        .url                 = init_url,
        .method              = HTTP_METHOD_GET,
        .username            = nc->username,
        .password            = nc->password,
        .auth_type           = HTTP_AUTH_TYPE_BASIC,
        .timeout_ms          = 15000,
        .buffer_size         = 4096,
        .buffer_size_tx      = 2048,
        .crt_bundle_attach   = esp_crt_bundle_attach,
        .event_handler       = http_evt_cb,
        .keep_alive_enable   = true,
        .keep_alive_idle     = 15,
        .keep_alive_interval = 5,
        .keep_alive_count    = 3,
    };
    return esp_http_client_init(&cfg);
}

static int caldav_http_req_ex(esp_http_client_handle_t cli,
                              const char *url,
                              esp_http_client_method_t method,
                              const char *depth_hdr,
                              const char *content_type,
                              const char *if_match,
                              const char *req_body,
                              char **out_body,
                              size_t *out_len,
                              char *out_etag,
                              size_t out_etag_sz)
{
    if (out_body) *out_body = NULL;
    if (out_len)  *out_len  = 0;
    if (out_etag && out_etag_sz) out_etag[0] = '\0';
    if (!cli) return -1;

    resp_buf_t rb = {0};
    int status = -1;

    for (int attempt = 0; attempt < 2; attempt++) {
        free(rb.buf);
        memset(&rb, 0, sizeof(rb));
        s_active_rb = &rb;

        esp_http_client_set_url(cli, url);
        esp_http_client_set_method(cli, method);
        esp_http_client_delete_header(cli, "Depth");
        esp_http_client_delete_header(cli, "Content-Type");
        esp_http_client_delete_header(cli, "If-Match");
        if (depth_hdr)    esp_http_client_set_header(cli, "Depth", depth_hdr);
        if (content_type) esp_http_client_set_header(cli, "Content-Type", content_type);
        if (if_match && if_match[0] &&
            esp_http_client_set_header(cli, "If-Match", if_match) != ESP_OK) {
            s_active_rb = NULL;
            break;
        }
        if (req_body)     esp_http_client_set_post_field(cli, req_body, (int)strlen(req_body));
        else              esp_http_client_set_post_field(cli, NULL, 0);

        esp_err_t err = esp_http_client_perform(cli);
        s_active_rb = NULL;
        if (rb.truncated) {
            /* Never return truncated calendar/task data (prevents uploading incomplete ICS) */
            status = -2;
            esp_http_client_close(cli);
            break;
        }
        if (err == ESP_OK) {
            status = esp_http_client_get_status_code(cli);
            if (status > 0) break;
        }
        status = -1;
        esp_http_client_close(cli);
    }

    if (status > 0 && out_etag && out_etag_sz && rb.etag[0]) {
        snprintf(out_etag, out_etag_sz, "%s", rb.etag);
    }

    if (status > 0 && out_body) {
        *out_body = rb.buf;
        if (out_len) *out_len = rb.len;
    } else {
        free(rb.buf);
    }
    return status;
}

static int caldav_http_req(esp_http_client_handle_t cli,
                           const char *url,
                           esp_http_client_method_t method,
                           const char *depth_hdr,
                           const char *content_type,
                           const char *req_body,
                           char **out_body,
                           size_t *out_len)
{
    return caldav_http_req_ex(cli, url, method, depth_hdr, content_type,
                              NULL, req_body, out_body, out_len, NULL, 0);
}

/* ==================== XML & ICS PARSING HELPERS ==================== */
static void xml_unescape(const char *src, size_t src_len, char *dst, size_t dst_sz)
{
    size_t w = 0;
    for (size_t i = 0; i < src_len && w + 1 < dst_sz; ) {
        if (src[i] == '&') {
            if (i + 4 <= src_len && strncmp(src + i, "&lt;", 4) == 0)       { dst[w++] = '<';  i += 4; continue; }
            if (i + 4 <= src_len && strncmp(src + i, "&gt;", 4) == 0)       { dst[w++] = '>';  i += 4; continue; }
            if (i + 5 <= src_len && strncmp(src + i, "&amp;", 5) == 0)      { dst[w++] = '&';  i += 5; continue; }
            if (i + 6 <= src_len && strncmp(src + i, "&quot;", 6) == 0)     { dst[w++] = '"';  i += 6; continue; }
            if (i + 6 <= src_len && strncmp(src + i, "&apos;", 6) == 0)     { dst[w++] = '\''; i += 6; continue; }
            if (i + 5 <= src_len && strncmp(src + i, "&#13;", 5) == 0)      { i += 5; continue; }
            if (i + 6 <= src_len && strncmp(src + i, "&#x0D;", 6) == 0)     { i += 6; continue; }
            if (i + 5 <= src_len && strncmp(src + i, "&#10;", 5) == 0)      { dst[w++] = '\n'; i += 5; continue; }
        }
        dst[w++] = src[i++];
    }
    dst[w] = '\0';
}

/* Case-insensitive search for XML tag local-name (matches <d:tag>, <cal:tag>, <tag>) */
static const char *find_xml_tag_content(const char *hay, const char *hay_end,
                                        const char *local_name,
                                        const char **out_start, const char **out_end)
{
    size_t nlen = strlen(local_name);
    const char *p = hay;
    while (p < hay_end) {
        const char *lt = memchr(p, '<', (size_t)(hay_end - p));
        if (!lt) return NULL;
        const char *gt = memchr(lt, '>', (size_t)(hay_end - lt));
        if (!gt) return NULL;

        if (lt + 1 < gt && lt[1] != '/' && lt[1] != '?' && lt[1] != '!') {
            /* Extract tag name up to space, /, or > */
            const char *t0 = lt + 1;
            const char *t1 = t0;
            while (t1 < gt && *t1 != ' ' && *t1 != '\t' && *t1 != '\r' && *t1 != '\n' && *t1 != '/') t1++;
            const char *colon = memchr(t0, ':', (size_t)(t1 - t0));
            const char *loc = colon ? (colon + 1) : t0;
            size_t loc_len = (size_t)(t1 - loc);

            if (loc_len == nlen && strncasecmp(loc, local_name, nlen) == 0) {
                /* Self-closing? */
                if (gt > lt + 1 && gt[-1] == '/') {
                    if (out_start) *out_start = gt;
                    if (out_end)   *out_end   = gt;
                    return gt + 1;
                }
                const char *cstart = gt + 1;
                /* Find matching closing tag </...:local_name> */
                const char *q = cstart;
                while (q < hay_end) {
                    const char *clt = memchr(q, '<', (size_t)(hay_end - q));
                    if (!clt) return NULL;
                    const char *cgt = memchr(clt, '>', (size_t)(hay_end - clt));
                    if (!cgt) return NULL;
                    if (clt + 2 < cgt && clt[1] == '/') {
                        const char *ct0 = clt + 2;
                        const char *ct1 = ct0;
                        while (ct1 < cgt && *ct1 != ' ' && *ct1 != '\t') ct1++;
                        const char *ccol = memchr(ct0, ':', (size_t)(ct1 - ct0));
                        const char *cloc = ccol ? (ccol + 1) : ct0;
                        if ((size_t)(ct1 - cloc) == nlen && strncasecmp(cloc, local_name, nlen) == 0) {
                            if (out_start) *out_start = cstart;
                            if (out_end)   *out_end   = clt;
                            return cgt + 1;
                        }
                    }
                    q = cgt + 1;
                }
                return NULL;
            }
        }
        p = gt + 1;
    }
    return NULL;
}

static bool buf_contains_ci(const char *s, size_t len, const char *needle)
{
    size_t nlen = strlen(needle);
    if (nlen == 0 || nlen > len) return false;
    for (size_t i = 0; i + nlen <= len; i++) {
        if (strncasecmp(s + i, needle, nlen) == 0) return true;
    }
    return false;
}

static void ics_unescape(const char *src, char *dst, size_t sz)
{
    size_t w = 0;
    for (const char *p = src; *p && w + 1 < sz; p++) {
        if (*p == '\\' && p[1]) {
            p++;
            if (*p == 'n' || *p == 'N') dst[w++] = ' ';
            else                        dst[w++] = *p;
        } else {
            dst[w++] = *p;
        }
    }
    dst[w] = '\0';
}

static void ics_escape(const char *src, char *dst, size_t sz)
{
    size_t w = 0;
    for (const char *p = src; *p && w + 3 < sz; p++) {
        if (*p == '\\' || *p == ',' || *p == ';') {
            dst[w++] = '\\';
            dst[w++] = *p;
        } else if (*p == '\n') {
            dst[w++] = '\\';
            dst[w++] = 'n';
        } else if (*p != '\r') {
            dst[w++] = *p;
        }
    }
    dst[w] = '\0';
}

static bool parse_ics_datetime(const char *val, uint16_t *yr, uint8_t *mo, uint8_t *dy,
                               uint8_t *hr, uint8_t *mn, bool *all_day)
{
    if (!val || strlen(val) < 8) return false;
    for (int i = 0; i < 8; i++) {
        if (!isdigit((unsigned char)val[i])) return false;
    }
    int y = (val[0] - '0') * 1000 + (val[1] - '0') * 100 + (val[2] - '0') * 10 + (val[3] - '0');
    int m = (val[4] - '0') * 10 + (val[5] - '0');
    int d = (val[6] - '0') * 10 + (val[7] - '0');
    if (m < 1 || m > 12 || d < 1 || d > 31) return false;

    if (strlen(val) >= 13 && (val[8] == 'T' || val[8] == 't')) {
        int h  = (val[9]  - '0') * 10 + (val[10] - '0');
        int mi = (val[11] - '0') * 10 + (val[12] - '0');
        bool is_utc = (strchr(val + 9, 'Z') != NULL || strchr(val + 9, 'z') != NULL);
        if (is_utc) {
            /* Convert UTC to local time using current POSIX TZ via portable days-since-1970 formula */
            int ay = y - (m <= 2 ? 1 : 0);
            int era = (ay >= 0 ? ay : ay - 399) / 400;
            unsigned yoe = (unsigned)(ay - era * 400);
            unsigned doy = (153 * (unsigned)(m + (m > 2 ? -3 : 9)) + 2) / 5 + (unsigned)d - 1;
            unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
            int64_t days = (int64_t)era * 146097LL + (int64_t)doe - 719468LL;
            time_t epoch = (time_t)(days * 86400LL + h * 3600LL + mi * 60LL);
            struct tm ltm = {0};
            localtime_r(&epoch, &ltm);
            *yr = (uint16_t)(ltm.tm_year + 1900);
            *mo = (uint8_t)(ltm.tm_mon + 1);
            *dy = (uint8_t)ltm.tm_mday;
            *hr = (uint8_t)ltm.tm_hour;
            *mn = (uint8_t)ltm.tm_min;
        } else {
            *yr = (uint16_t)y;
            *mo = (uint8_t)m;
            *dy = (uint8_t)d;
            *hr = (uint8_t)h;
            *mn = (uint8_t)mi;
        }
        *all_day = false;
    } else {
        *yr = (uint16_t)y;
        *mo = (uint8_t)m;
        *dy = (uint8_t)d;
        *hr = 0;
        *mn = 0;
        *all_day = true;
    }
    return true;
}

/* Unfold RFC 5545 folded lines in-place (\r\n[ \t] or \n[ \t]) */
static void ics_unfold(char *s)
{
    char *r = s, *w = s;
    while (*r) {
        if (*r == '\r' && r[1] == '\n' && (r[2] == ' ' || r[2] == '\t')) {
            r += 3;
        } else if (*r == '\n' && (r[1] == ' ' || r[1] == '\t')) {
            r += 2;
        } else {
            *w++ = *r++;
        }
    }
    *w = '\0';
}

/* Parse a VTODO ICS string into g3k_caldav_task_t.
 * Scans all VTODO blocks (ignoring nested VALARM) and prefers the master VTODO
 * (no RECURRENCE-ID), falling back to the first exception VTODO with its exact
 * RECURRENCE-ID recorded so toggling always patches the exact same component. */
static bool parse_vtodo_ics(char *ics, const char *href, g3k_caldav_task_t *out)
{
    memset(out, 0, sizeof(*out));
    ics_unfold(ics);

    g3k_caldav_task_t cur = {0};
    g3k_caldav_task_t first_exc = {0};
    bool have_exc = false;
    bool in_vtodo = false;
    int  alarm_depth = 0;

    char *save = NULL;
    for (char *line = strtok_r(ics, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        size_t l = strlen(line);
        while (l > 0 && (line[l - 1] == '\r' || line[l - 1] == ' ')) line[--l] = '\0';

        if (!in_vtodo) {
            if (strcasecmp(line, "BEGIN:VTODO") == 0) {
                in_vtodo = true;
                alarm_depth = 0;
                memset(&cur, 0, sizeof(cur));
                snprintf(cur.href, sizeof(cur.href), "%s", href ? href : "");
            }
            continue;
        }

        if (strcasecmp(line, "BEGIN:VALARM") == 0) { alarm_depth++; continue; }
        if (strcasecmp(line, "END:VALARM") == 0)   { if (alarm_depth > 0) alarm_depth--; continue; }
        if (alarm_depth > 0) continue;

        if (strcasecmp(line, "END:VTODO") == 0) {
            in_vtodo = false;
            if (cur.summary[0] != '\0' || cur.uid[0] != '\0') {
                if (cur.recurrence_id[0] == '\0') {
                    *out = cur;
                    return true;
                }
                if (!have_exc) {
                    first_exc = cur;
                    have_exc = true;
                }
            }
            continue;
        }

        if (strncasecmp(line, "RECURRENCE-ID", 13) == 0 &&
            (line[13] == ':' || line[13] == ';')) {
            snprintf(cur.recurrence_id, sizeof(cur.recurrence_id), "%s", line + 13);
            continue;
        }

        char *colon = strchr(line, ':');
        if (!colon) continue;
        *colon = '\0';
        char *val = colon + 1;
        /* Strip parameters (e.g. DUE;VALUE=DATE -> DUE) */
        char *semi = strchr(line, ';');
        if (semi) *semi = '\0';

        if (strcasecmp(line, "UID") == 0) {
            snprintf(cur.uid, sizeof(cur.uid), "%s", val);
        } else if (strcasecmp(line, "SUMMARY") == 0) {
            ics_unescape(val, cur.summary, sizeof(cur.summary));
        } else if (strcasecmp(line, "DESCRIPTION") == 0) {
            ics_unescape(val, cur.description, sizeof(cur.description));
        } else if (strcasecmp(line, "STATUS") == 0) {
            if (strcasecmp(val, "COMPLETED") == 0) cur.completed = true;
        } else if (strcasecmp(line, "PERCENT-COMPLETE") == 0) {
            if (atoi(val) >= 100) cur.completed = true;
        } else if (strcasecmp(line, "PRIORITY") == 0) {
            cur.priority = (uint8_t)atoi(val);
        } else if (strcasecmp(line, "DUE") == 0) {
            uint16_t y = 0; uint8_t m = 0, d = 0, hr = 0, mn = 0; bool ad = true;
            if (parse_ics_datetime(val, &y, &m, &d, &hr, &mn, &ad)) {
                if (ad) snprintf(cur.due, sizeof(cur.due), "%04u-%02u-%02u",
                                 (unsigned)(y % 10000), (unsigned)(m % 100), (unsigned)(d % 100));
                else    snprintf(cur.due, sizeof(cur.due), "%04u-%02u-%02u %02u:%02u",
                                 (unsigned)(y % 10000), (unsigned)(m % 100), (unsigned)(d % 100),
                                 (unsigned)(hr % 100), (unsigned)(mn % 100));
            }
        }
    }

    if (have_exc) {
        *out = first_exc;
        return true;
    }
    return false;
}

/* Parse VEVENT ICS string into g3k_caldav_event_t */
static bool parse_vevent_ics(char *ics, const char *cal_name, g3k_caldav_event_t *out)
{
    memset(out, 0, sizeof(*out));
    snprintf(out->cal_name, sizeof(out->cal_name), "%s", cal_name ? cal_name : "");
    ics_unfold(ics);

    bool in_ev = false, found = false, has_start = false;
    int alarm_depth = 0;
    char *save = NULL;
    for (char *line = strtok_r(ics, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        size_t l = strlen(line);
        while (l > 0 && (line[l - 1] == '\r' || line[l - 1] == ' ')) line[--l] = '\0';
        if (!in_ev) {
            if (strcasecmp(line, "BEGIN:VEVENT") == 0) { in_ev = true; found = true; alarm_depth = 0; }
            continue;
        }
        if (strcasecmp(line, "BEGIN:VALARM") == 0) { alarm_depth++; continue; }
        if (strcasecmp(line, "END:VALARM") == 0)   { if (alarm_depth > 0) alarm_depth--; continue; }
        if (alarm_depth > 0) continue;
        if (strcasecmp(line, "END:VEVENT") == 0)   { in_ev = false; break; }

        char *colon = strchr(line, ':');
        if (!colon) continue;
        *colon = '\0';
        char *val = colon + 1;
        char *semi = strchr(line, ';');
        if (semi) *semi = '\0';

        if (strcasecmp(line, "UID") == 0) {
            snprintf(out->uid, sizeof(out->uid), "%s", val);
        } else if (strcasecmp(line, "SUMMARY") == 0) {
            ics_unescape(val, out->summary, sizeof(out->summary));
        } else if (strcasecmp(line, "LOCATION") == 0) {
            ics_unescape(val, out->location, sizeof(out->location));
        } else if (strcasecmp(line, "DTSTART") == 0) {
            has_start = parse_ics_datetime(val, &out->year, &out->month, &out->day,
                                           &out->start_hour, &out->start_min, &out->all_day);
        } else if (strcasecmp(line, "DTEND") == 0) {
            uint16_t ey = 0; uint8_t em = 0, ed = 0; bool ead = true;
            parse_ics_datetime(val, &ey, &em, &ed, &out->end_hour, &out->end_min, &ead);
        }
    }
    if (!found || in_ev || !has_start) return false;
    if (!out->summary[0]) snprintf(out->summary, sizeof(out->summary), "(Untitled)");
    return true;
}

static int cmp_task(const void *a, const void *b)
{
    const g3k_caldav_task_t *ta = (const g3k_caldav_task_t *)a;
    const g3k_caldav_task_t *tb = (const g3k_caldav_task_t *)b;
    if (ta->completed != tb->completed) return ta->completed ? 1 : -1;
    bool ha = (ta->due[0] != '\0');
    bool hb = (tb->due[0] != '\0');
    if (ha != hb) return ha ? -1 : 1;
    if (ha && hb) {
        int c = strcmp(ta->due, tb->due);
        if (c != 0) return c;
    }
    int pa = ta->priority ? ta->priority : 10;
    int pb = tb->priority ? tb->priority : 10;
    if (pa != pb) return pa - pb;
    return strcasecmp(ta->summary, tb->summary);
}

static int cmp_event(const void *a, const void *b)
{
    const g3k_caldav_event_t *ea = (const g3k_caldav_event_t *)a;
    const g3k_caldav_event_t *eb = (const g3k_caldav_event_t *)b;
    if (ea->year != eb->year)   return (int)ea->year - (int)eb->year;
    if (ea->month != eb->month) return (int)ea->month - (int)eb->month;
    if (ea->day != eb->day)     return (int)ea->day - (int)eb->day;
    if (ea->all_day != eb->all_day) return ea->all_day ? -1 : 1;
    if (ea->start_hour != eb->start_hour) return (int)ea->start_hour - (int)eb->start_hour;
    return (int)ea->start_min - (int)eb->start_min;
}

/* ==================== SD CACHE ==================== */
static void save_todo_cache(void)
{
    if (!hal_sdcard_is_mounted()) return;
    ensure_init();
    cJSON *root = cJSON_CreateObject();
    if (!root) return;

    xSemaphoreTake(s_mtx, portMAX_DELAY);
    cJSON_AddStringToObject(root, "tasks_ctag",   s_tasks_synced_ctag);
    cJSON_AddStringToObject(root, "snap_account", s_tasks_snap_account);
    cJSON_AddStringToObject(root, "snap_href",    s_tasks_snap_href);
    cJSON_AddStringToObject(root, "snap_name",    s_tasks_snap_name);
    cJSON *jl = cJSON_AddArrayToObject(root, "lists");
    for (size_t i = 0; i < s_list_n; i++) {
        cJSON *it = cJSON_CreateObject();
        cJSON_AddStringToObject(it, "href", s_lists[i].href);
        cJSON_AddStringToObject(it, "name", s_lists[i].name);
        cJSON_AddStringToObject(it, "ctag", s_lists[i].ctag);
        cJSON_AddBoolToObject(it, "vtodo", s_lists[i].supports_vtodo);
        cJSON_AddBoolToObject(it, "vevent", s_lists[i].supports_vevent);
        cJSON_AddItemToArray(jl, it);
    }
    cJSON *jt = cJSON_AddArrayToObject(root, "tasks");
    for (size_t i = 0; i < s_task_n; i++) {
        cJSON *it = cJSON_CreateObject();
        cJSON_AddStringToObject(it, "href", s_tasks[i].href);
        cJSON_AddStringToObject(it, "uid",  s_tasks[i].uid);
        if (s_tasks[i].recurrence_id[0]) {
            cJSON_AddStringToObject(it, "rid", s_tasks[i].recurrence_id);
        }
        if (s_tasks[i].etag[0]) {
            cJSON_AddStringToObject(it, "etag", s_tasks[i].etag);
        }
        cJSON_AddStringToObject(it, "summary", s_tasks[i].summary);
        cJSON_AddStringToObject(it, "desc", s_tasks[i].description);
        cJSON_AddStringToObject(it, "due",  s_tasks[i].due);
        cJSON_AddNumberToObject(it, "prio", s_tasks[i].priority);
        cJSON_AddBoolToObject(it,   "done", s_tasks[i].completed);
        cJSON_AddItemToArray(jt, it);
    }
    xSemaphoreGive(s_mtx);

    char *js = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!js) return;

    FILE *fp = fopen(CALDAV_TODO_CACHE_PATH, "wb");
    if (fp) {
        fwrite(js, 1, strlen(js), fp);
        fclose(fp);
    }
    cJSON_free(js);
}

static void save_cal_cache(void)
{
    if (!hal_sdcard_is_mounted()) return;
    ensure_init();
    cJSON *root = cJSON_CreateObject();
    if (!root) return;

    xSemaphoreTake(s_mtx, portMAX_DELAY);
    cJSON_AddNumberToObject(root, "year",  s_ev_year);
    cJSON_AddNumberToObject(root, "month", s_ev_month);
    cJSON *je = cJSON_AddArrayToObject(root, "events");
    for (size_t i = 0; i < s_event_n; i++) {
        cJSON *it = cJSON_CreateObject();
        cJSON_AddStringToObject(it, "uid",  s_events[i].uid);
        cJSON_AddStringToObject(it, "sum",  s_events[i].summary);
        cJSON_AddStringToObject(it, "loc",  s_events[i].location);
        cJSON_AddStringToObject(it, "cal",  s_events[i].cal_name);
        cJSON_AddNumberToObject(it, "y",    s_events[i].year);
        cJSON_AddNumberToObject(it, "m",    s_events[i].month);
        cJSON_AddNumberToObject(it, "d",    s_events[i].day);
        cJSON_AddNumberToObject(it, "sh",   s_events[i].start_hour);
        cJSON_AddNumberToObject(it, "sm",   s_events[i].start_min);
        cJSON_AddNumberToObject(it, "eh",   s_events[i].end_hour);
        cJSON_AddNumberToObject(it, "em",   s_events[i].end_min);
        cJSON_AddBoolToObject(it,   "ad",   s_events[i].all_day);
        cJSON_AddItemToArray(je, it);
    }
    xSemaphoreGive(s_mtx);

    char *js = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!js) return;
    FILE *fp = fopen(CALDAV_CAL_CACHE_PATH, "wb");
    if (fp) {
        fwrite(js, 1, strlen(js), fp);
        fclose(fp);
    }
    cJSON_free(js);
}

void g3k_caldav_load_cache(void)
{
    ensure_init();
    if (s_cache_loaded) return;
    if (!hal_sdcard_is_mounted()) return;
    s_cache_loaded = true;

    FILE *fp = fopen(CALDAV_TODO_CACHE_PATH, "rb");
    if (fp) {
        fseek(fp, 0, SEEK_END);
        long sz = ftell(fp);
        fseek(fp, 0, SEEK_SET);
        if (sz > 0 && sz < 1024 * 1024) {
            char *buf = ps_calloc(1, (size_t)sz + 1);
            if (buf) {
                fread(buf, 1, (size_t)sz, fp);
                cJSON *root = cJSON_Parse(buf);
                free(buf);
                if (cJSON_IsObject(root)) {
                    xSemaphoreTake(s_mtx, portMAX_DELAY);
                    const cJSON *jct = cJSON_GetObjectItemCaseSensitive(root, "tasks_ctag");
                    if (cJSON_IsString(jct)) snprintf(s_tasks_synced_ctag, sizeof(s_tasks_synced_ctag), "%s", jct->valuestring);
                    const cJSON *jsa = cJSON_GetObjectItemCaseSensitive(root, "snap_account");
                    const cJSON *jsh = cJSON_GetObjectItemCaseSensitive(root, "snap_href");
                    const cJSON *jsn = cJSON_GetObjectItemCaseSensitive(root, "snap_name");
                    if (cJSON_IsString(jsa)) snprintf(s_tasks_snap_account, sizeof(s_tasks_snap_account), "%s", jsa->valuestring);
                    if (cJSON_IsString(jsh)) snprintf(s_tasks_snap_href, sizeof(s_tasks_snap_href), "%s", jsh->valuestring);
                    if (cJSON_IsString(jsn)) snprintf(s_tasks_snap_name, sizeof(s_tasks_snap_name), "%s", jsn->valuestring);
                    if (!s_tasks_snap_href[0]) {
                        g3k_state_lock();
                        snprintf(s_tasks_snap_account, sizeof(s_tasks_snap_account), "%s", g3k_state_get()->nextcloud.url);
                        snprintf(s_tasks_snap_href, sizeof(s_tasks_snap_href), "%s", g3k_state_get()->settings.todo_cal_href);
                        snprintf(s_tasks_snap_name, sizeof(s_tasks_snap_name), "%s", g3k_state_get()->settings.todo_cal_name);
                        g3k_state_unlock();
                    }
                    const cJSON *jl = cJSON_GetObjectItemCaseSensitive(root, "lists");
                    if (cJSON_IsArray(jl)) {
                        s_list_n = 0;
                        const cJSON *it = NULL;
                        cJSON_ArrayForEach(it, jl) {
                            if (s_list_n >= G3K_CALDAV_MAX_LISTS) break;
                            g3k_caldav_list_t *l = &s_lists[s_list_n];
                            memset(l, 0, sizeof(*l));
                            const cJSON *jh = cJSON_GetObjectItemCaseSensitive(it, "href");
                            const cJSON *jn = cJSON_GetObjectItemCaseSensitive(it, "name");
                            const cJSON *jc = cJSON_GetObjectItemCaseSensitive(it, "ctag");
                            if (cJSON_IsString(jh)) snprintf(l->href, sizeof(l->href), "%s", jh->valuestring);
                            if (cJSON_IsString(jn)) snprintf(l->name, sizeof(l->name), "%s", jn->valuestring);
                            if (cJSON_IsString(jc)) snprintf(l->ctag, sizeof(l->ctag), "%s", jc->valuestring);
                            l->supports_vtodo  = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(it, "vtodo"));
                            l->supports_vevent = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(it, "vevent"));
                            if (l->href[0]) s_list_n++;
                        }
                    }
                    const cJSON *jt = cJSON_GetObjectItemCaseSensitive(root, "tasks");
                    if (cJSON_IsArray(jt)) {
                        s_task_n = 0;
                        const cJSON *it = NULL;
                        cJSON_ArrayForEach(it, jt) {
                            if (!tasks_vec_ensure_cap(&s_tasks, &s_task_cap, s_task_n + 1)) {
                                s_tasks_synced_ctag[0] = '\0';
                                s_task_n = 0;
                                break;
                            }
                            g3k_caldav_task_t *t = &s_tasks[s_task_n];
                            memset(t, 0, sizeof(*t));
                            const cJSON *jh = cJSON_GetObjectItemCaseSensitive(it, "href");
                            const cJSON *ju = cJSON_GetObjectItemCaseSensitive(it, "uid");
                            const cJSON *jr = cJSON_GetObjectItemCaseSensitive(it, "rid");
                            const cJSON *je = cJSON_GetObjectItemCaseSensitive(it, "etag");
                            const cJSON *js = cJSON_GetObjectItemCaseSensitive(it, "summary");
                            const cJSON *jd = cJSON_GetObjectItemCaseSensitive(it, "desc");
                            const cJSON *jdu = cJSON_GetObjectItemCaseSensitive(it, "due");
                            const cJSON *jp = cJSON_GetObjectItemCaseSensitive(it, "prio");
                            if (cJSON_IsString(jh))  snprintf(t->href, sizeof(t->href), "%s", jh->valuestring);
                            if (cJSON_IsString(ju))  snprintf(t->uid, sizeof(t->uid), "%s", ju->valuestring);
                            if (cJSON_IsString(jr))  snprintf(t->recurrence_id, sizeof(t->recurrence_id), "%s", jr->valuestring);
                            if (cJSON_IsString(je))  snprintf(t->etag, sizeof(t->etag), "%s", je->valuestring);
                            if (cJSON_IsString(js))  snprintf(t->summary, sizeof(t->summary), "%s", js->valuestring);
                            if (cJSON_IsString(jd))  snprintf(t->description, sizeof(t->description), "%s", jd->valuestring);
                            if (cJSON_IsString(jdu)) snprintf(t->due, sizeof(t->due), "%s", jdu->valuestring);
                            if (cJSON_IsNumber(jp))  t->priority = (uint8_t)jp->valueint;
                            t->completed = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(it, "done"));
                            if (t->summary[0] || t->uid[0]) s_task_n++;
                        }
                    }
                    s_gen++;
                    xSemaphoreGive(s_mtx);
                }
                if (root) cJSON_Delete(root);
            }
        }
        fclose(fp);
    }

    fp = fopen(CALDAV_CAL_CACHE_PATH, "rb");
    if (fp) {
        fseek(fp, 0, SEEK_END);
        long sz = ftell(fp);
        fseek(fp, 0, SEEK_SET);
        if (sz > 0 && sz < 128 * 1024) {
            char *buf = ps_calloc(1, (size_t)sz + 1);
            if (buf) {
                fread(buf, 1, (size_t)sz, fp);
                cJSON *root = cJSON_Parse(buf);
                free(buf);
                if (cJSON_IsObject(root)) {
                    xSemaphoreTake(s_mtx, portMAX_DELAY);
                    const cJSON *jy = cJSON_GetObjectItemCaseSensitive(root, "year");
                    const cJSON *jm = cJSON_GetObjectItemCaseSensitive(root, "month");
                    if (cJSON_IsNumber(jy)) s_ev_year = jy->valueint;
                    if (cJSON_IsNumber(jm)) s_ev_month = jm->valueint;
                    const cJSON *je = cJSON_GetObjectItemCaseSensitive(root, "events");
                    if (cJSON_IsArray(je)) {
                        s_event_n = 0;
                        const cJSON *it = NULL;
                        cJSON_ArrayForEach(it, je) {
                            if (s_event_n >= G3K_CALDAV_MAX_EVENTS) break;
                            g3k_caldav_event_t *e = &s_events[s_event_n];
                            memset(e, 0, sizeof(*e));
                            const cJSON *ju = cJSON_GetObjectItemCaseSensitive(it, "uid");
                            const cJSON *js = cJSON_GetObjectItemCaseSensitive(it, "sum");
                            const cJSON *jl = cJSON_GetObjectItemCaseSensitive(it, "loc");
                            const cJSON *jc = cJSON_GetObjectItemCaseSensitive(it, "cal");
                            if (cJSON_IsString(ju)) snprintf(e->uid, sizeof(e->uid), "%s", ju->valuestring);
                            if (cJSON_IsString(js)) snprintf(e->summary, sizeof(e->summary), "%s", js->valuestring);
                            if (cJSON_IsString(jl)) snprintf(e->location, sizeof(e->location), "%s", jl->valuestring);
                            if (cJSON_IsString(jc)) snprintf(e->cal_name, sizeof(e->cal_name), "%s", jc->valuestring);
                            const cJSON *jy2 = cJSON_GetObjectItemCaseSensitive(it, "y");
                            const cJSON *jm2 = cJSON_GetObjectItemCaseSensitive(it, "m");
                            const cJSON *jd2 = cJSON_GetObjectItemCaseSensitive(it, "d");
                            const cJSON *jsh = cJSON_GetObjectItemCaseSensitive(it, "sh");
                            const cJSON *jsm = cJSON_GetObjectItemCaseSensitive(it, "sm");
                            const cJSON *jeh = cJSON_GetObjectItemCaseSensitive(it, "eh");
                            const cJSON *jem = cJSON_GetObjectItemCaseSensitive(it, "em");
                            if (cJSON_IsNumber(jy2)) e->year       = (uint16_t)jy2->valueint;
                            if (cJSON_IsNumber(jm2)) e->month      = (uint8_t)jm2->valueint;
                            if (cJSON_IsNumber(jd2)) e->day        = (uint8_t)jd2->valueint;
                            if (cJSON_IsNumber(jsh)) e->start_hour = (uint8_t)jsh->valueint;
                            if (cJSON_IsNumber(jsm)) e->start_min  = (uint8_t)jsm->valueint;
                            if (cJSON_IsNumber(jeh)) e->end_hour   = (uint8_t)jeh->valueint;
                            if (cJSON_IsNumber(jem)) e->end_min    = (uint8_t)jem->valueint;
                            e->all_day    = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(it, "ad"));
                            if (e->summary[0]) s_event_n++;
                        }
                    }
                    s_gen++;
                    xSemaphoreGive(s_mtx);
                }
                if (root) cJSON_Delete(root);
            }
        }
        fclose(fp);
    }
}

/* ==================== CALDAV OPERATIONS ==================== */
static bool discover_calendars_sync(esp_http_client_handle_t cli, const g3k_nextcloud_state_t *nc)
{
    char base[160], dav_user[96], enc_user[192], url[448];
    snprintf(base, sizeof(base), "%s", nc->url);
    strip_trailing_slash(base);
    g3k_nextcloud_resolve_dav_user(nc, dav_user, sizeof(dav_user));
    url_encode_seg(dav_user, enc_user, sizeof(enc_user));
    snprintf(url, sizeof(url), "%s/remote.php/dav/calendars/%s/", base, enc_user);

    static const char *k_propfind =
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
        "<d:propfind xmlns:d=\"DAV:\" xmlns:c=\"urn:ietf:params:xml:ns:caldav\" xmlns:cs=\"http://calendarserver.org/ns/\">"
        "<d:prop><d:displayname/><d:resourcetype/><c:supported-calendar-component-set/><cs:getctag/></d:prop>"
        "</d:propfind>";

    char *body = NULL;
    size_t blen = 0;
    int st = caldav_http_req(cli, url, HTTP_METHOD_PROPFIND, "1",
                             "application/xml; charset=utf-8", k_propfind, &body, &blen);
    if (st != 207 || !body) {
        ESP_LOGW(TAG, "PROPFIND calendars failed HTTP %d", st);
        free(body);
        return false;
    }

    g3k_caldav_list_t *tmp = ps_calloc(G3K_CALDAV_MAX_LISTS, sizeof(g3k_caldav_list_t));
    if (!tmp) { free(body); return false; }
    size_t cnt = 0;

    const char *p = body;
    const char *end = body + blen;
    const char *rs = NULL, *re = NULL;
    while (cnt < G3K_CALDAV_MAX_LISTS &&
           (p = find_xml_tag_content(p, end, "response", &rs, &re)) != NULL) {
        const char *hs = NULL, *he = NULL;
        const char *ns = NULL, *ne = NULL;
        const char *rts = NULL, *rte = NULL;
        const char *cs = NULL, *ce = NULL;
        const char *cts = NULL, *cte = NULL;

        if (!find_xml_tag_content(rs, re, "href", &hs, &he)) continue;
        find_xml_tag_content(rs, re, "resourcetype", &rts, &rte);
        if (!rts || !buf_contains_ci(rts, (size_t)(rte - rts), "calendar")) continue;
        /* Skip scheduling inbox/outbox */
        if (buf_contains_ci(rts, (size_t)(rte - rts), "schedule-inbox") ||
            buf_contains_ci(rts, (size_t)(rte - rts), "schedule-outbox")) continue;

        g3k_caldav_list_t *item = &tmp[cnt];
        memset(item, 0, sizeof(*item));
        xml_unescape(hs, (size_t)(he - hs), item->href, sizeof(item->href));
        if (find_xml_tag_content(rs, re, "displayname", &ns, &ne) && ne > ns) {
            xml_unescape(ns, (size_t)(ne - ns), item->name, sizeof(item->name));
        } else {
            /* Fallback: last path segment */
            size_t hl = strlen(item->href);
            while (hl > 1 && item->href[hl - 1] == '/') hl--;
            const char *sl = item->href + hl;
            while (sl > item->href && sl[-1] != '/') sl--;
            snprintf(item->name, sizeof(item->name), "%.*s", (int)(item->href + hl - sl), sl);
        }
        if (find_xml_tag_content(rs, re, "getctag", &cts, &cte) && cte > cts) {
            xml_unescape(cts, (size_t)(cte - cts), item->ctag, sizeof(item->ctag));
        }

        if (find_xml_tag_content(rs, re, "supported-calendar-component-set", &cs, &ce) && ce > cs) {
            item->supports_vtodo  = buf_contains_ci(cs, (size_t)(ce - cs), "VTODO");
            item->supports_vevent = buf_contains_ci(cs, (size_t)(ce - cs), "VEVENT");
        } else {
            item->supports_vtodo  = true;
            item->supports_vevent = true;
        }
        ESP_LOGI(TAG, "CalDAV list[%u]: '%s' (%s) vtodo=%d vevent=%d ctag='%s'",
                 (unsigned)cnt, item->name, item->href, (int)item->supports_vtodo,
                 (int)item->supports_vevent, item->ctag);
        cnt++;
    }
    free(body);

    xSemaphoreTake(s_mtx, portMAX_DELAY);
    memcpy(s_lists, tmp, cnt * sizeof(g3k_caldav_list_t));
    s_list_n = cnt;
    xSemaphoreGive(s_mtx);
    free(tmp);

    /* Ensure selected ToDo list is valid:
     * If saved href matches a discovered VTODO list -> keep it;
     * otherwise pick the 1st VTODO list (whether 1 or 2+ exist). */
    char cur_href[160];
    g3k_state_lock();
    snprintf(cur_href, sizeof(cur_href), "%s", g3k_state_get()->settings.todo_cal_href);
    g3k_state_unlock();

    int matched = -1, first_vtodo = -1;
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    for (size_t i = 0; i < s_list_n; i++) {
        if (!s_lists[i].supports_vtodo) continue;
        if (first_vtodo < 0) first_vtodo = (int)i;
        if (cur_href[0] && strcmp(s_lists[i].href, cur_href) == 0) {
            matched = (int)i;
            break;
        }
    }
    int pick = (matched >= 0) ? matched : first_vtodo;
    char pick_href[160] = "", pick_name[48] = "";
    if (pick >= 0) {
        snprintf(pick_href, sizeof(pick_href), "%s", s_lists[pick].href);
        snprintf(pick_name, sizeof(pick_name), "%s", s_lists[pick].name);
    }
    xSemaphoreGive(s_mtx);

    if (pick >= 0 && strcmp(pick_href, cur_href) != 0) {
        g3k_state_lock();
        snprintf(g3k_state_get()->settings.todo_cal_href, sizeof(g3k_state_get()->settings.todo_cal_href), "%s", pick_href);
        snprintf(g3k_state_get()->settings.todo_cal_name, sizeof(g3k_state_get()->settings.todo_cal_name), "%s", pick_name);
        g3k_state_unlock();
        g3k_state_save_settings();
        ESP_LOGI(TAG, "Auto-selected ToDo list: '%s' (%s)", pick_name, pick_href);
    }
    return true;
}

static bool decode_calendar_data(const char *start, const char *end, char **buf, size_t *cap)
{
    size_t need = (size_t)(end - start) + 1;
    if (need > CALDAV_HTTP_MAX_RESP) return false;
    if (need > *cap) {
        char *next = ps_calloc(1, need);
        if (!next) return false;
        free(*buf);
        *buf = next;
        *cap = need;
    }
    xml_unescape(start, need - 1, *buf, *cap);
    return strstr(*buf, "END:VCALENDAR") != NULL;
}

/* Distinguish a clean end of the report from an unterminated last response. */
static bool report_finished(const char **cursor, const char *end)
{
    while (*cursor < end && isspace((unsigned char)**cursor)) (*cursor)++;
    return *cursor == end;
}

static bool fetch_tasks_sync(esp_http_client_handle_t cli, const g3k_nextcloud_state_t *nc, bool force)
{
    char href[160] = "", cname[48] = "", cur_ctag[96] = "", account[160] = "";
    snprintf(account, sizeof(account), "%s", nc ? nc->url : "");

    g3k_state_lock();
    snprintf(href, sizeof(href), "%s", g3k_state_get()->settings.todo_cal_href);
    snprintf(cname, sizeof(cname), "%s", g3k_state_get()->settings.todo_cal_name);
    g3k_state_unlock();

    if (!href[0]) {
        set_status("No Nextcloud Tasks list");
        return false;
    }

    /* CTag check: skip full REPORT download only when snapshot already matches this account+list */
    bool ctag_unchanged = false;
    uint32_t req_seq = 0;
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    req_seq = s_tasks_req_seq;
    for (size_t i = 0; i < s_list_n; i++) {
        if (strcmp(s_lists[i].href, href) == 0) {
            snprintf(cur_ctag, sizeof(cur_ctag), "%s", s_lists[i].ctag);
            break;
        }
    }
    if (!force && cur_ctag[0] && s_tasks_synced_ctag[0] &&
        strcmp(cur_ctag, s_tasks_synced_ctag) == 0 && s_task_n > 0 &&
        tasks_snapshot_matches_locked(account, href)) {
        ctag_unchanged = true;
        snprintf(s_status, sizeof(s_status), "%s (%u)", cname[0] ? cname : "Tasks", (unsigned)s_task_n);
        s_gen++;
    }
    xSemaphoreGive(s_mtx);

    if (ctag_unchanged) {
        s_last_tasks_sync_us = esp_timer_get_time();
        ESP_LOGI(TAG, "CTag unchanged for '%s' -> skipped VTODO REPORT", cname);
        return true;
    }

    char url[400];
    build_full_url(url, sizeof(url), nc->url, href);

    static const char *k_report =
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
        "<c:calendar-query xmlns:d=\"DAV:\" xmlns:c=\"urn:ietf:params:xml:ns:caldav\">"
        "<d:prop><d:getetag/><c:calendar-data/></d:prop>"
        "<c:filter><c:comp-filter name=\"VCALENDAR\"><c:comp-filter name=\"VTODO\"/></c:comp-filter></c:filter>"
        "</c:calendar-query>";

    char *body = NULL;
    size_t blen = 0;
    int st = caldav_http_req(cli, url, HTTP_METHOD_REPORT, "1",
                             "application/xml; charset=utf-8", k_report, &body, &blen);
    if (st != 207 || !body) {
        char msg[48];
        snprintf(msg, sizeof(msg), "Sync error (HTTP %d)", st);
        set_status(msg);
        free(body);
        return false;
    }

    g3k_caldav_task_t *tmp = NULL;
    size_t tmp_cap = 0;
    size_t ics_cap = 32768;
    char *ics_buf = ps_calloc(1, ics_cap);
    const char *failure = "Incomplete task report";
    if (!tasks_vec_ensure_cap(&tmp, &tmp_cap, G3K_CALDAV_MAX_TASKS) || !ics_buf) {
        failure = "Task sync out of memory";
        goto incomplete;
    }

    size_t cnt = 0;
    const char *p = body, *end = body + blen;
    const char *rs = NULL, *re = NULL;
    if (!find_xml_tag_content(body, end, "multistatus", &p, &end)) goto incomplete;
    while (!report_finished(&p, end)) {
        p = find_xml_tag_content(p, end, "response", &rs, &re);
        if (!p) goto incomplete;
        const char *hs = NULL, *he = NULL;
        const char *es = NULL, *ee = NULL;
        const char *ds = NULL, *de = NULL;
        if (!find_xml_tag_content(rs, re, "calendar-data", &ds, &de) || de <= ds) goto incomplete;
        if (!tasks_vec_ensure_cap(&tmp, &tmp_cap, cnt + 1)) {
            failure = cnt >= G3K_CALDAV_HARD_MAX_TASKS ? "Task limit exceeded" : "Task sync out of memory";
            goto incomplete;
        }
        char thref[224] = "";
        if (find_xml_tag_content(rs, re, "href", &hs, &he) && he > hs) {
            xml_unescape(hs, (size_t)(he - hs), thref, sizeof(thref));
            if (strlen(thref) >= sizeof(thref) - 1) goto incomplete;
        }
        char tetag[96] = "";
        if (find_xml_tag_content(rs, re, "getetag", &es, &ee) && ee > es) {
            xml_unescape(es, (size_t)(ee - es), tetag, sizeof(tetag));
        }
        if (!thref[0] || !decode_calendar_data(ds, de, &ics_buf, &ics_cap) ||
            !parse_vtodo_ics(ics_buf, thref, &tmp[cnt])) goto incomplete;
        snprintf(tmp[cnt].etag, sizeof(tmp[cnt].etag), "%s", tetag);
        cnt++;
    }
    free(ics_buf);
    free(body);

    if (cnt > 1) qsort(tmp, cnt, sizeof(g3k_caldav_task_t), cmp_task);

    /* Reject stale completion if requested list changed while REPORT was in flight */
    char cur_href[160] = "";
    g3k_state_lock();
    snprintf(cur_href, sizeof(cur_href), "%s", g3k_state_get()->settings.todo_cal_href);
    g3k_state_unlock();

    xSemaphoreTake(s_mtx, portMAX_DELAY);
    if (s_tasks_req_seq != req_seq || strcmp(cur_href, href) != 0) {
        xSemaphoreGive(s_mtx);
        free(tmp);
        ESP_LOGW(TAG, "Discarding stale VTODO report for '%s' (now requesting '%s')", href, cur_href);
        return false;
    }
    g3k_caldav_task_t *old = s_tasks;
    s_tasks = tmp;
    s_task_cap = tmp_cap;
    s_task_n = cnt;
    snprintf(s_tasks_snap_account, sizeof(s_tasks_snap_account), "%s", account);
    snprintf(s_tasks_snap_href, sizeof(s_tasks_snap_href), "%s", href);
    snprintf(s_tasks_snap_name, sizeof(s_tasks_snap_name), "%s", cname);
    snprintf(s_tasks_synced_ctag, sizeof(s_tasks_synced_ctag), "%s", cur_ctag);
    snprintf(s_status, sizeof(s_status), "%s (%u)", cname[0] ? cname : "Tasks", (unsigned)s_task_n);
    s_gen++;
    xSemaphoreGive(s_mtx);
    free(old);

    s_last_tasks_sync_us = esp_timer_get_time();
    save_todo_cache();
    ESP_LOGI(TAG, "Fetched %u VTODO task(s) from '%s'", (unsigned)cnt, cname);
    return true;

incomplete:
    free(ics_buf);
    free(tmp);
    free(body);
    set_status(failure);
    return false;
}

/* CalDAV requires UTC bounds, but the agenda groups events by local date.
 * Resolve each midnight separately because the UTC offset can change mid-month. */
static bool month_start_utc(int year, int month, char out[17])
{
    struct tm local = {
        .tm_year = year - 1900,
        .tm_mon = month - 1,
        .tm_mday = 1,
        .tm_isdst = -1,
    };
    time_t t = mktime(&local);
    struct tm utc;
    return t != (time_t)-1 && gmtime_r(&t, &utc) &&
           strftime(out, 17, "%Y%m%dT%H%M%SZ", &utc) == 16;
}

static bool fetch_events_sync(esp_http_client_handle_t cli, const g3k_nextcloud_state_t *nc, int year, int month)
{
    char range_start[17], range_end[17];
    /* mktime normalizes month 13 to January of the next year. */
    if (year < 1 || year > 9999 || month < 1 || month > 12 ||
        !month_start_utc(year, month, range_start) || !month_start_utc(year, month + 1, range_end)) {
        set_status("Invalid calendar range");
        return false;
    }

    if (s_list_n == 0) {
        if (!discover_calendars_sync(cli, nc)) return false;
    }

    char report[512];
    snprintf(report, sizeof(report),
             "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
             "<c:calendar-query xmlns:d=\"DAV:\" xmlns:c=\"urn:ietf:params:xml:ns:caldav\">"
             "<d:prop><c:calendar-data/></d:prop>"
             "<c:filter><c:comp-filter name=\"VCALENDAR\">"
             "<c:comp-filter name=\"VEVENT\">"
             "<c:time-range start=\"%s\" end=\"%s\"/>"
             "</c:comp-filter></c:comp-filter></c:filter></c:calendar-query>",
             range_start, range_end);

    g3k_caldav_list_t *lcopy = ps_calloc(G3K_CALDAV_MAX_LISTS, sizeof(g3k_caldav_list_t));
    g3k_caldav_event_t *tmp  = ps_calloc(G3K_CALDAV_MAX_EVENTS, sizeof(g3k_caldav_event_t));
    size_t ics_cap = 8192;
    char *ics_buf = ps_calloc(1, ics_cap);
    if (!lcopy || !tmp || !ics_buf) { free(lcopy); free(tmp); free(ics_buf); return false; }

    xSemaphoreTake(s_mtx, portMAX_DELAY);
    size_t ln = s_list_n;
    memcpy(lcopy, s_lists, ln * sizeof(g3k_caldav_list_t));
    xSemaphoreGive(s_mtx);

    size_t cnt = 0;
    bool had_err = false;
    for (size_t i = 0; i < ln && !had_err; i++) {
        if (!lcopy[i].supports_vevent) continue;
        char url[400];
        build_full_url(url, sizeof(url), nc->url, lcopy[i].href);
        char *body = NULL;
        size_t blen = 0;
        int st = caldav_http_req(cli, url, HTTP_METHOD_REPORT, "1",
                                 "application/xml; charset=utf-8", report, &body, &blen);
        if (st == 207 && body) {
            const char *p = body, *end = body + blen;
            const char *rs = NULL, *re = NULL;
            if (!find_xml_tag_content(body, end, "multistatus", &p, &end)) had_err = true;
            while (!had_err && !report_finished(&p, end)) {
                p = find_xml_tag_content(p, end, "response", &rs, &re);
                if (!p) { had_err = true; break; }
                const char *ds = NULL, *de = NULL;
                g3k_caldav_event_t event = {0};
                if (!find_xml_tag_content(rs, re, "calendar-data", &ds, &de) || de <= ds ||
                    !decode_calendar_data(ds, de, &ics_buf, &ics_cap) ||
                    !parse_vevent_ics(ics_buf, lcopy[i].name, &event)) {
                    had_err = true;
                    break;
                }
                if (event.year != (uint16_t)year || event.month != (uint8_t)month) continue;
                if (cnt == G3K_CALDAV_MAX_EVENTS) {
                    had_err = true;
                    break;
                }
                tmp[cnt++] = event;
            }
        } else {
            had_err = true;
        }
        free(body);
    }

    free(lcopy);
    free(ics_buf);
    if (had_err) {
        free(tmp);
        set_status(cnt == G3K_CALDAV_MAX_EVENTS ? "Event limit exceeded" : "Incomplete calendar sync");
        return false;
    }
    if (cnt > 1) qsort(tmp, cnt, sizeof(g3k_caldav_event_t), cmp_event);

    xSemaphoreTake(s_mtx, portMAX_DELAY);
    g3k_caldav_event_t *old = s_events;
    s_events = tmp;
    s_event_n  = cnt;
    s_ev_year  = year;
    s_ev_month = month;
    s_gen++;
    xSemaphoreGive(s_mtx);
    free(old);
    s_last_events_sync_us = esp_timer_get_time();
    save_cal_cache();
    ESP_LOGI(TAG, "Fetched %u VEVENT(s) for %04d-%02d", (unsigned)cnt, year, month);
    return true;
}

static void format_utc_stamp(char *out, size_t out_sz)
{
    time_t now = time(NULL);
    struct tm utm = {0};
    gmtime_r(&now, &utm);
    snprintf(out, out_sz, "%04u%02u%02uT%02u%02u%02uZ",
             (unsigned)((utm.tm_year + 1900) % 10000), (unsigned)((utm.tm_mon + 1) % 100),
             (unsigned)(utm.tm_mday % 100), (unsigned)(utm.tm_hour % 100),
             (unsigned)(utm.tm_min % 100), (unsigned)(utm.tm_sec % 100));
}

static bool ics_prop_matches(const char *line, size_t len, const char *prop)
{
    size_t plen = strlen(prop);
    if (len <= plen) return false;
    if (strncasecmp(line, prop, plen) != 0) return false;
    return (line[plen] == ':' || line[plen] == ';');
}

/* Extract unfolded top-level UID and RECURRENCE-ID suffix from the VTODO block
 * starting at `block_start` (immediately after BEGIN:VTODO), ignoring nested VALARM. */
static void ics_vtodo_extract_ids(const char *block_start,
                                  char *uid_out, size_t uid_sz,
                                  char *rid_out, size_t rid_sz)
{
    if (uid_out && uid_sz) uid_out[0] = '\0';
    if (rid_out && rid_sz) rid_out[0] = '\0';

    int alarm_depth = 0;
    const char *p = block_start;
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t raw_len = nl ? (size_t)(nl - p) : strlen(p);
        size_t len = raw_len;
        if (len > 0 && p[len - 1] == '\r') len--;
        const char *next = nl ? (nl + 1) : (p + raw_len);

        if (len == 12 && strncasecmp(p, "BEGIN:VALARM", 12) == 0) {
            alarm_depth++;
            p = next;
            continue;
        }
        if (len == 10 && strncasecmp(p, "END:VALARM", 10) == 0) {
            if (alarm_depth > 0) alarm_depth--;
            p = next;
            continue;
        }
        if (alarm_depth > 0) {
            p = next;
            continue;
        }
        if (len == 9 && strncasecmp(p, "END:VTODO", 9) == 0) {
            return;
        }

        bool is_uid = ics_prop_matches(p, len, "UID");
        bool is_rid = !is_uid && ics_prop_matches(p, len, "RECURRENCE-ID");
        if (is_uid || is_rid) {
            char unfolded[192];
            size_t ulen = 0;
            size_t cp = len < sizeof(unfolded) - 1 ? len : sizeof(unfolded) - 1;
            memcpy(unfolded, p, cp);
            ulen = cp;
            /* Collect any RFC 5545 folded continuation lines */
            while (*next == ' ' || *next == '\t') {
                const char *fnl = strchr(next, '\n');
                size_t fraw = fnl ? (size_t)(fnl - next) : strlen(next);
                size_t flen = fraw;
                if (flen > 0 && next[flen - 1] == '\r') flen--;
                if (flen > 1 && ulen < sizeof(unfolded) - 1) {
                    size_t take = (flen - 1 < sizeof(unfolded) - 1 - ulen)
                                  ? (flen - 1) : (sizeof(unfolded) - 1 - ulen);
                    memcpy(unfolded + ulen, next + 1, take);
                    ulen += take;
                }
                next = fnl ? (fnl + 1) : (next + fraw);
            }
            while (ulen > 0 && unfolded[ulen - 1] == ' ') ulen--;
            unfolded[ulen] = '\0';

            if (is_uid && uid_out && uid_sz) {
                const char *colon = strchr(unfolded, ':');
                if (colon) snprintf(uid_out, uid_sz, "%.*s", (int)(uid_sz - 1), colon + 1);
            } else if (is_rid && rid_out && rid_sz) {
                snprintf(rid_out, rid_sz, "%.*s", (int)(rid_sz - 1), unfolded + 13);
            }
        }
        p = next;
    }
}

/* Surgically patch STATUS / PERCENT-COMPLETE / COMPLETED / DTSTAMP / LAST-MODIFIED
 * inside ONLY the VTODO matching exact (target_uid, target_rec_id) outside VALARM,
 * preserving DUE (with time/TZID), PRIORITY, CATEGORIES, RRULE, VALARM, and all
 * other VTODO components (master or exceptions) untouched. */
static bool patch_vtodo_ics(const char *orig,
                            const char *target_uid,
                            const char *target_rec_id,
                            bool completed, const char *stamp,
                            char *out, size_t out_sz)
{
    const char *want_rid = target_rec_id ? target_rec_id : "";
    size_t opos = 0;
    bool in_vtodo   = false;
    bool patch_this = false;
    bool patched    = false;
    int  alarm_depth = 0;
    bool skip_folded = false;

    const char *p = orig;
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t raw_len = nl ? (size_t)(nl - p) : strlen(p);
        size_t len = raw_len;
        if (len > 0 && p[len - 1] == '\r') len--;

        const char *next = nl ? (nl + 1) : (p + raw_len);
        bool is_fold = (len > 0 && (p[0] == ' ' || p[0] == '\t'));
        if (is_fold && skip_folded) {
            p = next;
            continue;
        }
        skip_folded = false;

        if (!in_vtodo && len == 11 && strncasecmp(p, "BEGIN:VTODO", 11) == 0) {
            in_vtodo    = true;
            alarm_depth = 0;
            if (!patched) {
                char blk_uid[96], blk_rid[96];
                ics_vtodo_extract_ids(next, blk_uid, sizeof(blk_uid), blk_rid, sizeof(blk_rid));
                bool uid_ok = (!target_uid || !target_uid[0] || strcmp(blk_uid, target_uid) == 0);
                bool rid_ok = (strcmp(blk_rid, want_rid) == 0);
                patch_this = uid_ok && rid_ok;
            } else {
                patch_this = false;
            }
        } else if (in_vtodo) {
            if (len == 12 && strncasecmp(p, "BEGIN:VALARM", 12) == 0) {
                alarm_depth++;
            } else if (len == 10 && strncasecmp(p, "END:VALARM", 10) == 0) {
                if (alarm_depth > 0) alarm_depth--;
            } else if (alarm_depth == 0 && len == 9 && strncasecmp(p, "END:VTODO", 9) == 0) {
                if (patch_this) {
                    int add = snprintf(out + opos, out_sz - opos,
                                       "DTSTAMP:%s\r\n"
                                       "LAST-MODIFIED:%s\r\n"
                                       "STATUS:%s\r\n"
                                       "PERCENT-COMPLETE:%d\r\n"
                                       "%s%s%s",
                                       stamp, stamp,
                                       completed ? "COMPLETED" : "NEEDS-ACTION",
                                       completed ? 100 : 0,
                                       completed ? "COMPLETED:" : "",
                                       completed ? stamp : "",
                                       completed ? "\r\n" : "");
                    if (add < 0 || opos + (size_t)add >= out_sz) return false;
                    opos += (size_t)add;
                    patched = true;
                }
                in_vtodo   = false;
                patch_this = false;
            } else if (patch_this && alarm_depth == 0 &&
                       (ics_prop_matches(p, len, "STATUS") ||
                        ics_prop_matches(p, len, "PERCENT-COMPLETE") ||
                        ics_prop_matches(p, len, "COMPLETED") ||
                        ics_prop_matches(p, len, "DTSTAMP") ||
                        ics_prop_matches(p, len, "LAST-MODIFIED"))) {
                skip_folded = true;
                p = next;
                continue;
            }
        }

        if (opos + len + 3 >= out_sz) return false;
        if (len > 0) {
            memcpy(out + opos, p, len);
            opos += len;
        }
        out[opos++] = '\r';
        out[opos++] = '\n';
        out[opos]   = '\0';

        p = next;
    }
    return patched;
}

static bool toggle_vtodo_sync(esp_http_client_handle_t cli, const g3k_nextcloud_state_t *nc,
                              const g3k_caldav_task_t *t, char *out_new_etag, size_t etag_sz,
                              bool *out_conflict)
{
    if (out_new_etag && etag_sz) out_new_etag[0] = '\0';
    if (out_conflict) *out_conflict = false;

    /* Require a strong cached validator for the version being toggled.
     * Without one we cannot prove another client did not edit this task first. */
    if (!caldav_strong_etag(t->etag)) {
        ESP_LOGW(TAG, "Refusing toggle on %s without strong cached ETag ('%s')", t->uid, t->etag);
        if (out_conflict) *out_conflict = true;
        return false;
    }

    char url[400];
    build_full_url(url, sizeof(url), nc->url, t->href);

    char *orig = NULL;
    size_t orig_len = 0;
    char get_etag[96] = "";
    int gst = caldav_http_req_ex(cli, url, HTTP_METHOD_GET, NULL, NULL, NULL, NULL,
                                 &orig, &orig_len, get_etag, sizeof(get_etag));
    if (gst < 200 || gst >= 300 || !orig || orig_len == 0) {
        ESP_LOGW(TAG, "GET VTODO %s failed (HTTP %d) — aborting to preserve metadata", t->uid, gst);
        free(orig);
        return false;
    }

    /* Require a matching strong validator from GET before issuing conditional PUT */
    if (!caldav_strong_etag(get_etag) || strcmp(t->etag, get_etag) != 0) {
        ESP_LOGW(TAG, "ETag validation failed on %s (cached=%s remote=%s) — aborting overwrite",
                 t->uid, t->etag, get_etag);
        free(orig);
        if (out_conflict) *out_conflict = true;
        return false;
    }

    size_t out_sz = orig_len + 512;
    char *patched = ps_calloc(1, out_sz);
    if (!patched) {
        free(orig);
        return false;
    }

    char stamp[64];
    format_utc_stamp(stamp, sizeof(stamp));
    bool ok = patch_vtodo_ics(orig, t->uid, t->recurrence_id, t->completed, stamp, patched, out_sz);
    free(orig);
    if (!ok) {
        ESP_LOGW(TAG, "Failed to patch VTODO %s", t->uid);
        free(patched);
        return false;
    }

    int pst = caldav_http_req_ex(cli, url, HTTP_METHOD_PUT, NULL,
                                 "text/calendar; charset=utf-8", t->etag, patched,
                                 NULL, NULL, out_new_etag, etag_sz);
    free(patched);
    ESP_LOGI(TAG, "PATCH+PUT VTODO %s (If-Match=%s) -> HTTP %d",
             t->uid, t->etag, pst);
    if (pst == 412 && out_conflict) *out_conflict = true;
    return (pst >= 200 && pst < 300);
}

static bool put_vtodo_sync(esp_http_client_handle_t cli, const g3k_nextcloud_state_t *nc, const g3k_caldav_task_t *t)
{
    char url[400];
    build_full_url(url, sizeof(url), nc->url, t->href);

    char stamp[64];
    format_utc_stamp(stamp, sizeof(stamp));

    char esc_sum[256], esc_desc[384], due_line[64] = "", prio_line[32] = "", comp_line[96] = "";
    ics_escape(t->summary, esc_sum, sizeof(esc_sum));
    ics_escape(t->description, esc_desc, sizeof(esc_desc));

    if (strlen(t->due) >= 16 && t->due[4] == '-' && t->due[7] == '-' && t->due[13] == ':') {
        snprintf(due_line, sizeof(due_line), "DUE:%.4s%.2s%.2sT%.2s%.2s00\r\n",
                 t->due, t->due + 5, t->due + 8, t->due + 11, t->due + 14);
    } else if (strlen(t->due) >= 10 && t->due[4] == '-' && t->due[7] == '-') {
        snprintf(due_line, sizeof(due_line), "DUE;VALUE=DATE:%.4s%.2s%.2s\r\n",
                 t->due, t->due + 5, t->due + 8);
    }
    if (t->priority > 0 && t->priority <= 9) {
        snprintf(prio_line, sizeof(prio_line), "PRIORITY:%u\r\n", (unsigned)t->priority);
    }
    if (t->completed) {
        snprintf(comp_line, sizeof(comp_line), "COMPLETED:%s\r\n", stamp);
    }

    char *ics = ps_calloc(1, 1536);
    if (!ics) return false;
    snprintf(ics, 1536,
             "BEGIN:VCALENDAR\r\n"
             "VERSION:2.0\r\n"
             "PRODID:-//Gadget3000//Tab5//EN\r\n"
             "BEGIN:VTODO\r\n"
             "UID:%s\r\n"
             "DTSTAMP:%s\r\n"
             "SUMMARY:%s\r\n"
             "%s%s%s"
             "STATUS:%s\r\n"
             "PERCENT-COMPLETE:%d\r\n"
             "%s%s%s"
             "END:VTODO\r\n"
             "END:VCALENDAR\r\n",
             t->uid, stamp, esc_sum,
             esc_desc[0] ? "DESCRIPTION:" : "", esc_desc[0] ? esc_desc : "", esc_desc[0] ? "\r\n" : "",
             t->completed ? "COMPLETED" : "NEEDS-ACTION",
             t->completed ? 100 : 0,
             due_line, prio_line, comp_line);

    int st = caldav_http_req(cli, url, HTTP_METHOD_PUT, NULL,
                             "text/calendar; charset=utf-8", ics, NULL, NULL);
    free(ics);
    ESP_LOGI(TAG, "PUT VTODO %s -> HTTP %d", t->uid, st);
    return (st >= 200 && st < 300);
}

/* ==================== ASYNC WORKER ==================== */
typedef enum {
    JOB_SYNC_TASKS = 0,
    JOB_TOGGLE_TASK,
    JOB_CREATE_TASK,
    JOB_DELETE_TASK,
    JOB_SYNC_EVENTS,
} caldav_job_kind_t;

typedef struct {
    caldav_job_kind_t kind;
    char arg1[128];
    char arg2[32];
    int  year;
    int  month;
    bool force;
} caldav_job_t;

static void caldav_worker_task(void *pv)
{
    caldav_job_t *job = (caldav_job_t *)pv;
    g3k_nextcloud_state_t nc;
    bool wifi_ok = false;
    bool ok = true;

    g3k_state_lock();
    nc      = g3k_state_get()->nextcloud;
    wifi_ok = g3k_state_get()->wifi.connected;
    g3k_state_unlock();

    if (!nc.url[0] || !nc.username[0]) {
        set_status("Nextcloud not configured");
        goto done;
    }
    if (!wifi_ok) {
        set_status("Offline (cached)");
        if (job->force || job->kind == JOB_TOGGLE_TASK ||
            job->kind == JOB_CREATE_TASK || job->kind == JOB_DELETE_TASK) {
            ok = false;
        }
        goto done;
    }

    s_net_syncing = true;

    esp_http_client_handle_t session = caldav_session_open(&nc, nc.url);
    if (!session) {
        set_status("Out of memory");
        ok = false;
        goto done;
    }

    if (job->kind == JOB_SYNC_TASKS) {
        set_status("Syncing tasks...");
        if (discover_calendars_sync(session, &nc)) {
            if (!fetch_tasks_sync(session, &nc, job->force)) ok = false;
        } else {
            set_status("CalDAV discovery failed");
            ok = false;
        }
        if (ok) {
            s_tasks_fail_cnt = 0;
            s_tasks_next_retry_us = 0;
            if (s_tasks_list_persist_pending) {
                s_tasks_list_persist_pending = false;
                g3k_state_save_settings();
            }
        } else {
            static const uint32_t k_backoff_s[5] = { 30, 60, 120, 300, 600 };
            uint8_t idx = s_tasks_fail_cnt < 5 ? s_tasks_fail_cnt : 4;
            if (s_tasks_fail_cnt < 5) s_tasks_fail_cnt++;
            s_tasks_next_retry_us = esp_timer_get_time() + (int64_t)k_backoff_s[idx] * 1000000LL;
            ESP_LOGW(TAG, "ToDo sync failed (streak=%u), next auto-retry in %us",
                     (unsigned)s_tasks_fail_cnt, (unsigned)k_backoff_s[idx]);
        }
    } else if (job->kind == JOB_TOGGLE_TASK) {
        g3k_caldav_task_t t = {0};
        bool found = false;
        char req_href[160] = "";
        g3k_state_lock();
        snprintf(req_href, sizeof(req_href), "%s", g3k_state_get()->settings.todo_cal_href);
        g3k_state_unlock();
        xSemaphoreTake(s_mtx, portMAX_DELAY);
        if (tasks_snapshot_matches_locked(nc.url, req_href)) {
            for (size_t i = 0; i < s_task_n; i++) {
                if (strcmp(s_tasks[i].uid, job->arg1) == 0) {
                    /* Mark pending (rendered gray in UI) WITHOUT flipping completed until server confirms */
                    s_tasks[i].pending = true;
                    t = s_tasks[i];
                    t.completed = !s_tasks[i].completed;
                    found = true;
                    s_gen++;
                    break;
                }
            }
        }
        xSemaphoreGive(s_mtx);
        if (found) {
            set_status("Updating task...");
            char new_etag[96] = "";
            bool conflict = false;
            if (toggle_vtodo_sync(session, &nc, &t, new_etag, sizeof(new_etag), &conflict)) {
                xSemaphoreTake(s_mtx, portMAX_DELAY);
                for (size_t i = 0; i < s_task_n; i++) {
                    if (strcmp(s_tasks[i].uid, t.uid) == 0) {
                        s_tasks[i].completed = t.completed;
                        s_tasks[i].pending   = false;
                        if (new_etag[0]) snprintf(s_tasks[i].etag, sizeof(s_tasks[i].etag), "%s", new_etag);
                        else             s_tasks[i].etag[0] = '\0';
                        qsort(s_tasks, s_task_n, sizeof(g3k_caldav_task_t), cmp_task);
                        s_gen++;
                        break;
                    }
                }
                xSemaphoreGive(s_mtx);
                s_tasks_synced_ctag[0] = '\0';
                save_todo_cache();
                set_status("Synced");
            } else {
                xSemaphoreTake(s_mtx, portMAX_DELAY);
                for (size_t i = 0; i < s_task_n; i++) {
                    if (strcmp(s_tasks[i].uid, t.uid) == 0) {
                        s_tasks[i].pending = false;
                        s_gen++;
                        break;
                    }
                }
                xSemaphoreGive(s_mtx);
                if (conflict) {
                    set_status("Conflict - refreshing...");
                    s_tasks_synced_ctag[0] = '\0';
                    fetch_tasks_sync(session, &nc, true);
                } else {
                    set_status("Update failed");
                }
                ok = false;
            }
        }
    } else if (job->kind == JOB_CREATE_TASK) {
        char cal_href[160];
        g3k_state_lock();
        snprintf(cal_href, sizeof(cal_href), "%s", g3k_state_get()->settings.todo_cal_href);
        g3k_state_unlock();
        if (!cal_href[0]) {
            discover_calendars_sync(session, &nc);
            g3k_state_lock();
            snprintf(cal_href, sizeof(cal_href), "%s", g3k_state_get()->settings.todo_cal_href);
            g3k_state_unlock();
        }
        if (cal_href[0]) {
            g3k_caldav_task_t nt = {0};
            snprintf(nt.uid, sizeof(nt.uid), "g3k-%llu-%04x@tab5",
                     (unsigned long long)time(NULL), (unsigned)(esp_random() & 0xFFFF));
            size_t hl = strlen(cal_href);
            snprintf(nt.href, sizeof(nt.href), "%.140s%s%.70s.ics",
                     cal_href, (hl > 0 && cal_href[hl - 1] == '/') ? "" : "/", nt.uid);
            snprintf(nt.summary, sizeof(nt.summary), "%.127s", job->arg1);
            snprintf(nt.due, sizeof(nt.due), "%.19s", job->arg2);
            nt.completed = false;

            set_status("Creating task...");
            if (put_vtodo_sync(session, &nc, &nt)) {
                s_tasks_synced_ctag[0] = '\0';
                if (!fetch_tasks_sync(session, &nc, true)) ok = false;
            } else {
                set_status("Create failed");
                ok = false;
            }
        } else {
            ok = false;
        }
    } else if (job->kind == JOB_DELETE_TASK) {
        char href[224] = "";
        char etag[96]  = "";
        char req_href[160] = "";
        g3k_state_lock();
        snprintf(req_href, sizeof(req_href), "%s", g3k_state_get()->settings.todo_cal_href);
        g3k_state_unlock();
        bool snap_ok = false;
        xSemaphoreTake(s_mtx, portMAX_DELAY);
        snap_ok = tasks_snapshot_matches_locked(nc.url, req_href);
        if (snap_ok) {
            for (size_t i = 0; i < s_task_n; i++) {
                if (strcmp(s_tasks[i].uid, job->arg1) == 0) {
                    snprintf(href, sizeof(href), "%s", s_tasks[i].href);
                    snprintf(etag, sizeof(etag), "%s", s_tasks[i].etag);
                    if (!caldav_strong_etag(etag)) {
                        etag[0] = '\0';
                    }
                    s_tasks[i].pending = href[0] && etag[0];
                    s_gen++;
                    break;
                }
            }
        }
        xSemaphoreGive(s_mtx);
        if (!snap_ok) {
            ok = false;
            set_status("Task list changed - refresh required");
        } else if (!href[0] || !etag[0]) {
            /* A fresh tag may describe someone else's edit. Require a new user action. */
            ok = false;
            if (fetch_tasks_sync(session, &nc, true)) set_status("Refreshed. Review before deleting");
            else set_status("Cannot verify task version");
        } else {
            char url[400];
            build_full_url(url, sizeof(url), nc.url, href);
            set_status("Deleting task...");
            int st = caldav_http_req_ex(session, url, HTTP_METHOD_DELETE, NULL, NULL,
                                        etag, NULL, NULL, NULL, NULL, 0);
            if (st == 200 || st == 204 || st == 404) {
                xSemaphoreTake(s_mtx, portMAX_DELAY);
                for (size_t i = 0; i < s_task_n; ++i) {
                    if (strcmp(s_tasks[i].href, href) != 0) continue;
                    memmove(&s_tasks[i], &s_tasks[i + 1], (s_task_n - i - 1) * sizeof(*s_tasks));
                    s_task_n--;
                    break;
                }
                s_tasks_synced_ctag[0] = '\0';
                s_last_tasks_sync_us = 0;
                s_gen++;
                xSemaphoreGive(s_mtx);
                save_todo_cache();
                if (!fetch_tasks_sync(session, &nc, true)) set_status("Deleted. Refresh pending");
            } else {
                xSemaphoreTake(s_mtx, portMAX_DELAY);
                for (size_t i = 0; i < s_task_n; i++) {
                    if (strcmp(s_tasks[i].uid, job->arg1) == 0) {
                        s_tasks[i].pending = false;
                        s_gen++;
                        break;
                    }
                }
                xSemaphoreGive(s_mtx);
                if (st == 412) {
                    set_status("Conflict - refreshing...");
                    s_tasks_synced_ctag[0] = '\0';
                    fetch_tasks_sync(session, &nc, true);
                } else {
                    set_status("Delete failed");
                }
                ok = false;
            }
        }
    } else if (job->kind == JOB_SYNC_EVENTS) {
        if (!fetch_events_sync(session, &nc, job->year, job->month)) ok = false;
        if (ok) {
            s_events_fail_cnt = 0;
            s_events_next_retry_us = 0;
        } else {
            static const uint32_t k_backoff_s[5] = { 30, 60, 120, 300, 600 };
            uint8_t idx = s_events_fail_cnt < 5 ? s_events_fail_cnt : 4;
            if (s_events_fail_cnt < 5) s_events_fail_cnt++;
            s_events_next_retry_us = esp_timer_get_time() + (int64_t)k_backoff_s[idx] * 1000000LL;
        }
    }

    esp_http_client_close(session);
    esp_http_client_cleanup(session);

done:
    if (!ok) {
        hal_tab5_kbd_notify_sync_error();
    }
    free(job);
    s_net_syncing = false;
    s_busy = false;
    vTaskDeleteWithCaps(NULL);
}

static esp_err_t spawn_job(caldav_job_t *job)
{
    ensure_init();
    if (s_busy) { free(job); return ESP_ERR_INVALID_STATE; }
    s_busy = true;
    BaseType_t ok = xTaskCreatePinnedToCoreWithCaps(
        caldav_worker_task, "g3k_caldav", 12288, job, 3, NULL, 1,
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (ok != pdPASS) {
        s_busy = false;
        free(job);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t g3k_caldav_sync_tasks_async(void)
{
    s_tasks_fail_cnt = 0;
    s_tasks_next_retry_us = 0;
    caldav_job_t *j = calloc(1, sizeof(caldav_job_t));
    if (!j) return ESP_ERR_NO_MEM;
    j->kind  = JOB_SYNC_TASKS;
    j->force = true;
    return spawn_job(j);
}

esp_err_t g3k_caldav_sync_tasks_if_stale_async(void)
{
    if (hal_power_get_state() == HAL_PWR_SLEEP) return ESP_OK;
    int64_t now = esp_timer_get_time();
    if (s_tasks_next_retry_us > 0 && now < s_tasks_next_retry_us) {
        return ESP_OK;
    }
    if (s_last_tasks_sync_us > 0 && (now - s_last_tasks_sync_us) < (int64_t)CALDAV_TODO_TTL_US) {
        return ESP_OK;
    }
    g3k_state_lock();
    bool ok = g3k_state_get()->wifi.connected &&
              g3k_state_get()->nextcloud.url[0] && g3k_state_get()->nextcloud.username[0];
    g3k_state_unlock();
    if (!ok) return ESP_OK;

    caldav_job_t *j = calloc(1, sizeof(caldav_job_t));
    if (!j) return ESP_ERR_NO_MEM;
    j->kind  = JOB_SYNC_TASKS;
    j->force = false;
    return spawn_job(j);
}

static bool current_tasks_snapshot_matches(void)
{
    char req_account[160] = "", req_href[160] = "";
    g3k_state_lock();
    snprintf(req_account, sizeof(req_account), "%s", g3k_state_get()->nextcloud.url);
    snprintf(req_href, sizeof(req_href), "%s", g3k_state_get()->settings.todo_cal_href);
    g3k_state_unlock();
    ensure_init();
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    bool match = tasks_snapshot_matches_locked(req_account, req_href);
    xSemaphoreGive(s_mtx);
    return match;
}

esp_err_t g3k_caldav_toggle_task_async(const char *uid)
{
    if (!uid || !uid[0]) return ESP_ERR_INVALID_ARG;
    if (!current_tasks_snapshot_matches()) return ESP_ERR_INVALID_STATE;
    caldav_job_t *j = calloc(1, sizeof(caldav_job_t));
    if (!j) return ESP_ERR_NO_MEM;
    j->kind = JOB_TOGGLE_TASK;
    snprintf(j->arg1, sizeof(j->arg1), "%s", uid);
    return spawn_job(j);
}

esp_err_t g3k_caldav_create_task_async(const char *summary, const char *due_ymd)
{
    if (!summary || !summary[0]) return ESP_ERR_INVALID_ARG;
    if (!current_tasks_snapshot_matches()) return ESP_ERR_INVALID_STATE;
    caldav_job_t *j = calloc(1, sizeof(caldav_job_t));
    if (!j) return ESP_ERR_NO_MEM;
    j->kind = JOB_CREATE_TASK;
    snprintf(j->arg1, sizeof(j->arg1), "%s", summary);
    if (due_ymd && due_ymd[0]) snprintf(j->arg2, sizeof(j->arg2), "%s", due_ymd);
    return spawn_job(j);
}

esp_err_t g3k_caldav_delete_task_async(const char *uid)
{
    if (!uid || !uid[0]) return ESP_ERR_INVALID_ARG;
    if (!current_tasks_snapshot_matches()) return ESP_ERR_INVALID_STATE;
    caldav_job_t *j = calloc(1, sizeof(caldav_job_t));
    if (!j) return ESP_ERR_NO_MEM;
    j->kind = JOB_DELETE_TASK;
    snprintf(j->arg1, sizeof(j->arg1), "%s", uid);
    return spawn_job(j);
}

esp_err_t g3k_caldav_sync_events_async(int year, int month)
{
    s_events_fail_cnt = 0;
    s_events_next_retry_us = 0;
    caldav_job_t *j = calloc(1, sizeof(caldav_job_t));
    if (!j) return ESP_ERR_NO_MEM;
    j->kind  = JOB_SYNC_EVENTS;
    j->year  = year;
    j->month = month;
    j->force = true;
    return spawn_job(j);
}

esp_err_t g3k_caldav_sync_events_if_stale_async(int year, int month)
{
    if (hal_power_get_state() == HAL_PWR_SLEEP) return ESP_OK;
    int64_t now = esp_timer_get_time();
    if (s_events_next_retry_us > 0 && now < s_events_next_retry_us) {
        return ESP_OK;
    }
    if (s_ev_year == year && s_ev_month == month &&
        s_last_events_sync_us > 0 && (now - s_last_events_sync_us) < (int64_t)CALDAV_CAL_TTL_US) {
        return ESP_OK;
    }
    g3k_state_lock();
    bool ok = g3k_state_get()->wifi.connected &&
              g3k_state_get()->nextcloud.url[0] && g3k_state_get()->nextcloud.username[0];
    g3k_state_unlock();
    if (!ok) return ESP_OK;

    caldav_job_t *j = calloc(1, sizeof(caldav_job_t));
    if (!j) return ESP_ERR_NO_MEM;
    j->kind  = JOB_SYNC_EVENTS;
    j->year  = year;
    j->month = month;
    j->force = false;
    return spawn_job(j);
}

esp_err_t g3k_caldav_select_task_list(size_t vtodo_idx)
{
    ensure_init();
    if (s_busy) return ESP_ERR_INVALID_STATE;

    g3k_caldav_list_t chosen = {0};
    bool ok = false;
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    size_t vi = 0;
    for (size_t i = 0; i < s_list_n; i++) {
        if (!s_lists[i].supports_vtodo) continue;
        if (vi == vtodo_idx) {
            chosen = s_lists[i];
            ok = true;
            break;
        }
        vi++;
    }
    xSemaphoreGive(s_mtx);
    if (!ok) return ESP_ERR_NOT_FOUND;

    char prev_href[160] = "", prev_name[48] = "";
    g3k_state_lock();
    snprintf(prev_href, sizeof(prev_href), "%s", g3k_state_get()->settings.todo_cal_href);
    snprintf(prev_name, sizeof(prev_name), "%s", g3k_state_get()->settings.todo_cal_name);
    snprintf(g3k_state_get()->settings.todo_cal_href, sizeof(g3k_state_get()->settings.todo_cal_href), "%s", chosen.href);
    snprintf(g3k_state_get()->settings.todo_cal_name, sizeof(g3k_state_get()->settings.todo_cal_name), "%s", chosen.name);
    g3k_state_unlock();

    xSemaphoreTake(s_mtx, portMAX_DELAY);
    char prev_ctag[96];
    snprintf(prev_ctag, sizeof(prev_ctag), "%s", s_tasks_synced_ctag);
    int64_t prev_sync_us = s_last_tasks_sync_us;
    s_tasks_synced_ctag[0] = '\0';
    s_last_tasks_sync_us = 0;
    s_tasks_req_seq++;
    s_tasks_list_persist_pending = true;
    s_gen++;
    xSemaphoreGive(s_mtx);

    esp_err_t err = g3k_caldav_sync_tasks_async();
    if (err != ESP_OK) {
        g3k_state_lock();
        snprintf(g3k_state_get()->settings.todo_cal_href, sizeof(g3k_state_get()->settings.todo_cal_href), "%s", prev_href);
        snprintf(g3k_state_get()->settings.todo_cal_name, sizeof(g3k_state_get()->settings.todo_cal_name), "%s", prev_name);
        g3k_state_unlock();
        xSemaphoreTake(s_mtx, portMAX_DELAY);
        snprintf(s_tasks_synced_ctag, sizeof(s_tasks_synced_ctag), "%s", prev_ctag);
        s_last_tasks_sync_us = prev_sync_us;
        s_tasks_list_persist_pending = false;
        s_gen++;
        xSemaphoreGive(s_mtx);
        return err;
    }
    return ESP_OK;
}

bool g3k_caldav_is_busy(void)
{
    return s_busy;
}

bool g3k_caldav_is_syncing(void)
{
    return s_net_syncing;
}

void g3k_caldav_get_status(char *out, size_t out_sz)
{
    ensure_init();
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    snprintf(out, out_sz, "%s", s_status);
    xSemaphoreGive(s_mtx);
}

uint32_t g3k_caldav_generation(void)
{
    return s_gen;
}

size_t g3k_caldav_get_vtodo_lists(g3k_caldav_list_t *out, size_t max_cnt)
{
    ensure_init();
    size_t n = 0;
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    for (size_t i = 0; i < s_list_n && n < max_cnt; i++) {
        if (s_lists[i].supports_vtodo) {
            if (out) out[n] = s_lists[i];
            n++;
        }
    }
    xSemaphoreGive(s_mtx);
    return n;
}

size_t g3k_caldav_get_task_count(void)
{
    ensure_init();
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    size_t n = s_task_n;
    xSemaphoreGive(s_mtx);
    return n;
}

size_t g3k_caldav_get_tasks(g3k_caldav_task_t *out, size_t max_cnt)
{
    ensure_init();
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    size_t n = s_task_n < max_cnt ? s_task_n : max_cnt;
    if (out && n > 0) memcpy(out, s_tasks, n * sizeof(g3k_caldav_task_t));
    xSemaphoreGive(s_mtx);
    return n;
}

size_t g3k_caldav_get_tasks_snapshot(g3k_caldav_task_t *out, size_t max_cnt,
                                     g3k_caldav_task_snap_info_t *info)
{
    ensure_init();
    char req_account[160] = "", req_href[160] = "", req_name[48] = "";
    g3k_state_lock();
    snprintf(req_account, sizeof(req_account), "%s", g3k_state_get()->nextcloud.url);
    snprintf(req_href, sizeof(req_href), "%s", g3k_state_get()->settings.todo_cal_href);
    snprintf(req_name, sizeof(req_name), "%s", g3k_state_get()->settings.todo_cal_name);
    g3k_state_unlock();

    xSemaphoreTake(s_mtx, portMAX_DELAY);
    bool match = tasks_snapshot_matches_locked(req_account, req_href);
    size_t n = 0;
    if (match) {
        n = s_task_n < max_cnt ? s_task_n : max_cnt;
        if (out && n > 0) memcpy(out, s_tasks, n * sizeof(g3k_caldav_task_t));
    }
    if (info) {
        memset(info, 0, sizeof(*info));
        info->matches_requested = match;
        info->count = match ? s_task_n : 0;
        if (match) {
            snprintf(info->account, sizeof(info->account), "%s", s_tasks_snap_account);
            snprintf(info->list_href, sizeof(info->list_href), "%s", s_tasks_snap_href);
            snprintf(info->list_name, sizeof(info->list_name), "%s",
                     s_tasks_snap_name[0] ? s_tasks_snap_name : req_name);
        } else {
            snprintf(info->account, sizeof(info->account), "%s", req_account);
            snprintf(info->list_href, sizeof(info->list_href), "%s", req_href);
            snprintf(info->list_name, sizeof(info->list_name), "%s", req_name);
        }
    }
    xSemaphoreGive(s_mtx);
    return n;
}

bool g3k_caldav_is_task_pending(const char *uid)
{
    if (!uid || !uid[0]) return false;
    ensure_init();
    bool pend = false;
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    for (size_t i = 0; i < s_task_n; i++) {
        if (strcmp(s_tasks[i].uid, uid) == 0) {
            pend = s_tasks[i].pending;
            break;
        }
    }
    xSemaphoreGive(s_mtx);
    return pend;
}

size_t g3k_caldav_get_events(g3k_caldav_event_t *out, size_t max_cnt, int *out_year, int *out_month)
{
    ensure_init();
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    size_t n = s_event_n < max_cnt ? s_event_n : max_cnt;
    if (out && n > 0) memcpy(out, s_events, n * sizeof(g3k_caldav_event_t));
    if (out_year)  *out_year  = s_ev_year;
    if (out_month) *out_month = s_ev_month;
    xSemaphoreGive(s_mtx);
    return n;
}
