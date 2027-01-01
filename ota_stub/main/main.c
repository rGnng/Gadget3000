#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

#include "bsp/esp-bsp.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_app_desc.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "hal/wdt_hal.h"
#include "mbedtls/sha256.h"
#include "mdns.h"
#include "nvs.h"
#include "nvs_flash.h"

#include "ota_ui.h"

#define TAG "ota_stub"
#define NVS_NS_WIFI "g3k_wifi"

static SemaphoreHandle_t s_mtx        = NULL;
static ota_ui_info_t     s_ui         = {0};
static esp_netif_t      *s_sta_netif  = NULL;
static volatile bool     s_flashing   = false;
static volatile bool     s_wifi_conn  = false;
static bool              s_mdns_ok    = false;
static char              s_ssid[64]   = {0};
static char              s_pass[64]   = {0};

static void ui_refresh_locked(void)
{
    ota_ui_info_t snap = s_ui;
    xSemaphoreGive(s_mtx);
    ota_ui_draw(&snap);
    xSemaphoreTake(s_mtx, portMAX_DELAY);
}

static void ui_set(ota_ui_state_t st, const char *msg)
{
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    s_ui.state = st;
    if (msg) snprintf(s_ui.status_msg, sizeof(s_ui.status_msg), "%s", msg);
    ui_refresh_locked();
    xSemaphoreGive(s_mtx);
}

static const esp_partition_t *find_ota0(void)
{
    return esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_0, NULL);
}

static bool probe_ota0_info(char *out, size_t sz)
{
    const esp_partition_t *p = find_ota0();
    if (!p) {
        snprintf(out, sz, "Partition ota_0 missing");
        return false;
    }
    esp_app_desc_t desc = {0};
    if (esp_ota_get_partition_description(p, &desc) == ESP_OK && desc.project_name[0]) {
        snprintf(out, sz, "%.16s %.16s (%.11s %.8s)", desc.project_name, desc.version, desc.date, desc.time);
        return true;
    }
    snprintf(out, sz, "No valid firmware in ota_0");
    return false;
}

static void load_nvs_wifi(void)
{
    nvs_handle_t h;
    snprintf(s_ui.hostname, sizeof(s_ui.hostname), "GADGET3000");
    if (nvs_open(NVS_NS_WIFI, NVS_READONLY, &h) == ESP_OK) {
        size_t sl = sizeof(s_ssid), pl = sizeof(s_pass), hl = sizeof(s_ui.hostname);
        if (nvs_get_str(h, "ssid", s_ssid, &sl) != ESP_OK) s_ssid[0] = '\0';
        if (nvs_get_str(h, "pass", s_pass, &pl) != ESP_OK) s_pass[0] = '\0';
        if (nvs_get_str(h, "host", s_ui.hostname, &hl) != ESP_OK || !s_ui.hostname[0]) {
            snprintf(s_ui.hostname, sizeof(s_ui.hostname), "GADGET3000");
        }
        nvs_close(h);
    }
    snprintf(s_ui.ssid, sizeof(s_ui.ssid), "%s", s_ssid);
}

static void save_nvs_wifi(const char *ssid, const char *pass)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS_WIFI, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_str(h, "ssid", ssid);
        nvs_set_str(h, "pass", pass ? pass : "");
        nvs_set_u8(h, "en", 1);
        nvs_commit(h);
        nvs_close(h);
    }
}

static void start_mdns_once(void)
{
    if (s_mdns_ok) return;
    if (mdns_init() != ESP_OK) return;
    s_mdns_ok = true;
    char host_l[32];
    snprintf(host_l, sizeof(host_l), "%s", s_ui.hostname[0] ? s_ui.hostname : "gadget3000");
    for (size_t i = 0; host_l[i]; i++) {
        host_l[i] = (char)tolower((unsigned char)host_l[i]);
    }
    mdns_hostname_set(host_l);
    mdns_instance_name_set("Gadget3000 Wi-Fi OTA");
    mdns_service_add("Gadget3000 OTA", "_http", "_tcp", 80, NULL, 0);
    ESP_LOGI(TAG, "mDNS ready: http://%s.local/", host_l);
}

