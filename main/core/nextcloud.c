#include "core/nextcloud.h"
#include "core/sys_state.h"
#include "app_config.h"

#include <stdio.h>
#include <string.h>
#include <dirent.h>
#include <sys/stat.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_log.h"

static const char *TAG = "g3k_nc";
static volatile bool s_busy = false;

static void build_dav_url(char *out, size_t out_sz, const g3k_nextcloud_state_t *nc, const char *subpath)
{
    /* Nextcloud WebDAV root: <url>/remote.php/dav/files/<user><remote_dir>/<subpath> */
    char base[128];
    strncpy(base, nc->url, sizeof(base) - 1);
    base[sizeof(base) - 1] = '\0';
    size_t blen = strlen(base);
    while (blen > 0 && base[blen - 1] == '/') {
        base[--blen] = '\0';
    }

    const char *rdir = nc->remote_dir[0] ? nc->remote_dir : "/Gadget3000";
    if (subpath && subpath[0]) {
        snprintf(out, out_sz, "%s/remote.php/dav/files/%s%s/%s",
                 base, nc->username, rdir, subpath);
    } else {
        snprintf(out, out_sz, "%s/remote.php/dav/files/%s%s/",
                 base, nc->username, rdir);
    }
}

static esp_err_t nc_http_request(const char *url, const char *user, const char *pass,
                                 esp_http_client_method_t method,
                                 const uint8_t *body, size_t body_len,
                                 int *out_status)
{
    esp_http_client_config_t cfg = {
        .url = url,
        .username = user,
        .password = pass,
        .auth_type = HTTP_AUTH_TYPE_BASIC,
        .timeout_ms = 12000,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .buffer_size = 2048,
        .buffer_size_tx = 2048,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) return ESP_ERR_NO_MEM;

    esp_http_client_set_method(client, method);
    if (method == HTTP_METHOD_PROPFIND) {
        esp_http_client_set_header(client, "Depth", "0");
    }

    esp_err_t err = esp_http_client_open(client, (int)body_len);
    if (err == ESP_OK) {
        if (body && body_len > 0) {
            int written = esp_http_client_write(client, (const char *)body, (int)body_len);
            if (written < 0) err = ESP_FAIL;
        }
        if (err == ESP_OK) {
            esp_http_client_fetch_headers(client);
            int status = esp_http_client_get_status_code(client);
            if (out_status) *out_status = status;
            /* Drain response cleanly */
            char tmp[256];
            while (esp_http_client_read(client, tmp, sizeof(tmp)) > 0) {}
        }
    }
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    return err;
}

static esp_err_t nc_upload_single_file(const g3k_nextcloud_state_t *nc, const char *local_path)
{
    const char *fname = strrchr(local_path, '/');
    fname = fname ? (fname + 1) : local_path;

    FILE *f = fopen(local_path, "rb");
    if (!f) return ESP_ERR_NOT_FOUND;

    fseek(f, 0, SEEK_END);
    long fsize = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (fsize < 0 || fsize > 2 * 1024 * 1024) {
        fclose(f);
        return ESP_ERR_INVALID_SIZE;
    }

    uint8_t *buf = (uint8_t *)malloc((size_t)fsize + 1);
    if (!buf) {
        fclose(f);
        return ESP_ERR_NO_MEM;
    }
    size_t rd = fread(buf, 1, (size_t)fsize, f);
    fclose(f);

    char url[320];
    build_dav_url(url, sizeof(url), nc, fname);

    int status = 0;
    esp_err_t err = nc_http_request(url, nc->username, nc->password,
                                    HTTP_METHOD_PUT, buf, rd, &status);
    free(buf);

    if (err == ESP_OK && (status == 200 || status == 201 || status == 204)) {
        ESP_LOGI(TAG, "Uploaded %s -> HTTP %d", fname, status);
        return ESP_OK;
    }
    ESP_LOGW(TAG, "Upload failed for %s: err=%d http=%d", fname, err, status);
    return ESP_FAIL;
}

static void nc_set_status(g3k_nc_status_t st, const char *msg)
{
    g3k_state_lock();
    g3k_state_t *s = g3k_state_get();
    s->nextcloud.status = st;
    snprintf(s->nextcloud.last_sync_msg, sizeof(s->nextcloud.last_sync_msg), "%s", msg);
    g3k_state_unlock();
}

typedef struct {
    int mode; /* 0 = test, 1 = sync notes, 2 = upload single file */
    char path[256];
} nc_job_t;

