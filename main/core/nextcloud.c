#include "core/nextcloud.h"
#include "core/sys_state.h"
#include "hal/hal_power.h"
#include "hal/hal_tab5_kbd.h"
#include "app_config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <dirent.h>
#include <sys/stat.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_timer.h"
#include "esp_log.h"

static const char *TAG = "g3k_nc";

#define NC_URL_MAX          1024
#define NC_PATH_MAX         512
#define NC_STREAM_CHUNK     4096
#define NC_MAX_DEPTH        8
#define NC_CACHE_INIT_CAP   256
#define NC_CACHE_HARD_MAX   16384
#define NC_DIR_CACHE_MAX    64
#define NC_SYNC_STATE_FILE  G3K_DIR_ROOT "/.nc_sync.tsv"

#define NC_AUTO_POLL_MS     15000
#define NC_DEBOUNCE_US      (5ULL * 1000000ULL)
#define NC_WIFI_SETTLE_US   (6ULL * 1000000ULL)
#define NC_PERIODIC_US      (900ULL * 1000000ULL)   /* 15 min fallback (dirty writes sync immediately) */
#define NC_ERROR_BASE_US    (60ULL * 1000000ULL)    /* Exponential backoff: 1m -> 5m -> 15m -> 30m */
#define NC_ERROR_MAX_US     (1800ULL * 1000000ULL)

typedef struct {
    char      rel[256];
    uint32_t  size;
    int64_t   mtime;
    bool      seen;
} nc_cache_entry_t;

typedef struct {
    int  mode; /* 0 = test, 1 = manual full sync, 2 = upload single file, 3 = auto incremental sync */
    char path[NC_PATH_MAX];
    bool used_caps;
} nc_job_t;

static volatile bool    s_busy          = false;
static volatile bool    s_net_syncing   = false;
static volatile bool    s_dirty         = false;
static volatile int64_t s_dirty_since   = 0;
static volatile int     s_err_streak    = 0;
static TaskHandle_t     s_auto_task_hdl = NULL;
static bool             s_auto_started  = false;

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

static void build_dav_url(char *out, size_t out_sz, const g3k_nextcloud_state_t *nc,
                          const char *rel_subpath, bool trailing_slash)
{
    /* Nextcloud WebDAV root: <url>/remote.php/dav/files/<user><remote_dir>/<rel_subpath> */
    char base[160];
    snprintf(base, sizeof(base), "%s", nc->url);
    size_t blen = strlen(base);
    while (blen > 0 && base[blen - 1] == '/') base[--blen] = '\0';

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

    url_encode_path(nc->username, enc_user, 192);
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

static esp_http_client_handle_t nc_session_open(const g3k_nextcloud_state_t *nc, const char *init_url)
{
    esp_http_client_config_t cfg = {
        .url                 = init_url,
        .username            = nc->username,
        .password            = nc->password,
        .auth_type           = HTTP_AUTH_TYPE_BASIC,
        .timeout_ms          = 25000,
        .crt_bundle_attach   = esp_crt_bundle_attach,
        .buffer_size         = 2048,
        .buffer_size_tx      = 4096,
        .keep_alive_enable   = true,
        .keep_alive_idle     = 15,
        .keep_alive_interval = 5,
        .keep_alive_count    = 3,
    };
    return esp_http_client_init(&cfg);
}

static esp_err_t nc_http_simple(esp_http_client_handle_t cli, const char *url,
                                esp_http_client_method_t method, int *out_status)
{
    if (out_status) *out_status = 0;
    if (!cli) return ESP_ERR_INVALID_ARG;

    esp_err_t err = ESP_FAIL;
    for (int attempt = 0; attempt < 2; attempt++) {
        esp_http_client_set_url(cli, url);
        esp_http_client_set_method(cli, method);
        esp_http_client_delete_header(cli, "Depth");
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
        /* Stale keep-alive socket: close and reconnect once */
        esp_http_client_close(cli);
    }
    return err;
}

/* Stream a local file directly via chunked-buffer PUT reusing the session TLS socket */
static esp_err_t nc_upload_file_to_rel(esp_http_client_handle_t cli,
                                       const g3k_nextcloud_state_t *nc,
                                       const char *local_path, const char *rel_path,
                                       int *out_http)
{
    if (out_http) *out_http = 0;
    if (!cli) return ESP_ERR_INVALID_ARG;

    struct stat st;
    if (stat(local_path, &st) != 0 || !S_ISREG(st.st_mode)) {
        return ESP_ERR_NOT_FOUND;
    }

    FILE *f = fopen(local_path, "rb");
    if (!f) return ESP_ERR_NOT_FOUND;

    char *url = nc_alloc(NC_URL_MAX);
    uint8_t *chunk = nc_alloc(NC_STREAM_CHUNK);
    if (!url || !chunk) {
        free(url); free(chunk); fclose(f);
        return ESP_ERR_NO_MEM;
    }

    build_dav_url(url, NC_URL_MAX, nc, rel_path, false);

    esp_err_t err = ESP_FAIL;
    for (int attempt = 0; attempt < 2; attempt++) {
        fseek(f, 0, SEEK_SET);
        esp_http_client_set_url(cli, url);
        esp_http_client_set_method(cli, HTTP_METHOD_PUT);
        esp_http_client_delete_header(cli, "Depth");

        err = esp_http_client_open(cli, (int)st.st_size);
        if (err == ESP_OK) {
            size_t sent_total = 0;
            while (sent_total < (size_t)st.st_size) {
                size_t want = (size_t)st.st_size - sent_total;
                if (want > NC_STREAM_CHUNK) want = NC_STREAM_CHUNK;
                size_t rd = fread(chunk, 1, want, f);
                if (rd == 0) {
                    err = ESP_FAIL;
                    break;
                }
                size_t off = 0;
                while (off < rd) {
                    int wr = esp_http_client_write(cli, (const char *)(chunk + off), (int)(rd - off));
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
                        ESP_LOGI(TAG, "Uploaded %s (%u B) -> HTTP %d", rel_path, (unsigned)st.st_size, status);
                    } else {
                        ESP_LOGW(TAG, "Upload failed for %s: http=%d", rel_path, status);
                        err = ESP_FAIL;
                    }
                    break;
                }
                err = ESP_FAIL;
            }
        }
        /* Stale keep-alive socket: close and retry once */
        esp_http_client_close(cli);
    }

    fclose(f);
    free(chunk);
    free(url);
    return err;
}