static esp_err_t boot_into_ota0(void)
{
    const esp_partition_t *p = find_ota0();
    if (!p) return ESP_ERR_NOT_FOUND;
    esp_app_desc_t desc = {0};
    if (esp_ota_get_partition_description(p, &desc) != ESP_OK) {
        return ESP_ERR_OTA_VALIDATE_FAILED;
    }
    esp_err_t err = esp_ota_set_boot_partition(p);
    if (err != ESP_OK) return err;
    ESP_LOGI(TAG, "Boot partition set to ota_0 (%s %s); restarting...", desc.project_name, desc.version);
    return ESP_OK;
}

static void clean_system_restart(void)
{
    /* Quiesce ESP-Hosted SDIO before reset and trigger a full HP digital core reset
     * via LP_WDT so ESP32-P4 never leaves its AHB-to-AXI bus bridge wedged across reboot. */
    esp_wifi_stop();
    fflush(stdout);
    vTaskDelay(pdMS_TO_TICKS(50));

    wdt_hal_context_t rwdt = RWDT_HAL_CONTEXT_DEFAULT();
    wdt_hal_init(&rwdt, WDT_RWDT, 0, false);
    wdt_hal_write_protect_disable(&rwdt);
    wdt_hal_config_stage(&rwdt, WDT_STAGE0, 3000, WDT_STAGE_ACTION_RESET_SYSTEM);
    wdt_hal_config_stage(&rwdt, WDT_STAGE1, 9000, WDT_STAGE_ACTION_RESET_RTC);
    wdt_hal_set_flashboot_en(&rwdt, true);
    wdt_hal_enable(&rwdt);
    wdt_hal_write_protect_enable(&rwdt);

    while (1) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

static void delayed_restart_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(500));
    clean_system_restart();
}

/* ==================== HTTP OTA SERVER ==================== */
static const char k_index_html[] =
    "<!doctype html><html><head><meta charset=utf-8>"
    "<meta name=viewport content='width=device-width,initial-scale=1'>"
    "<title>Gadget3000 Recovery</title>"
    "<style>"
    "body{font-family:system-ui,monospace;background:#0d0f12;color:#e6edf3;max-width:480px;margin:40px auto;padding:0 16px}"
    ".c{background:#161b22;border:1px solid #30363d;padding:20px}"
    "h2{margin:0 0 10px;font-size:18px}p{color:#8b949e;font-size:13px;margin:6px 0}"
    "input[type=file]{width:100%;margin:14px 0;color:#e6edf3}"
    "button{background:#238636;color:#fff;border:0;padding:10px 18px;font-size:14px;cursor:pointer;margin-right:8px}"
    "button.s{background:#30363d}button:disabled{opacity:.5;cursor:default}"
    ".bar{height:16px;background:#21262d;border:1px solid #30363d;margin:14px 0}"
    ".fill{height:100%;width:0;background:#58a6ff;transition:width .15s}"
    "#st{font-size:13px;color:#e6edf3}"
    "</style></head><body>"
    "<div class=c><h2 id=hd>Recovery</h2>"
    "<p id=info></p>"
    "<input type=file id=f accept='.bin'>"
    "<div><button id=up onclick='upload()'>Flash</button>"
    "<button class=s onclick='bootApp()'>Boot</button></div>"
    "<div class=bar><div class=fill id=fill></div></div>"
    "<div id=st>Ready</div>"
    "</div>"
    "<script>"
    "const $=id=>document.getElementById(id);"
    "fetch('/status').then(r=>r.json()).then(j=>{"
    "  $('hd').textContent=j.hostname+' Recovery';"
    "  $('info').textContent=j.ip+'  |  '+j.ota0_info;"
    "}).catch(()=>{});"
    "function upload(){"
    "  const f=$('f').files[0]; if(!f){$('st').textContent='Choose .bin first';return;}"
    "  $('up').disabled=true; $('st').textContent='Uploading...';"
    "  const x=new XMLHttpRequest(); x.open('POST','/ota');"
    "  x.upload.onprogress=e=>{if(e.lengthComputable){const p=Math.round(e.loaded*100/e.total);"
    "    $('fill').style.width=p+'%'; $('st').textContent=p+'% ('+(e.loaded/1048576).toFixed(2)+'/'+(e.total/1048576).toFixed(2)+' MB)';}};"
    "  x.onload=()=>{if(x.status==200){$('fill').style.width='100%';$('fill').style.background='#3fb950';"
    "    $('st').textContent='Done, rebooting...';}else{$('up').disabled=false;$('st').textContent='Failed: '+x.responseText;}};"
    "  x.onerror=()=>{$('up').disabled=false;$('st').textContent='Network error';};"
    "  x.send(f);"
    "}"
    "function bootApp(){fetch('/boot',{method:'POST'}).then(r=>r.text()).then(t=>{$('st').textContent=t;});}"
    "</script></body></html>";

