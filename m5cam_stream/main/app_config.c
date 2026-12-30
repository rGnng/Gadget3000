#include "app_config.h"

#include <ctype.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "esp_log.h"

#define TAG "app_cfg"
#define NVS_NS "m5cam"

static app_cfg_t s_cfg;
static SemaphoreHandle_t s_mtx = NULL;

static void ensure_mtx(void)
{
    if (!s_mtx) {
        s_mtx = xSemaphoreCreateMutex();
    }
}

void app_cfg_defaults(app_cfg_t *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    strlcpy(cfg->hostname, "m5cam", sizeof(cfg->hostname));
    cfg->wg_enable        = false;
    cfg->wg_port          = 51820;
    cfg->wg_keepalive     = 25;
    cfg->wg_default_route = false;
    strlcpy(cfg->wg_allowed, "0.0.0.0/0", sizeof(cfg->wg_allowed));

    cfg->cam_framesize    = 1;   /* VGA 640x480 */
    cfg->cam_quality      = 14;
    cfg->cam_fps_limit    = 15;
    cfg->cam_hmirror      = false;
    cfg->cam_vflip        = false;
    cfg->cam_osd          = true;
    cfg->cam_rssi         = true;
    cfg->led_enable       = true;
    cfg->tz_offset        = 8;
    strlcpy(cfg->ntp_server, "pool.ntp.org", sizeof(cfg->ntp_server));
}

static void load_str(nvs_handle_t h, const char *key, char *dst, size_t cap)
{
    size_t len = cap;
    esp_err_t err = nvs_get_str(h, key, dst, &len);
    if (err != ESP_OK) {
        /* keep default */
    } else {
        dst[cap - 1] = '\0';
    }
}

static void load_u8(nvs_handle_t h, const char *key, uint8_t *dst)
{
    uint8_t v = 0;
    if (nvs_get_u8(h, key, &v) == ESP_OK) *dst = v;
}

static void load_u16(nvs_handle_t h, const char *key, uint16_t *dst)
{
    uint16_t v = 0;
    if (nvs_get_u16(h, key, &v) == ESP_OK) *dst = v;
}

static void load_bool(nvs_handle_t h, const char *key, bool *dst)
{
    uint8_t v = 0;
    if (nvs_get_u8(h, key, &v) == ESP_OK) *dst = (v != 0);
}

static void sanitize_hostname(char *h, size_t cap)
{
    /* Strip optional trailing ".local" */
    size_t len = strlen(h);
    if (len > 6 && strcasecmp(h + len - 6, ".local") == 0) {
        h[len - 6] = '\0';
    }
    char out[32];
    size_t o = 0;
    for (size_t i = 0; h[i] && o + 1 < sizeof(out) && o + 1 < cap; i++) {
        unsigned char c = (unsigned char)h[i];
        if (isalnum(c)) out[o++] = (char)tolower(c);
        else if (c == '-' && o > 0) out[o++] = '-';
    }
    while (o > 0 && out[o - 1] == '-') o--;
    out[o] = '\0';
    if (o == 0) strlcpy(h, "m5cam", cap);
    else strlcpy(h, out, cap);
}

static void sanitize(app_cfg_t *cfg)
{
    sanitize_hostname(cfg->hostname, sizeof(cfg->hostname));
    if (cfg->wg_port == 0) cfg->wg_port = 51820;
    if (cfg->wg_allowed[0] == '\0') strlcpy(cfg->wg_allowed, "0.0.0.0/0", sizeof(cfg->wg_allowed));
    if (cfg->cam_framesize > 4) cfg->cam_framesize = 4;
    if (cfg->cam_quality < 6) cfg->cam_quality = 6;
    if (cfg->cam_quality > 50) cfg->cam_quality = 50;
    if (cfg->cam_fps_limit > 30) cfg->cam_fps_limit = 30;
    if (cfg->tz_offset < -12) cfg->tz_offset = -12;
    if (cfg->tz_offset > 14)  cfg->tz_offset = 14;
    if (cfg->ntp_server[0] == '\0') strlcpy(cfg->ntp_server, "pool.ntp.org", sizeof(cfg->ntp_server));
}