/* ==================== INCREMENTAL SYNC CACHE ==================== */
typedef struct {
    esp_http_client_handle_t cli;
    nc_cache_entry_t *items;
    size_t            count;
    size_t            cap;
    char            (*dirs)[256];
    size_t            dir_count;
} nc_sync_ctx_t;

static bool cache_ensure_cap(nc_sync_ctx_t *ctx, size_t need)
{
    if (need <= ctx->cap) return true;
    if (need > NC_CACHE_HARD_MAX) return false;
    size_t ncap = ctx->cap ? ctx->cap * 2 : NC_CACHE_INIT_CAP;
    while (ncap < need) ncap *= 2;
    if (ncap > NC_CACHE_HARD_MAX) ncap = NC_CACHE_HARD_MAX;

    nc_cache_entry_t *ni = heap_caps_realloc(ctx->items, ncap * sizeof(nc_cache_entry_t),
                                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!ni) ni = realloc(ctx->items, ncap * sizeof(nc_cache_entry_t));
    if (!ni) return false;
    ctx->items = ni;
    ctx->cap   = ncap;
    return true;
}

static bool cache_load(nc_sync_ctx_t *ctx, const char *dest_url)
{
    ctx->count = 0;
    if (!dest_url || !dest_url[0]) return false;

    FILE *f = fopen(NC_SYNC_STATE_FILE, "rb");
    if (!f) return false;

    char *line = nc_alloc(NC_URL_MAX + 64);
    if (!line) {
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
        ESP_LOGI(TAG, "Sync cache destination changed or legacy format; rebuilding index");
        free(line);
        fclose(f);
        return false;
    }

    while (fgets(line, NC_URL_MAX + 64, f)) {
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\r' || line[len - 1] == '\n')) line[--len] = '\0';
        char *t1 = strchr(line, '\t');
        if (!t1) continue;
        *t1++ = '\0';
        char *t2 = strchr(t1, '\t');
        if (!t2) continue;
        *t2++ = '\0';
        if (!t2[0]) continue;
        if (!cache_ensure_cap(ctx, ctx->count + 1)) break;

        nc_cache_entry_t *e = &ctx->items[ctx->count++];
        e->size  = (uint32_t)strtoul(line, NULL, 10);
        e->mtime = (int64_t)strtoll(t1, NULL, 10);
        e->seen  = false;
        snprintf(e->rel, sizeof(e->rel), "%s", t2);
    }
    free(line);
    fclose(f);
    return true;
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
    for (size_t i = 0; i < ctx->count && !io_err; i++) {
        if (fprintf(f, "%lu\t%lld\t%s\n",
                    (unsigned long)ctx->items[i].size,
                    (long long)ctx->items[i].mtime,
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

static bool cache_is_unchanged(nc_sync_ctx_t *ctx, const char *rel, uint32_t sz, int64_t mt)
{
    for (size_t i = 0; i < ctx->count; i++) {
        if (strcmp(ctx->items[i].rel, rel) == 0) {
            ctx->items[i].seen = true;
            return (ctx->items[i].size == sz && ctx->items[i].mtime == mt);
        }
    }
    return false;
}

static void cache_mark_seen(nc_sync_ctx_t *ctx, const char *rel)
{
    for (size_t i = 0; i < ctx->count; i++) {
        if (strcmp(ctx->items[i].rel, rel) == 0) {
            ctx->items[i].seen = true;
            return;
        }
    }
}

static void cache_update(nc_sync_ctx_t *ctx, const char *rel, uint32_t sz, int64_t mt)
{
    for (size_t i = 0; i < ctx->count; i++) {
        if (strcmp(ctx->items[i].rel, rel) == 0) {
            ctx->items[i].size  = sz;
            ctx->items[i].mtime = mt;
            ctx->items[i].seen  = true;
            return;
        }
    }
    if (cache_ensure_cap(ctx, ctx->count + 1)) {
        nc_cache_entry_t *e = &ctx->items[ctx->count++];
        e->size  = sz;
        e->mtime = mt;
        e->seen  = true;
        snprintf(e->rel, sizeof(e->rel), "%s", rel);
    }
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

    /* Create ancestor segments one by one if needed */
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
            esp_err_t err = nc_http_simple(ctx->cli, url, HTTP_METHOD_MKCOL, &st);
            /* 201 Created, 405 Method Not Allowed (already exists), 200/204 OK */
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

static bool should_skip_name(const char *name)
{
    if (!name || !name[0] || name[0] == '.') return true;
    /* Never upload offline dictionaries, static fonts, ELF apps, SSH private keys, or atomic temp files */
    if (strcasecmp(name, "dict") == 0 || strcasecmp(name, "fonts") == 0 ||
        strcasecmp(name, "apps") == 0) return true;
    size_t nlen = strlen(name);
    if (nlen > 4 && (strcasecmp(name + nlen - 4, ".tmp") == 0 ||
                     strcasecmp(name + nlen - 4, ".bak") == 0 ||
                     strcasecmp(name + nlen - 4, ".ttf") == 0 ||
                     strcasecmp(name + nlen - 4, ".elf") == 0 ||
                     strcasecmp(name + nlen - 4, ".pcm") == 0)) {
        return true;
    }
    if (nlen > 8 && strcasecmp(name + nlen - 8, ".g3kdict") == 0) {
        return true;
    }
    if (strcasecmp(name, "id_ecdsa") == 0 ||
        strcasecmp(name, "id_rsa") == 0   ||
        strcasecmp(name, "id_ed25519") == 0) {
        return true;
    }
    return false;
}

static bool dir_has_local_changes(nc_sync_ctx_t *ctx,
                                  const char *local_dir, const char *rel_dir, int depth)
{
    if (depth > NC_MAX_DEPTH) return false;
    DIR *d = opendir(local_dir);
    if (!d) return false;

    char *full = nc_alloc(NC_PATH_MAX);
    char *rel  = nc_alloc(256);
    bool changed = false;

    if (full && rel) {
        struct dirent *ent;
        while ((ent = readdir(d)) != NULL && !changed) {
            if (should_skip_name(ent->d_name)) continue;
            snprintf(full, NC_PATH_MAX, "%.360s/%.127s", local_dir, ent->d_name);
            if (rel_dir && rel_dir[0]) snprintf(rel, 256, "%.120s/%.127s", rel_dir, ent->d_name);
            else                       snprintf(rel, 256, "%.250s", ent->d_name);

            struct stat st;
            if (stat(full, &st) != 0) continue;
            if (S_ISDIR(st.st_mode)) {
                if (dir_has_local_changes(ctx, full, rel, depth + 1)) changed = true;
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

static void sync_dir_recursive(const g3k_nextcloud_state_t *nc, nc_sync_ctx_t *ctx,
                               const char *local_dir, const char *rel_dir,
                               bool force, int depth,
                               int *uploaded, int *skipped, int *failed, int *last_http)
{
    if (depth > NC_MAX_DEPTH) return;
    DIR *d = opendir(local_dir);
    if (!d) return;

    char *full = nc_alloc(NC_PATH_MAX);
    char *rel  = nc_alloc(256);
    if (!full || !rel) {
        free(full); free(rel); closedir(d);
        return;
    }

    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (should_skip_name(ent->d_name)) continue;

        snprintf(full, NC_PATH_MAX, "%.360s/%.127s", local_dir, ent->d_name);
        if (rel_dir && rel_dir[0]) snprintf(rel, 256, "%.120s/%.127s", rel_dir, ent->d_name);
        else                       snprintf(rel, 256, "%.250s", ent->d_name);

        struct stat st;
        if (stat(full, &st) != 0) continue;

        if (S_ISDIR(st.st_mode)) {
            sync_dir_recursive(nc, ctx, full, rel, force, depth + 1, uploaded, skipped, failed, last_http);
        } else if (S_ISREG(st.st_mode)) {
            uint32_t fsz = (uint32_t)st.st_size;
            int64_t  fmt = (int64_t)st.st_mtime;
            cache_mark_seen(ctx, rel);
            if (!force && cache_is_unchanged(ctx, rel, fsz, fmt)) {
                (*skipped)++;
                continue;
            }
            if (rel_dir && rel_dir[0]) {
                if (!ensure_remote_dir(nc, ctx, rel_dir)) {
                    (*failed)++;
                    continue;
                }
            }
            int http = 0;
            if (nc_upload_file_to_rel(ctx->cli, nc, full, rel, &http) == ESP_OK) {
                cache_update(ctx, rel, fsz, fmt);
                (*uploaded)++;
            } else {
                if (http > 0) *last_http = http;
                (*failed)++;
            }
        }
    }

    free(rel);
    free(full);
    closedir(d);
}

static void nc_set_status(g3k_nc_status_t st, const char *msg)
{
    g3k_state_lock();
    g3k_state_t *s = g3k_state_get();
    s->nextcloud.status = st;
    snprintf(s->nextcloud.last_sync_msg, sizeof(s->nextcloud.last_sync_msg), "%s", msg);
    g3k_state_unlock();
    if (st == G3K_NC_ERROR) {
        hal_tab5_kbd_notify_sync_error();
    }
}

static void nc_worker_task(void *arg)
{
    nc_job_t *job = (nc_job_t *)arg;

    g3k_state_lock();
    g3k_nextcloud_state_t nc = g3k_state_get()->nextcloud;
    bool wifi_ok = g3k_state_get()->wifi.connected;
    bool sd_ok   = g3k_state_get()->sdcard.mounted;
    g3k_state_unlock();

    if (nc.url[0] == '\0' || nc.username[0] == '\0') {
        nc_set_status(G3K_NC_UNCONFIGURED, "Not configured");
        goto done;
    }
    if (!wifi_ok) {
        if (job->mode != 3) nc_set_status(G3K_NC_ERROR, "No Wi-Fi");
        goto done;
    }

    char *root_url = nc_alloc(NC_URL_MAX);
    if (!root_url) {
        nc_set_status(G3K_NC_ERROR, "Out of memory");
        goto done;
    }
    build_dav_url(root_url, NC_URL_MAX, &nc, NULL, true);

    /* For automatic background sync, check local changes first to avoid idle network/icon flicker */
    bool had_cache = false;
    if (job->mode == 3) {
        if (!sd_ok) {
            free(root_url);
            goto done;
        }
        nc_sync_ctx_t pre = {0};
        bool dest_matched = cache_load(&pre, root_url);
        had_cache = (dest_matched && pre.count > 0);
        bool need = dir_has_local_changes(&pre, G3K_DIR_ROOT, "", 0);
        if (!need) {
            /* All existing files were visited: prune deleted files from local index without waking network */
            size_t pruned = cache_prune_unseen(&pre);
            if (pruned > 0 || !dest_matched) {
                cache_save(&pre, root_url);
                ESP_LOGI(TAG, "Pruned %u deleted entry(s) from sync cache", (unsigned)pruned);
            }
            free(pre.items);
            free(root_url);
            if (nc.status != G3K_NC_SYNCED) nc_set_status(G3K_NC_SYNCED, "Up to date");
            s_err_streak = 0;
            goto done;
        }
        free(pre.items);
    }

    s_net_syncing = true;
    nc_set_status(G3K_NC_SYNCING, job->mode == 0 ? "Testing..." : "Syncing...");

    esp_http_client_handle_t session = nc_session_open(&nc, root_url);
    if (!session) {
        free(root_url);
        nc_set_status(G3K_NC_ERROR, "Out of memory");
        goto done;
    }

    /* Probe/create remote root on test, manual sync, or first-ever sync (skip redundant PROPFIND when cache exists) */
    if (job->mode != 3 || !had_cache) {
        int status = 0;
        esp_err_t err = nc_http_simple(session, root_url, HTTP_METHOD_PROPFIND, &status);

        if (err == ESP_OK && status == 404) {
            nc_http_simple(session, root_url, HTTP_METHOD_MKCOL, &status);
            err = nc_http_simple(session, root_url, HTTP_METHOD_PROPFIND, &status);
        }
        if (err != ESP_OK || status < 200 || status >= 300) {
            char msg[64];
            snprintf(msg, sizeof(msg), "Error (HTTP %d)", status);
            nc_set_status(G3K_NC_ERROR, msg);
            if (s_err_streak < 6) s_err_streak++;
            free(root_url);
            esp_http_client_close(session);
            esp_http_client_cleanup(session);
            goto done;
        }
    }

    if (job->mode == 0) {
        s_err_streak = 0;
        nc_set_status(G3K_NC_SYNCED, "Connected");
    } else if (job->mode == 2) {
        /* Upload single file: preserve path relative to /sdcard/Gadget3000 if inside it */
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
            .dirs = nc_alloc(256 * NC_DIR_CACHE_MAX),
        };
        if (ctx.dirs) {
            cache_load(&ctx, root_url);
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
            if (nc_upload_file_to_rel(session, &nc, job->path, rel, &http) == ESP_OK) {
                struct stat st;
                if (stat(job->path, &st) == 0) {
                    cache_update(&ctx, rel, (uint32_t)st.st_size, (int64_t)st.st_mtime);
                    cache_save(&ctx, root_url);
                }
                s_err_streak = 0;
                nc_set_status(G3K_NC_SYNCED, "Uploaded");
            } else {
                char msg[64];
                snprintf(msg, sizeof(msg), "Upload failed (%d)", http);
                nc_set_status(G3K_NC_ERROR, msg);
                if (s_err_streak < 6) s_err_streak++;
            }
        }
        free(ctx.items);
        free(ctx.dirs);
    } else if (job->mode == 1 || job->mode == 3) {
        if (!sd_ok) {
            if (job->mode == 1) nc_set_status(G3K_NC_ERROR, "No SD card");
            free(root_url);
            esp_http_client_close(session);
            esp_http_client_cleanup(session);
            goto done;
        }
        bool force = (job->mode == 1);
        nc_sync_ctx_t ctx = {
            .cli  = session,
            .dirs = nc_alloc(256 * NC_DIR_CACHE_MAX),
        };
        if (!ctx.dirs) {
            nc_set_status(G3K_NC_ERROR, "Out of memory");
            free(root_url);
            esp_http_client_close(session);
            esp_http_client_cleanup(session);
            goto done;
        }
        bool dest_matched = cache_load(&ctx, root_url);

        int uploaded = 0, skipped = 0, failed = 0, last_http = 0;
        sync_dir_recursive(&nc, &ctx, G3K_DIR_ROOT, "", force, 0,
                           &uploaded, &skipped, &failed, &last_http);

        size_t pruned = cache_prune_unseen(&ctx);
        if (uploaded > 0 || pruned > 0 || force || !dest_matched) {
            cache_save(&ctx, root_url);
        }
        free(ctx.items);
        free(ctx.dirs);

        char msg[64];
        if (failed == 0) {
            s_err_streak = 0;
            if (uploaded > 0) snprintf(msg, sizeof(msg), "Synced %d file%s", uploaded, uploaded == 1 ? "" : "s");
            else              snprintf(msg, sizeof(msg), "Up to date");
            nc_set_status(G3K_NC_SYNCED, msg);
        } else {
            if (s_err_streak < 6) s_err_streak++;
            if (last_http > 0) snprintf(msg, sizeof(msg), "Synced %d, %d failed (%d)", uploaded, failed, last_http);
            else               snprintf(msg, sizeof(msg), "Synced %d, %d failed", uploaded, failed);
            nc_set_status(G3K_NC_ERROR, msg);
        }
        ESP_LOGI(TAG, "Sync complete (%s): uploaded=%d skipped=%d pruned=%u failed=%d",
                 force ? "manual" : "auto", uploaded, skipped, (unsigned)pruned, failed);
    }

    free(root_url);
    esp_http_client_close(session);
    esp_http_client_cleanup(session);

done:
    bool caps = job->used_caps;
    free(job);
    s_net_syncing = false;
    s_busy = false;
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
    if (xTaskCreatePinnedToCoreWithCaps(nc_worker_task, "g3k_nc", 10240, job, 3, NULL, 1,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdTRUE) {
        job->used_caps = false;
        if (xTaskCreate(nc_worker_task, "g3k_nc", 10240, job, 3, NULL) != pdTRUE) {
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
        /* Event-driven sleep: wake immediately on notify_dirty, or coarse poll */
        uint32_t wait_ms = s_dirty ? 2000 : NC_AUTO_POLL_MS;
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(wait_ms));

        /* Pause background sync while screen is asleep to keep SD & Wi-Fi radio idle */
        if (hal_power_get_state() == HAL_PWR_SLEEP) {
            continue;
        }

        g3k_state_lock();
        bool auto_en = g3k_state_get()->nextcloud.auto_sync;
        bool cfg_ok  = g3k_state_get()->nextcloud.url[0] && g3k_state_get()->nextcloud.username[0];
        bool wifi_ok = g3k_state_get()->wifi.connected;
        bool sd_ok   = g3k_state_get()->sdcard.mounted;
        g3k_nc_status_t cur_st = g3k_state_get()->nextcloud.status;
        g3k_state_unlock();

        bool ready = auto_en && cfg_ok && wifi_ok && sd_ok;
        int64_t now = esp_timer_get_time();

        if (!ready) {
            was_ready = false;
            continue;
        }

        if (!was_ready) {
            was_ready    = true;
            ready_since  = now;
            s_err_streak = 0;
            if (!did_boot_sync) {
                s_dirty       = true;
                s_dirty_since = now;
            }
        }

        if (s_busy) continue;

        bool trigger = false;
        if (s_dirty && (now - s_dirty_since) >= (int64_t)NC_DEBOUNCE_US &&
            (now - ready_since) >= (int64_t)NC_WIFI_SETTLE_US) {
            trigger = true;
        } else if (did_boot_sync && hal_power_get_state() == HAL_PWR_AWAKE) {
            int64_t interval = (int64_t)NC_PERIODIC_US;
            if (cur_st == G3K_NC_ERROR) {
                /* Exponential backoff: 60s -> 300s -> 900s -> 1800s */
                static const int64_t k_backoff_s[4] = { 60, 300, 900, 1800 };
                int idx = s_err_streak > 0 ? s_err_streak - 1 : 0;
                if (idx > 3) idx = 3;
                interval = k_backoff_s[idx] * 1000000LL;
            }
            if ((now - last_sync_us) >= interval) {
                trigger = true;
            }
        }

        if (trigger) {
            s_dirty = false;
            if (spawn_job(3, NULL) == ESP_OK) {
                did_boot_sync = true;
                last_sync_us  = now;
            }
        }
    }
}

void g3k_nextcloud_notify_dirty(void)
{
    s_dirty       = true;
    s_dirty_since = esp_timer_get_time();
    s_err_streak  = 0;
    if (s_auto_task_hdl) xTaskNotifyGive(s_auto_task_hdl);
}

esp_err_t g3k_nextcloud_init(void)
{
    if (!s_auto_started) {
        s_auto_started = true;
        xTaskCreatePinnedToCoreWithCaps(nc_auto_task, "g3k_nc_auto", 4096, NULL, 2, &s_auto_task_hdl, 1,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    return ESP_OK;
}

bool g3k_nextcloud_is_busy(void)
{
    return s_net_syncing;
}

esp_err_t g3k_nextcloud_test_async(void)
{
    s_err_streak = 0;
    return spawn_job(0, NULL);
}

esp_err_t g3k_nextcloud_sync_async(void)
{
    s_dirty = false;
    s_err_streak = 0;
    return spawn_job(1, NULL);
}

esp_err_t g3k_nextcloud_upload_file_async(const char *local_path)
{
    return spawn_job(2, local_path);
}