static esp_err_t handle_index(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_send(req, k_index_html, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t handle_status(httpd_req_t *req)
{
    const esp_partition_t *p = find_ota0();
    uint32_t max_sz = p ? (uint32_t)p->size : 0;
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    ota_ui_info_t snap = s_ui;
    xSemaphoreGive(s_mtx);

    char resp[320];
    snprintf(resp, sizeof(resp),
             "{\"mode\":\"ota_stub\",\"hostname\":\"%s\",\"ip\":\"%s\",\"flashing\":%s,"
             "\"written\":%lu,\"total\":%lu,\"ota0_max\":%lu,\"ota0_info\":\"%s\"}",
             snap.hostname, snap.ip, s_flashing ? "true" : "false",
             (unsigned long)snap.written_bytes, (unsigned long)snap.total_bytes,
             (unsigned long)max_sz, snap.ota0_info);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t handle_boot(httpd_req_t *req)
{
    if (s_flashing) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "OTA in progress");
        return ESP_OK;
    }
    esp_err_t err = boot_into_ota0();
    if (err != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "No valid Gadget3000 image in ota_0");
        return ESP_OK;
    }
    ui_set(OTA_UI_DONE, "Booting Gadget3000...");
    httpd_resp_sendstr(req, "Rebooting into Gadget3000...");
    xTaskCreate(delayed_restart_task, "ota_rst", 2048, NULL, 5, NULL);
    return ESP_OK;
}