static void nc_worker_task(void *arg)
{
    nc_job_t *job = (nc_job_t *)arg;

    g3k_state_lock();
    g3k_nextcloud_state_t nc = g3k_state_get()->nextcloud;
    bool wifi_ok = g3k_state_get()->wifi.connected;
    bool sd_ok   = g3k_state_get()->sdcard.mounted;
    g3k_state_unlock();

    if (nc.url[0] == '\0' || nc.username[0] == '\0') {
        nc_set_status(G3K_NC_UNCONFIGURED, "Configure URL & credentials");
        goto done;
    }
    if (!wifi_ok) {
        nc_set_status(G3K_NC_ERROR, "No Wi-Fi connection");
        goto done;
    }

    nc_set_status(G3K_NC_SYNCING, "Connecting...");

    char url[320];
    build_dav_url(url, sizeof(url), &nc, NULL);
    int status = 0;
    esp_err_t err = nc_http_request(url, nc.username, nc.password, HTTP_METHOD_PROPFIND, NULL, 0, &status);

    if (err == ESP_OK && status == 404) {
        /* Try MKCOL to create remote_dir */
        nc_http_request(url, nc.username, nc.password, HTTP_METHOD_MKCOL, NULL, 0, &status);
        err = nc_http_request(url, nc.username, nc.password, HTTP_METHOD_PROPFIND, NULL, 0, &status);
    }

    if (err != ESP_OK || (status < 200 || status >= 300)) {
        char msg[64];
        snprintf(msg, sizeof(msg), "Auth/Net error (HTTP %d)", status);
        nc_set_status(G3K_NC_ERROR, msg);
        goto done;
    }

    if (job->mode == 0) {
        nc_set_status(G3K_NC_SYNCED, "WebDAV connected");
    } else if (job->mode == 2) {
        nc_set_status(G3K_NC_SYNCING, "Uploading file...");
        if (nc_upload_single_file(&nc, job->path) == ESP_OK) {
            nc_set_status(G3K_NC_SYNCED, "File uploaded");
        } else {
            nc_set_status(G3K_NC_ERROR, "Upload failed");
        }
    } else if (job->mode == 1) {
        if (!sd_ok) {
            nc_set_status(G3K_NC_ERROR, "SD card not mounted");
            goto done;
        }
        DIR *dir = opendir(G3K_DIR_NOTES);
        if (!dir) {
            nc_set_status(G3K_NC_SYNCED, "No local notes to sync");
            goto done;
        }
        int uploaded = 0, failed = 0;
        struct dirent *ent;
        while ((ent = readdir(dir)) != NULL) {
            if (ent->d_name[0] == '.') continue;
            char full[300];
            snprintf(full, sizeof(full), "%s/%s", G3K_DIR_NOTES, ent->d_name);
            struct stat st;
            if (stat(full, &st) == 0 && S_ISREG(st.st_mode)) {
                if (nc_upload_single_file(&nc, full) == ESP_OK) uploaded++;
                else failed++;
            }
        }
        closedir(dir);
        char msg[64];
        if (failed == 0) {
            snprintf(msg, sizeof(msg), "Synced %d file(s)", uploaded);
            nc_set_status(G3K_NC_SYNCED, msg);
        } else {
            snprintf(msg, sizeof(msg), "Synced %d, %d failed", uploaded, failed);
            nc_set_status(G3K_NC_ERROR, msg);
        }
    }

done:
    free(job);
    s_busy = false;
    vTaskDelete(NULL);
}

static esp_err_t spawn_job(int mode, const char *path)
{
    if (s_busy) return ESP_ERR_INVALID_STATE;
    nc_job_t *job = (nc_job_t *)calloc(1, sizeof(nc_job_t));
    if (!job) return ESP_ERR_NO_MEM;
    job->mode = mode;
    if (path) strncpy(job->path, path, sizeof(job->path) - 1);
    s_busy = true;
    if (xTaskCreate(nc_worker_task, "g3k_nc", 8192, job, 4, NULL) != pdTRUE) {
        free(job);
        s_busy = false;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t g3k_nextcloud_init(void)
{
    return ESP_OK;
}

esp_err_t g3k_nextcloud_test_async(void)
{
    return spawn_job(0, NULL);
}

esp_err_t g3k_nextcloud_sync_async(void)
{
    return spawn_job(1, NULL);
}

esp_err_t g3k_nextcloud_upload_file_async(const char *local_path)
{
    return spawn_job(2, local_path);
}