esp_err_t app_cfg_load(app_cfg_t *cfg)
{
    ensure_mtx();
    app_cfg_t tmp;
    app_cfg_defaults(&tmp);

    nvs_handle_t h = 0;
    esp_err_t err = nvs_open(NVS_NS, NVS_READONLY, &h);
    if (err == ESP_OK) {
        load_str(h, "hostname", tmp.hostname, sizeof(tmp.hostname));
        load_str(h, "wifi_ssid", tmp.wifi_ssid, sizeof(tmp.wifi_ssid));
        load_str(h, "wifi_pass", tmp.wifi_pass, sizeof(tmp.wifi_pass));
        load_bool(h, "ap_always", &tmp.ap_always);

        load_bool(h, "wg_en", &tmp.wg_enable);
        load_str(h, "wg_addr", tmp.wg_address, sizeof(tmp.wg_address));
        load_str(h, "wg_priv", tmp.wg_privkey, sizeof(tmp.wg_privkey));
        load_str(h, "wg_pub", tmp.wg_pubkey, sizeof(tmp.wg_pubkey));
        load_str(h, "wg_psk", tmp.wg_psk, sizeof(tmp.wg_psk));
        load_str(h, "wg_ep", tmp.wg_endpoint, sizeof(tmp.wg_endpoint));
        load_u16(h, "wg_port", &tmp.wg_port);
        load_str(h, "wg_allow", tmp.wg_allowed, sizeof(tmp.wg_allowed));
        load_u16(h, "wg_ka", &tmp.wg_keepalive);
        load_bool(h, "wg_def", &tmp.wg_default_route);

        load_u8(h, "cam_fs", &tmp.cam_framesize);
        load_u8(h, "cam_q", &tmp.cam_quality);
        load_u8(h, "cam_fps", &tmp.cam_fps_limit);
        load_bool(h, "cam_hm", &tmp.cam_hmirror);
        load_bool(h, "cam_vf", &tmp.cam_vflip);
        load_bool(h, "cam_osd", &tmp.cam_osd);
        load_bool(h, "cam_rssi", &tmp.cam_rssi);
        load_bool(h, "led_en", &tmp.led_enable);
        int8_t tz = tmp.tz_offset;
        if (nvs_get_i8(h, "tz_off", &tz) == ESP_OK) tmp.tz_offset = tz;
        load_str(h, "ntp_srv", tmp.ntp_server, sizeof(tmp.ntp_server));
        nvs_close(h);
    } else {
        ESP_LOGI(TAG, "No saved NVS config yet, using defaults");
    }

    sanitize(&tmp);
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    s_cfg = tmp;
    xSemaphoreGive(s_mtx);

    if (cfg) *cfg = tmp;
    return ESP_OK;
}

esp_err_t app_cfg_save(const app_cfg_t *in)
{
    if (!in) return ESP_ERR_INVALID_ARG;
    ensure_mtx();

    app_cfg_t tmp = *in;
    sanitize(&tmp);

    nvs_handle_t h = 0;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;

    nvs_set_str(h, "hostname", tmp.hostname);
    nvs_set_str(h, "wifi_ssid", tmp.wifi_ssid);
    nvs_set_str(h, "wifi_pass", tmp.wifi_pass);
    nvs_set_u8(h, "ap_always", tmp.ap_always ? 1 : 0);

    nvs_set_u8(h, "wg_en", tmp.wg_enable ? 1 : 0);
    nvs_set_str(h, "wg_addr", tmp.wg_address);
    nvs_set_str(h, "wg_priv", tmp.wg_privkey);
    nvs_set_str(h, "wg_pub", tmp.wg_pubkey);
    nvs_set_str(h, "wg_psk", tmp.wg_psk);
    nvs_set_str(h, "wg_ep", tmp.wg_endpoint);
    nvs_set_u16(h, "wg_port", tmp.wg_port);
    nvs_set_str(h, "wg_allow", tmp.wg_allowed);
    nvs_set_u16(h, "wg_ka", tmp.wg_keepalive);
    nvs_set_u8(h, "wg_def", tmp.wg_default_route ? 1 : 0);

    nvs_set_u8(h, "cam_fs", tmp.cam_framesize);
    nvs_set_u8(h, "cam_q", tmp.cam_quality);
    nvs_set_u8(h, "cam_fps", tmp.cam_fps_limit);
    nvs_set_u8(h, "cam_hm", tmp.cam_hmirror ? 1 : 0);
    nvs_set_u8(h, "cam_vf", tmp.cam_vflip ? 1 : 0);
    nvs_set_u8(h, "cam_osd", tmp.cam_osd ? 1 : 0);
    nvs_set_u8(h, "cam_rssi", tmp.cam_rssi ? 1 : 0);
    nvs_set_u8(h, "led_en", tmp.led_enable ? 1 : 0);
    nvs_set_i8(h, "tz_off", tmp.tz_offset);
    nvs_set_str(h, "ntp_srv", tmp.ntp_server);

    err = nvs_commit(h);
    nvs_close(h);

    if (err == ESP_OK) {
        xSemaphoreTake(s_mtx, portMAX_DELAY);
        s_cfg = tmp;
        xSemaphoreGive(s_mtx);
    }
    return err;
}

void app_cfg_get(app_cfg_t *out)
{
    if (!out) return;
    ensure_mtx();
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    *out = s_cfg;
    xSemaphoreGive(s_mtx);
}

void app_cfg_set(const app_cfg_t *in)
{
    if (!in) return;
    ensure_mtx();
    app_cfg_t tmp = *in;
    sanitize(&tmp);
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    s_cfg = tmp;
    xSemaphoreGive(s_mtx);
}