static esp_err_t handle_ota_post(httpd_req_t *req)
{
    if (s_flashing) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Another OTA upload is in progress");
        return ESP_OK;
    }

    const esp_partition_t *ota_part = find_ota0();
    if (!ota_part) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "ota_0 partition not found");
        return ESP_FAIL;
    }

    size_t content_len = req->content_len;
    if (content_len < 64) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Image too small or empty");
        return ESP_OK;
    }
    if (content_len > ota_part->size) {
        char msg[96];
        snprintf(msg, sizeof(msg), "Firmware too large (%u > %u bytes)",
                 (unsigned)content_len, (unsigned)ota_part->size);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, msg);
        return ESP_OK;
    }

    /* Stage entire firmware image into 32MB PSRAM first so ota_0 Flash is NEVER touched
     * unless download completes and SHA-256 verifies cleanly in RAM. */
    uint8_t *img = heap_caps_malloc(content_len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!img) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of PSRAM for OTA buffer");
        return ESP_FAIL;
    }

    s_flashing = true;
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    s_ui.state         = OTA_UI_FLASHING;
    s_ui.written_bytes = 0;
    s_ui.total_bytes   = (uint32_t)content_len;
    s_ui.speed_kbps    = 0;
    snprintf(s_ui.status_msg, sizeof(s_ui.status_msg), "Downloading to RAM");
    ui_refresh_locked();
    xSemaphoreGive(s_mtx);

    /* ---- Stage 1: Receive complete image into PSRAM (zero Flash writes) ---- */
    const size_t rx_chunk = 65536;
    size_t remaining = content_len;
    size_t received  = 0;
    int64_t t_rx_start = esp_timer_get_time();
    int64_t t_last_ui  = t_rx_start;
    bool first_chunk = true;
    bool ok = true;
    char err_msg[96] = {0};

    while (remaining > 0) {
        size_t to_read = remaining > rx_chunk ? rx_chunk : remaining;
        int r = httpd_req_recv(req, (char *)(img + received), to_read);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) {
            continue;
        }
        if (r <= 0) {
            snprintf(err_msg, sizeof(err_msg), "Receive interrupted at %u/%u bytes",
                     (unsigned)received, (unsigned)content_len);
            ok = false;
            break;
        }

        if (first_chunk) {
            first_chunk = false;
            if (img[0] != 0xE9) {
                snprintf(err_msg, sizeof(err_msg), "Invalid ESP image header (0x%02X != 0xE9)", img[0]);
                ok = false;
                break;
            }
        }

        received  += (size_t)r;
        remaining -= (size_t)r;

        int64_t now = esp_timer_get_time();
        if ((now - t_last_ui) >= 350000 || remaining == 0) {
            t_last_ui = now;
            int64_t dt_ms = (now - t_rx_start) / 1000;
            uint32_t kbps = (dt_ms > 0) ? (uint32_t)((received * 1000ULL) / ((uint64_t)dt_ms * 1024ULL)) : 0;
            xSemaphoreTake(s_mtx, portMAX_DELAY);
            s_ui.written_bytes = (uint32_t)received;
            s_ui.speed_kbps    = kbps;
            ota_ui_info_t snap = s_ui;
            xSemaphoreGive(s_mtx);
            ota_ui_draw_progress(&snap);
            ESP_LOGI(TAG, "RX %u / %u (%lu KB/s)", (unsigned)received, (unsigned)content_len, (unsigned long)kbps);
        }
    }

    if (!ok) {
        free(img);
        s_flashing = false;
        ESP_LOGE(TAG, "%s (ota_0 untouched)", err_msg);
        ui_set(OTA_UI_ERROR, err_msg);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, err_msg);
        return ESP_FAIL;
    }

    /* ---- Stage 2: Verify appended SHA-256 in PSRAM BEFORE erasing Flash ---- */
    if (img[23] == 1 && content_len > 32) {
        ui_set(OTA_UI_FLASHING, "Verifying SHA-256 in RAM");
        uint8_t digest[32];
        mbedtls_sha256(img, content_len - 32, digest, 0);
        if (memcmp(digest, img + content_len - 32, 32) != 0) {
            free(img);
            s_flashing = false;
            snprintf(err_msg, sizeof(err_msg), "RAM SHA-256 mismatch (ota_0 untouched)");
            ESP_LOGE(TAG, "%s", err_msg);
            ui_set(OTA_UI_ERROR, err_msg);
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, err_msg);
            return ESP_FAIL;
        }
        ESP_LOGI(TAG, "RAM SHA-256 verified OK (%u bytes)", (unsigned)content_len);
    }

    /* ---- Stage 3: Erase & flash ota_0 from verified PSRAM buffer ---- */
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    s_ui.written_bytes = 0;
    s_ui.speed_kbps    = 0;
    snprintf(s_ui.status_msg, sizeof(s_ui.status_msg), "Erasing flash");
    ota_ui_info_t snap_er = s_ui;
    xSemaphoreGive(s_mtx);
    ota_ui_draw_progress(&snap_er);

    esp_ota_handle_t ota_h = 0;
    esp_err_t err = esp_ota_begin(ota_part, content_len, &ota_h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_begin failed: %s", esp_err_to_name(err));
        free(img);
        s_flashing = false;
        ui_set(OTA_UI_ERROR, "esp_ota_begin failed");
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, esp_err_to_name(err));
        return ESP_FAIL;
    }

    xSemaphoreTake(s_mtx, portMAX_DELAY);
    snprintf(s_ui.status_msg, sizeof(s_ui.status_msg), "Flashing ota_0");
    xSemaphoreGive(s_mtx);

    const size_t wr_chunk = 65536;
    size_t flashed = 0;
    int64_t t_wr_start = esp_timer_get_time();
    t_last_ui = t_wr_start;

    while (flashed < content_len) {
        size_t n = content_len - flashed;
        if (n > wr_chunk) n = wr_chunk;
        err = esp_ota_write(ota_h, img + flashed, n);
        if (err != ESP_OK) {
            snprintf(err_msg, sizeof(err_msg), "Flash write failed: %s", esp_err_to_name(err));
            ok = false;
            break;
        }
        flashed += n;

        int64_t now = esp_timer_get_time();
        if ((now - t_last_ui) >= 250000 || flashed == content_len) {
            t_last_ui = now;
            int64_t dt_ms = (now - t_wr_start) / 1000;
            uint32_t kbps = (dt_ms > 0) ? (uint32_t)((flashed * 1000ULL) / ((uint64_t)dt_ms * 1024ULL)) : 0;
            xSemaphoreTake(s_mtx, portMAX_DELAY);
            s_ui.written_bytes = (uint32_t)flashed;
            s_ui.speed_kbps    = kbps;
            ota_ui_info_t snap = s_ui;
            xSemaphoreGive(s_mtx);
            ota_ui_draw_progress(&snap);
        }
    }

    free(img);

    if (!ok) {
        esp_ota_abort(ota_h);
        s_flashing = false;
        ESP_LOGE(TAG, "%s", err_msg);
        ui_set(OTA_UI_ERROR, err_msg);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, err_msg);
        return ESP_FAIL;
    }

    ui_set(OTA_UI_FLASHING, "Verifying flash");
    err = esp_ota_end(ota_h);
    if (err != ESP_OK) {
        snprintf(err_msg, sizeof(err_msg), "Image validation failed: %s", esp_err_to_name(err));
        s_flashing = false;
        ESP_LOGE(TAG, "%s", err_msg);
        ui_set(OTA_UI_ERROR, err_msg);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, err_msg);
        return ESP_FAIL;
    }

    err = esp_ota_set_boot_partition(ota_part);
    if (err != ESP_OK) {
        snprintf(err_msg, sizeof(err_msg), "Set boot partition failed: %s", esp_err_to_name(err));
        s_flashing = false;
        ESP_LOGE(TAG, "%s", err_msg);
        ui_set(OTA_UI_ERROR, err_msg);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, err_msg);
        return ESP_FAIL;
    }

    int64_t total_ms = (esp_timer_get_time() - t_rx_start) / 1000;
    uint32_t avg_kbps = (total_ms > 0) ? (uint32_t)((received * 1000ULL) / ((uint64_t)total_ms * 1024ULL)) : 0;
    ESP_LOGI(TAG, "OTA complete: %u bytes in %lld ms (%lu KB/s). Rebooting into Gadget3000...",
             (unsigned)received, (long long)total_ms, (unsigned long)avg_kbps);

    xSemaphoreTake(s_mtx, portMAX_DELAY);
    probe_ota0_info(s_ui.ota0_info, sizeof(s_ui.ota0_info));
    s_ui.state         = OTA_UI_DONE;
    s_ui.written_bytes = (uint32_t)received;
    s_ui.speed_kbps    = avg_kbps;
    snprintf(s_ui.status_msg, sizeof(s_ui.status_msg), "Update verified! Rebooting into Gadget3000...");
    ui_refresh_locked();
    xSemaphoreGive(s_mtx);

    char resp[160];
    snprintf(resp, sizeof(resp),
             "{\"ok\":true,\"bytes\":%u,\"ms\":%lld,\"kbps\":%lu,\"rebooting\":true}\n",
             (unsigned)received, (long long)total_ms, (unsigned long)avg_kbps);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);

    xTaskCreate(delayed_restart_task, "ota_rst", 2048, NULL, 5, NULL);
    return ESP_OK;
}

static void start_http_server(void)
{
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port      = 80;
    cfg.stack_size       = 8192;
    cfg.recv_wait_timeout = 30;
    cfg.send_wait_timeout = 15;
    cfg.lru_purge_enable  = true;

    httpd_handle_t srv = NULL;
    if (httpd_start(&srv, &cfg) != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start failed");
        return;
    }

    const httpd_uri_t uris[] = {
        { .uri = "/",       .method = HTTP_GET,  .handler = handle_index },
        { .uri = "/status", .method = HTTP_GET,  .handler = handle_status },
        { .uri = "/ota",    .method = HTTP_POST, .handler = handle_ota_post },
        { .uri = "/boot",   .method = HTTP_POST, .handler = handle_boot },
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        httpd_register_uri_handler(srv, &uris[i]);
    }
    ESP_LOGI(TAG, "HTTP OTA server started on port 80");
}

/* ==================== WI-FI (ESP32-C6 OVER SDIO) ==================== */
static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base == WIFI_EVENT) {
        if (id == WIFI_EVENT_STA_START) {
            if (s_ssid[0]) esp_wifi_connect();
        } else if (id == WIFI_EVENT_STA_DISCONNECTED) {
            s_wifi_conn = false;
            xSemaphoreTake(s_mtx, portMAX_DELAY);
            s_ui.ip[0] = '\0';
            s_ui.rssi  = 0;
            if (!s_flashing) {
                s_ui.state = OTA_UI_CONNECTING;
                snprintf(s_ui.status_msg, sizeof(s_ui.status_msg), "Wi-Fi disconnected, retrying...");
                ui_refresh_locked();
            }
            xSemaphoreGive(s_mtx);
            if (s_ssid[0]) {
                vTaskDelay(pdMS_TO_TICKS(2000));
                esp_wifi_connect();
            }
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *ev = (ip_event_got_ip_t *)data;
        s_wifi_conn = true;
        char ipbuf[24];
        snprintf(ipbuf, sizeof(ipbuf), IPSTR, IP2STR(&ev->ip_info.ip));
        ESP_LOGI(TAG, "Got IP: %s (POST firmware to http://%s/ota)", ipbuf, ipbuf);

        start_mdns_once();

        wifi_ap_record_t ap = {0};
        int8_t rssi = 0;
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
            rssi = ap.rssi;
        }

        xSemaphoreTake(s_mtx, portMAX_DELAY);
        snprintf(s_ui.ip, sizeof(s_ui.ip), "%s", ipbuf);
        s_ui.rssi = rssi;
        if (!s_flashing) {
            s_ui.state = OTA_UI_READY;
            snprintf(s_ui.status_msg, sizeof(s_ui.status_msg), "Ready");
            ui_refresh_locked();
        }
        xSemaphoreGive(s_mtx);
    }
}

static void wifi_apply_sta(const char *ssid, const char *pass)
{
    wifi_config_t wc = {0};
    size_t sl = strlen(ssid);
    if (sl > sizeof(wc.sta.ssid)) sl = sizeof(wc.sta.ssid);
    memcpy(wc.sta.ssid, ssid, sl);
    if (pass) {
        size_t pl = strlen(pass);
        if (pl > sizeof(wc.sta.password)) pl = sizeof(wc.sta.password);
        memcpy(wc.sta.password, pass, pl);
    }
    wc.sta.threshold.authmode = (pass && pass[0]) ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    esp_wifi_set_config(WIFI_IF_STA, &wc);
}

static void init_wifi(void)
{
    bsp_feature_enable(BSP_FEATURE_WIFI, true);
    vTaskDelay(pdMS_TO_TICKS(100));

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    s_sta_netif = esp_netif_create_default_wifi_sta();
    if (s_sta_netif && s_ui.hostname[0]) {
        esp_netif_set_hostname(s_sta_netif, s_ui.hostname);
    }

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));

    if (s_ssid[0]) {
        wifi_apply_sta(s_ssid, s_pass);
    }
    ESP_ERROR_CHECK(esp_wifi_start());
    esp_wifi_set_ps(WIFI_PS_NONE);
}

/* ==================== TAB5 KEYBOARD (ESC TO QUIT) ==================== */
#define TAB5_KBD_I2C_SDA   0
#define TAB5_KBD_I2C_SCL   1
#define TAB5_KBD_INT_GPIO  50
#define TAB5_KBD_ADDR      0x6D
#define KBD_REG_INT_CFG    0x00
#define KBD_REG_INT_STA    0x01
#define KBD_REG_EVENT_NUM  0x02
#define KBD_REG_BRIGHTNESS 0x03
#define KBD_REG_MODE       0x10
#define KBD_REG_HID_EVENT  0x30
#define KBD_REG_RGB1_B     0x60

static esp_err_t kbd_wr(i2c_master_dev_handle_t dev, uint8_t reg, const uint8_t *data, size_t len)
{
    uint8_t buf[10];
    if (len + 1 > sizeof(buf)) return ESP_ERR_INVALID_ARG;
    buf[0] = reg;
    memcpy(&buf[1], data, len);
    return i2c_master_transmit(dev, buf, len + 1, 50);
}

static esp_err_t kbd_wr1(i2c_master_dev_handle_t dev, uint8_t reg, uint8_t val)
{
    return kbd_wr(dev, reg, &val, 1);
}

static esp_err_t kbd_rd(i2c_master_dev_handle_t dev, uint8_t reg, uint8_t *out, size_t len)
{
    return i2c_master_transmit_receive(dev, &reg, 1, out, len, 50);
}

static void kbd_task(void *arg)
{
    (void)arg;
    gpio_config_t io_cfg = {
        .pin_bit_mask = (1ULL << TAB5_KBD_INT_GPIO),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&io_cfg);

    i2c_port_num_t ext_port = (BSP_I2C_NUM == I2C_NUM_0) ? I2C_NUM_1 : I2C_NUM_0;
    i2c_master_bus_config_t bus_cfg = {
        .i2c_port = ext_port,
        .sda_io_num = TAB5_KBD_I2C_SDA,
        .scl_io_num = TAB5_KBD_I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    i2c_master_bus_handle_t bus = NULL;
    if (i2c_new_master_bus(&bus_cfg, &bus) != ESP_OK) {
        ESP_LOGW(TAG, "Ext1 I2C init failed; Tab5 keyboard disabled");
        vTaskDelete(NULL);
        return;
    }

    i2c_master_dev_handle_t dev = NULL;
    bool attached = false;
    int probe_div = 0;

    while (1) {
        if (!attached) {
            if (i2c_master_probe(bus, TAB5_KBD_ADDR, 30) == ESP_OK) {
                if (!dev) {
                    i2c_device_config_t dcfg = {
                        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
                        .device_address  = TAB5_KBD_ADDR,
                        .scl_speed_hz    = 100000,
                    };
                    if (i2c_master_bus_add_device(bus, &dcfg, &dev) != ESP_OK) {
                        vTaskDelay(pdMS_TO_TICKS(500));
                        continue;
                    }
                }
                vTaskDelay(pdMS_TO_TICKS(150));
                const uint8_t modes[2] = { 0x01, 0x01 };
                const uint8_t zeros[7] = { 0 };
                bool ok = (kbd_wr1(dev, KBD_REG_BRIGHTNESS, 0) == ESP_OK);
                vTaskDelay(pdMS_TO_TICKS(5));
                ok = ok && (kbd_wr(dev, KBD_REG_MODE, modes, 2) == ESP_OK);
                vTaskDelay(pdMS_TO_TICKS(5));
                ok = ok && (kbd_wr(dev, KBD_REG_RGB1_B, zeros, 7) == ESP_OK);
                ok = ok && (kbd_wr1(dev, KBD_REG_INT_CFG, 0x02) == ESP_OK);
                if (ok) {
                    kbd_wr1(dev, KBD_REG_EVENT_NUM, 0);
                    kbd_wr1(dev, KBD_REG_INT_STA, 0);
                    attached = true;
                    probe_div = 0;
                    ESP_LOGI(TAG, "Tab5 Keyboard ready (press ESC to quit)");
                }
            }
            if (!attached) {
                vTaskDelay(pdMS_TO_TICKS(400));
                continue;
            }
        }

        bool int_low = (gpio_get_level(TAB5_KBD_INT_GPIO) == 0);
        if (int_low || (++probe_div >= 20)) {
            probe_div = 0;
            uint8_t count = 0;
            if (kbd_rd(dev, KBD_REG_EVENT_NUM, &count, 1) != ESP_OK) {
                attached = false;
                vTaskDelay(pdMS_TO_TICKS(250));
                continue;
            }
            if (count > 32) count = 32;
            while (count > 0) {
                uint8_t ev[2] = { 0xFF, 0xFF };
                if (kbd_rd(dev, KBD_REG_HID_EVENT, ev, 2) != ESP_OK) {
                    attached = false;
                    break;
                }
                if (ev[0] == 0xFF && ev[1] == 0xFF) break;
                if (ev[1] == 0x29 && !s_flashing) { /* HID ESC */
                    ESP_LOGI(TAG, "ESC pressed -> booting ota_0");
                    if (boot_into_ota0() == ESP_OK) {
                        ui_set(OTA_UI_DONE, "Booting Gadget3000...");
                        vTaskDelay(pdMS_TO_TICKS(250));
                        clean_system_restart();
                    } else {
                        ui_set(OTA_UI_ERROR, "No valid firmware in ota_0");
                    }
                }
                count--;
            }
            if (int_low) kbd_wr1(dev, KBD_REG_INT_STA, 0);
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

/* ==================== USB-CDC RECOVERY CLI ==================== */
static void cli_task(void *arg)
{
    (void)arg;
    char line[192];
    size_t pos = 0;

    while (1) {
        int c = fgetc(stdin);
        if (c == EOF) {
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        if (c == '\r') continue;
        if (c != '\n') {
            if (pos + 1 < sizeof(line)) line[pos++] = (char)c;
            continue;
        }
        line[pos] = '\0';
        pos = 0;

        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) continue;

        if (strcasecmp(p, "status") == 0 || strcasecmp(p, "ping") == 0) {
            xSemaphoreTake(s_mtx, portMAX_DELAY);
            printf("@RECOVERY host=%s ssid=%s ip=%s flashing=%d rx=%lu/%lu ota0=\"%s\"\n",
                   s_ui.hostname, s_ssid, s_ui.ip, (int)s_flashing,
                   (unsigned long)s_ui.written_bytes, (unsigned long)s_ui.total_bytes, s_ui.ota0_info);
            xSemaphoreGive(s_mtx);
        } else if (strcasecmp(p, "boot") == 0) {
            if (boot_into_ota0() == ESP_OK) {
                printf("@OK booting ota_0\n");
                fflush(stdout);
                vTaskDelay(pdMS_TO_TICKS(100));
                clean_system_restart();
            } else {
                printf("@ERR no valid firmware in ota_0\n");
            }
        } else if (strcasecmp(p, "reboot") == 0) {
            printf("@OK rebooting\n");
            fflush(stdout);
            vTaskDelay(pdMS_TO_TICKS(100));
            clean_system_restart();
        } else if (strncasecmp(p, "wifi ", 5) == 0) {
            char *a = p + 5;
            while (*a == ' ') a++;
            char *sp = strchr(a, ' ');
            char ns[64] = {0}, np[64] = {0};
            if (sp) {
                size_t l = (size_t)(sp - a);
                if (l >= sizeof(ns)) l = sizeof(ns) - 1;
                memcpy(ns, a, l);
                sp++;
                while (*sp == ' ') sp++;
                snprintf(np, sizeof(np), "%s", sp);
            } else {
                snprintf(ns, sizeof(ns), "%s", a);
            }
            if (ns[0]) {
                snprintf(s_ssid, sizeof(s_ssid), "%s", ns);
                snprintf(s_pass, sizeof(s_pass), "%s", np);
                save_nvs_wifi(s_ssid, s_pass);
                xSemaphoreTake(s_mtx, portMAX_DELAY);
                snprintf(s_ui.ssid, sizeof(s_ui.ssid), "%s", s_ssid);
                s_ui.state = OTA_UI_CONNECTING;
                snprintf(s_ui.status_msg, sizeof(s_ui.status_msg), "Connecting to %s...", s_ssid);
                ui_refresh_locked();
                xSemaphoreGive(s_mtx);
                esp_wifi_disconnect();
                wifi_apply_sta(s_ssid, s_pass);
                esp_wifi_connect();
                printf("@OK wifi=%s\n", s_ssid);
            }
        } else {
            printf("@HELP status | wifi <ssid> [pass] | boot | reboot\n");
        }
        fflush(stdout);
    }
}

void app_main(void)
{
    s_mtx = xSemaphoreCreateMutex();
    ESP_LOGI(TAG, "=== Gadget3000 Wi-Fi OTA Stub starting ===");

    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    load_nvs_wifi();
    const esp_partition_t *ota0_p = find_ota0();
    s_ui.ota0_max_bytes = ota0_p ? (uint32_t)ota0_p->size : 0;
    probe_ota0_info(s_ui.ota0_info, sizeof(s_ui.ota0_info));
    s_ui.state = OTA_UI_CONNECTING;
    snprintf(s_ui.status_msg, sizeof(s_ui.status_msg),
             s_ssid[0] ? "Connecting to Wi-Fi..." : "No saved Wi-Fi (USB CLI: wifi <ssid> <pass>)");

    ESP_ERROR_CHECK(bsp_i2c_init());
    ota_ui_init();
    ota_ui_draw(&s_ui);

    init_wifi();
    start_http_server();
    xTaskCreate(cli_task, "ota_cli", 4096, NULL, 3, NULL);
    xTaskCreate(kbd_task, "ota_kbd", 4096, NULL, 4, NULL);
}
