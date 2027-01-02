#include "apps/app_weather.h"
#include "core/sys_state.h"
#include "core/fonts.h"
#include "core/theme.h"
#include "ui/ui_shell.h"
#include "ui/ui_weather_icons.h"
#include "hal/hal_sdcard.h"
#include "hal/hal_audio.h"
#include "hal/hal_input.h"
#include "hal/hal_power.h"
#include "app_config.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "cJSON.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_timer.h"
#include "esp_log.h"

static const char *TAG = "app_weather";

#define WEATHER_CACHE_PATH G3K_DIR_ROOT "/.weather_cache.json"
#define BAR_TRACK_W        216
#define WEATHER_REFRESH_US (15LL * 60LL * 1000000LL) /* 15 min auto-refresh while app is open */

typedef struct {
    bool  valid;
    bool  is_night;
    char  city[48];
    float lat;
    float lon;
    float temp_c;
    float feels_c;
    int   humidity;
    float wind_kmh;
    float pressure_hpa;
    int   wmo_code;
    char  updated[24];
    struct {
        char  hour[8];
        int   hour_num;
        float temp_c;
        int   wmo_code;
        int   pop;
    } hourly[8];
    int hourly_n;
    struct {
        char  date[12];
        int   wmo_code;
        float tmin;
        float tmax;
        int   pop;
    } daily[7];
    int daily_n;
} weather_data_t;

static SemaphoreHandle_t s_mtx = NULL;
static weather_data_t    s_w;
static volatile bool     s_busy = false;
static volatile uint32_t s_gen  = 1;
static int64_t           s_last_fetch_us = 0;
static char              s_status[64] = "";

/* Fixed pre-allocated UI slots (zero touch scroll, zero lv_button, zero dynamic realloc) */
static lv_obj_t   *s_root        = NULL;
static lv_obj_t   *s_lbl_city    = NULL;
static lv_obj_t   *s_lbl_status  = NULL;
static lv_obj_t   *s_lbl_temp    = NULL;
static lv_obj_t   *s_lbl_cond    = NULL;
static lv_obj_t   *s_lbl_sub     = NULL;
static lv_obj_t   *s_hero_icon   = NULL;
static lv_obj_t   *s_stat_val[4];
static lv_obj_t   *s_hr_time[8];
static lv_obj_t   *s_hr_icon[8];
static lv_obj_t   *s_hr_temp[8];
static lv_obj_t   *s_hr_pop[8];
static lv_obj_t   *s_day_date[7];
static lv_obj_t   *s_day_icon[7];
static lv_obj_t   *s_day_bar[7];
static lv_obj_t   *s_day_temps[7];
static lv_obj_t   *s_day_pop[7];

static lv_timer_t *s_poll_tmr    = NULL;
static uint32_t    s_last_gen    = 0;

/* City search modal */
static lv_obj_t   *s_modal_scrim = NULL;
static lv_obj_t   *s_modal_ta    = NULL;

static const char *wmo_desc(int code)
{
    switch (code) {
    case 0: return "Clear Sky";
    case 1: return "Mainly Clear";
    case 2: return "Partly Cloudy";
    case 3: return "Overcast";
    case 45: case 48: return "Fog";
    case 51: case 53: case 55: return "Drizzle";
    case 56: case 57: return "Freezing Drizzle";
    case 61: case 63: case 65: return "Rain";
    case 66: case 67: return "Freezing Rain";
    case 71: case 73: case 75: case 77: return "Snow";
    case 80: case 81: case 82: return "Rain Showers";
    case 85: case 86: return "Snow Showers";
    case 95: return "Thunderstorm";
    case 96: case 99: return "Thunderstorm";
    default: return "--";
    }
}

/* Format YYYY-MM-DD -> "Today" / "Mon 12-28" */
static void fmt_day_label(const char *ymd, int idx, char *out, size_t sz)
{
    if (idx == 0) { snprintf(out, sz, "Today"); return; }
    if (!ymd || strlen(ymd) < 10) { snprintf(out, sz, "%s", ymd ? ymd : "--"); return; }
    int y = atoi(ymd), m = atoi(ymd + 5), d = atoi(ymd + 8);
    static const int t[12] = { 0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4 };
    static const char *const wd[7] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
    int yy = (m < 3) ? (y - 1) : y;
    int w = (m >= 1 && m <= 12) ? ((yy + yy / 4 - yy / 100 + yy / 400 + t[m - 1] + d) % 7) : 0;
    snprintf(out, sz, "%s %02d-%02d", wd[w], m % 100, d % 100);
}

typedef struct {
    char  *buf;
    size_t len;
    size_t cap;
} w_resp_t;

static esp_err_t w_http_evt(esp_http_client_event_t *evt)
{
    w_resp_t *rb = (w_resp_t *)evt->user_data;
    if (evt->event_id == HTTP_EVENT_ON_DATA && rb && evt->data && evt->data_len > 0) {
        if (rb->len + (size_t)evt->data_len + 1 > rb->cap) {
            size_t ncap = rb->cap ? rb->cap * 2 : 8192;
            while (ncap < rb->len + (size_t)evt->data_len + 1) ncap *= 2;
            if (ncap > 64 * 1024) ncap = 64 * 1024;
            if (ncap > rb->cap) {
                char *nb = heap_caps_realloc(rb->buf, ncap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                if (!nb) nb = realloc(rb->buf, ncap);
                if (!nb) return ESP_OK;
                rb->buf = nb;
                rb->cap = ncap;
            }
        }
        size_t avail = (rb->cap > rb->len + 1) ? (rb->cap - rb->len - 1) : 0;
        size_t take = (size_t)evt->data_len < avail ? (size_t)evt->data_len : avail;
        if (take > 0) {
            memcpy(rb->buf + rb->len, evt->data, take);
            rb->len += take;
            rb->buf[rb->len] = '\0';
        }
    }
    return ESP_OK;
}

static char *http_get_json(const char *url)
{
    w_resp_t rb = {0};
    esp_http_client_config_t cfg = {
        .url               = url,
        .method            = HTTP_METHOD_GET,
        .timeout_ms        = 12000,
        .buffer_size       = 4096,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .event_handler     = w_http_evt,
        .user_data         = &rb,
    };
    esp_http_client_handle_t cli = esp_http_client_init(&cfg);
    if (!cli) return NULL;
    esp_err_t err = esp_http_client_perform(cli);
    int st = (err == ESP_OK) ? esp_http_client_get_status_code(cli) : -1;
    esp_http_client_cleanup(cli);
    if (st != 200 || !rb.buf) {
        ESP_LOGW(TAG, "GET %s -> HTTP %d", url, st);
        free(rb.buf);
        return NULL;
    }
    return rb.buf;
}

static void url_encode_q(const char *src, char *dst, size_t sz)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t w = 0;
    for (const unsigned char *p = (const unsigned char *)src; *p && w + 4 < sz; p++) {
        unsigned char c = *p;
        if (isalnum(c) || c == '-' || c == '_' || c == '.') dst[w++] = (char)c;
        else if (c == ' ') dst[w++] = '+';
        else { dst[w++] = '%'; dst[w++] = hex[c >> 4]; dst[w++] = hex[c & 15]; }
    }
    dst[w] = '\0';
}

static bool parse_open_meteo(const char *json, const char *city, float lat, float lon,
                             bool verify_coords, weather_data_t *out)
{
    cJSON *root = cJSON_Parse(json);
    if (!cJSON_IsObject(root)) { if (root) cJSON_Delete(root); return false; }

    if (verify_coords) {
        const cJSON *jlat = cJSON_GetObjectItemCaseSensitive(root, "latitude");
        const cJSON *jlon = cJSON_GetObjectItemCaseSensitive(root, "longitude");
        if (!cJSON_IsNumber(jlat) || !cJSON_IsNumber(jlon) ||
            fabsf((float)jlat->valuedouble - lat) > 0.35f ||
            fabsf((float)jlon->valuedouble - lon) > 0.35f) {
            cJSON_Delete(root);
            return false;
        }
    }

    memset(out, 0, sizeof(*out));
    snprintf(out->city, sizeof(out->city), "%s", city);
    out->lat = lat;
    out->lon = lon;

    const cJSON *cur = cJSON_GetObjectItemCaseSensitive(root, "current");
    if (cJSON_IsObject(cur)) {
        const cJSON *v;
        if (cJSON_IsNumber((v = cJSON_GetObjectItemCaseSensitive(cur, "temperature_2m"))))       out->temp_c = (float)v->valuedouble;
        if (cJSON_IsNumber((v = cJSON_GetObjectItemCaseSensitive(cur, "apparent_temperature")))) out->feels_c = (float)v->valuedouble;
        if (cJSON_IsNumber((v = cJSON_GetObjectItemCaseSensitive(cur, "relative_humidity_2m")))) out->humidity = v->valueint;
        if (cJSON_IsNumber((v = cJSON_GetObjectItemCaseSensitive(cur, "wind_speed_10m"))))       out->wind_kmh = (float)v->valuedouble;
        if (cJSON_IsNumber((v = cJSON_GetObjectItemCaseSensitive(cur, "pressure_msl"))))         out->pressure_hpa = (float)v->valuedouble;
        if (cJSON_IsNumber((v = cJSON_GetObjectItemCaseSensitive(cur, "weather_code"))))         out->wmo_code = v->valueint;
        out->valid = true;
    }

    time_t now = time(NULL);
    struct tm tm_now = {0};
    localtime_r(&now, &tm_now);
    snprintf(out->updated, sizeof(out->updated), "%02d:%02d", tm_now.tm_hour, tm_now.tm_min);

    /* Prefer Open-Meteo's current.time (city's local time via timezone=auto) over device clock */
    char cur_hour_prefix[32] = "";
    int cur_hr = tm_now.tm_hour;
    const cJSON *ct = cJSON_IsObject(cur) ? cJSON_GetObjectItemCaseSensitive(cur, "time") : NULL;
    if (cJSON_IsString(ct) && strlen(ct->valuestring) >= 13) {
        snprintf(cur_hour_prefix, sizeof(cur_hour_prefix), "%.13s", ct->valuestring);
        cur_hr = atoi(ct->valuestring + 11);
    } else {
        snprintf(cur_hour_prefix, sizeof(cur_hour_prefix), "%04u-%02u-%02uT%02u",
                 (unsigned)((tm_now.tm_year + 1900) % 10000), (unsigned)((tm_now.tm_mon + 1) % 100),
                 (unsigned)(tm_now.tm_mday % 100), (unsigned)(tm_now.tm_hour % 100));
    }
    out->is_night = (cur_hr < 6 || cur_hr >= 19);

    const cJSON *hr = cJSON_GetObjectItemCaseSensitive(root, "hourly");
    if (cJSON_IsObject(hr)) {
        const cJSON *ht = cJSON_GetObjectItemCaseSensitive(hr, "time");
        const cJSON *hp = cJSON_GetObjectItemCaseSensitive(hr, "temperature_2m");
        const cJSON *hc = cJSON_GetObjectItemCaseSensitive(hr, "weather_code");
        const cJSON *hrp = cJSON_GetObjectItemCaseSensitive(hr, "precipitation_probability");
        int n = cJSON_IsArray(ht) ? cJSON_GetArraySize(ht) : 0;
        int start = 0;
        for (int i = 0; i < n; i++) {
            const cJSON *ts = cJSON_GetArrayItem(ht, i);
            if (cJSON_IsString(ts) && strncmp(ts->valuestring, cur_hour_prefix, 13) >= 0) {
                start = i;
                break;
            }
        }
        out->hourly_n = 0;
        for (int i = start; i < n && out->hourly_n < 8; i += 3) {
            const cJSON *ts = cJSON_GetArrayItem(ht, i);
            const cJSON *tv = cJSON_GetArrayItem(hp, i);
            const cJSON *cv = cJSON_GetArrayItem(hc, i);
            const cJSON *pv = cJSON_GetArrayItem(hrp, i);
            if (!cJSON_IsString(ts) || strlen(ts->valuestring) < 16) continue;
            int idx = out->hourly_n++;
            int hnum = atoi(ts->valuestring + 11);
            if (hnum < 0 || hnum > 23) hnum = 0;
            out->hourly[idx].hour_num = hnum;
            snprintf(out->hourly[idx].hour, sizeof(out->hourly[0].hour), "%02dh", hnum);
            out->hourly[idx].temp_c   = cJSON_IsNumber(tv) ? (float)tv->valuedouble : 0;
            out->hourly[idx].wmo_code = cJSON_IsNumber(cv) ? cv->valueint : 0;
            out->hourly[idx].pop      = cJSON_IsNumber(pv) ? pv->valueint : 0;
        }
    }

    const cJSON *dy = cJSON_GetObjectItemCaseSensitive(root, "daily");
    if (cJSON_IsObject(dy)) {
        const cJSON *dt  = cJSON_GetObjectItemCaseSensitive(dy, "time");
        const cJSON *dc  = cJSON_GetObjectItemCaseSensitive(dy, "weather_code");
        const cJSON *dhi = cJSON_GetObjectItemCaseSensitive(dy, "temperature_2m_max");
        const cJSON *dlo = cJSON_GetObjectItemCaseSensitive(dy, "temperature_2m_min");
        const cJSON *dp  = cJSON_GetObjectItemCaseSensitive(dy, "precipitation_probability_max");
        int n = cJSON_IsArray(dt) ? cJSON_GetArraySize(dt) : 0;
        if (n > 7) n = 7;
        out->daily_n = 0;
        for (int i = 0; i < n; i++) {
            const cJSON *ts = cJSON_GetArrayItem(dt, i);
            const cJSON *cv = cJSON_GetArrayItem(dc, i);
            const cJSON *hi = cJSON_GetArrayItem(dhi, i);
            const cJSON *lo = cJSON_GetArrayItem(dlo, i);
            const cJSON *pv = cJSON_GetArrayItem(dp, i);
            if (!cJSON_IsString(ts)) continue;
            int idx = out->daily_n++;
            snprintf(out->daily[idx].date, sizeof(out->daily[0].date), "%.10s", ts->valuestring);
            out->daily[idx].wmo_code = cJSON_IsNumber(cv) ? cv->valueint : 0;
            out->daily[idx].tmax     = cJSON_IsNumber(hi) ? (float)hi->valuedouble : 0;
            out->daily[idx].tmin     = cJSON_IsNumber(lo) ? (float)lo->valuedouble : 0;
            out->daily[idx].pop      = cJSON_IsNumber(pv) ? pv->valueint : 0;
        }
    }

    cJSON_Delete(root);
    return out->valid;
}

static void save_weather_cache(const char *raw_json)
{
    if (!raw_json) return;
    hal_sdcard_write_file_atomic(WEATHER_CACHE_PATH, raw_json, strlen(raw_json));
}

static void load_weather_cache(void)
{
    if (!hal_sdcard_is_mounted()) return;
    FILE *fp = fopen(WEATHER_CACHE_PATH, "rb");
    if (!fp) return;
    fseek(fp, 0, SEEK_END);
    long sz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (sz > 0 && sz < 64 * 1024) {
        char *buf = malloc((size_t)sz + 1);
        if (buf) {
            size_t rd = fread(buf, 1, (size_t)sz, fp);
            buf[rd] = '\0';
            char city[48]; float lat, lon;
            g3k_state_lock();
            snprintf(city, sizeof(city), "%s", g3k_state_get()->settings.weather_city);
            lat = g3k_state_get()->settings.weather_lat;
            lon = g3k_state_get()->settings.weather_lon;
            g3k_state_unlock();
            weather_data_t tmp;
            if (parse_open_meteo(buf, city, lat, lon, true, &tmp)) {
                xSemaphoreTake(s_mtx, portMAX_DELAY);
                s_w = tmp;
                snprintf(s_status, sizeof(s_status), "Cached");
                s_gen++;
                xSemaphoreGive(s_mtx);
            } else {
                xSemaphoreTake(s_mtx, portMAX_DELAY);
                if (s_w.valid && strcmp(s_w.city, city) != 0) {
                    memset(&s_w, 0, sizeof(s_w));
                    snprintf(s_w.city, sizeof(s_w.city), "%s", city);
                    s_w.valid = false;
                    s_gen++;
                }
                xSemaphoreGive(s_mtx);
            }
            free(buf);
        }
    }
    fclose(fp);
}

typedef struct {
    char query_city[64];
} weather_job_t;

static void weather_worker(void *pv)
{
    weather_job_t *job = (weather_job_t *)pv;
    bool wifi_ok = false;
    char city[48];
    float lat, lon;

    g3k_state_lock();
    wifi_ok = g3k_state_is_online(g3k_state_get());
    snprintf(city, sizeof(city), "%s", g3k_state_get()->settings.weather_city);
    lat = g3k_state_get()->settings.weather_lat;
    lon = g3k_state_get()->settings.weather_lon;
    g3k_state_unlock();

    if (!wifi_ok) {
        xSemaphoreTake(s_mtx, portMAX_DELAY);
        snprintf(s_status, sizeof(s_status), "Offline");
        s_gen++;
        xSemaphoreGive(s_mtx);
        goto done;
    }

    if (job->query_city[0]) {
        xSemaphoreTake(s_mtx, portMAX_DELAY);
        snprintf(s_status, sizeof(s_status), "Searching...");
        s_gen++;
        xSemaphoreGive(s_mtx);

        char enc[160], gurl[320];
        url_encode_q(job->query_city, enc, sizeof(enc));
        snprintf(gurl, sizeof(gurl),
                 "https://geocoding-api.open-meteo.com/v1/search?name=%s&count=1&language=en&format=json",
                 enc);
        char *gj = http_get_json(gurl);
        bool geo_ok = false;
        if (gj) {
            cJSON *gr = cJSON_Parse(gj);
            free(gj);
            const cJSON *res = cJSON_GetObjectItemCaseSensitive(gr, "results");
            if (cJSON_IsArray(res) && cJSON_GetArraySize(res) > 0) {
                const cJSON *r0 = cJSON_GetArrayItem(res, 0);
                const cJSON *jn = cJSON_GetObjectItemCaseSensitive(r0, "name");
                const cJSON *jc = cJSON_GetObjectItemCaseSensitive(r0, "country_code");
                const cJSON *la = cJSON_GetObjectItemCaseSensitive(r0, "latitude");
                const cJSON *lo = cJSON_GetObjectItemCaseSensitive(r0, "longitude");
                if (cJSON_IsString(jn) && cJSON_IsNumber(la) && cJSON_IsNumber(lo)) {
                    if (cJSON_IsString(jc) && jc->valuestring[0]) {
                        snprintf(city, sizeof(city), "%.36s, %.4s", jn->valuestring, jc->valuestring);
                    } else {
                        snprintf(city, sizeof(city), "%.44s", jn->valuestring);
                    }
                    lat = (float)la->valuedouble;
                    lon = (float)lo->valuedouble;
                    g3k_state_lock();
                    snprintf(g3k_state_get()->settings.weather_city, sizeof(g3k_state_get()->settings.weather_city), "%s", city);
                    g3k_state_get()->settings.weather_lat = lat;
                    g3k_state_get()->settings.weather_lon = lon;
                    g3k_state_unlock();
                    g3k_state_save_settings();

                    /* Invalidate previous city's forecast and disk cache before fetching the new city */
                    if (hal_sdcard_is_mounted()) unlink(WEATHER_CACHE_PATH);
                    xSemaphoreTake(s_mtx, portMAX_DELAY);
                    memset(&s_w, 0, sizeof(s_w));
                    snprintf(s_w.city, sizeof(s_w.city), "%s", city);
                    s_w.lat = lat;
                    s_w.lon = lon;
                    s_w.valid = false;
                    snprintf(s_status, sizeof(s_status), "Updating...");
                    s_gen++;
                    xSemaphoreGive(s_mtx);
                    geo_ok = true;
                }
            }
            if (gr) cJSON_Delete(gr);
        }
        if (!geo_ok) {
            xSemaphoreTake(s_mtx, portMAX_DELAY);
            snprintf(s_status, sizeof(s_status), "City not found");
            s_gen++;
            xSemaphoreGive(s_mtx);
            goto done;
        }
    }

    xSemaphoreTake(s_mtx, portMAX_DELAY);
    if (s_w.valid && (strcmp(s_w.city, city) != 0 ||
                      fabsf(s_w.lat - lat) > 0.35f || fabsf(s_w.lon - lon) > 0.35f)) {
        memset(&s_w, 0, sizeof(s_w));
        snprintf(s_w.city, sizeof(s_w.city), "%s", city);
        s_w.valid = false;
    }
    snprintf(s_status, sizeof(s_status), "Updating...");
    s_gen++;
    xSemaphoreGive(s_mtx);

    char url[448];
    snprintf(url, sizeof(url),
             "https://api.open-meteo.com/v1/forecast?"
             "latitude=%.4f&longitude=%.4f"
             "&current=temperature_2m,relative_humidity_2m,apparent_temperature,weather_code,pressure_msl,wind_speed_10m"
             "&hourly=temperature_2m,precipitation_probability,weather_code"
             "&daily=weather_code,temperature_2m_max,temperature_2m_min,precipitation_probability_max"
             "&timezone=auto&forecast_days=7",
             lat, lon);

    char *body = http_get_json(url);
    if (body) {
        weather_data_t tmp;
        if (parse_open_meteo(body, city, lat, lon, false, &tmp)) {
            save_weather_cache(body);
            xSemaphoreTake(s_mtx, portMAX_DELAY);
            s_w = tmp;
            snprintf(s_status, sizeof(s_status), "Updated %s", tmp.updated);
            s_gen++;
            xSemaphoreGive(s_mtx);
        } else {
            xSemaphoreTake(s_mtx, portMAX_DELAY);
            snprintf(s_status, sizeof(s_status), "Update failed");
            s_gen++;
            xSemaphoreGive(s_mtx);
        }
        free(body);
    } else {
        xSemaphoreTake(s_mtx, portMAX_DELAY);
        snprintf(s_status, sizeof(s_status), "Update failed");
        s_gen++;
        xSemaphoreGive(s_mtx);
    }

done:
    free(job);
    s_busy = false;
    vTaskDeleteWithCaps(NULL);
}

static void start_weather_fetch(const char *query_city)
{
    if (s_busy) return;
    weather_job_t *j = calloc(1, sizeof(weather_job_t));
    if (!j) return;
    if (query_city && query_city[0]) snprintf(j->query_city, sizeof(j->query_city), "%s", query_city);
    s_busy = true;
    s_last_fetch_us = esp_timer_get_time();
    if (xTaskCreatePinnedToCoreWithCaps(weather_worker, "g3k_weather", 10240, j, 1, NULL, 1,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        s_busy = false;
        free(j);
    }
}

/* ==================== RENDERING (ZERO DYNAMIC ALLOC) ==================== */
static void render_weather(void)
{
    if (!s_root || !s_lbl_city) return;

    weather_data_t w;
    char st_str[64];
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    w = s_w;
    snprintf(st_str, sizeof(st_str), "%s", s_status);
    xSemaphoreGive(s_mtx);

    char cfg_city[48];
    g3k_state_lock();
    snprintf(cfg_city, sizeof(cfg_city), "%s", g3k_state_get()->settings.weather_city);
    g3k_state_unlock();

    lv_label_set_text(s_lbl_city, w.valid ? w.city : (cfg_city[0] ? cfg_city : "Weather"));
    lv_label_set_text(s_lbl_status, st_str);

    if (!w.valid) {
        lv_label_set_text(s_lbl_temp, "--.-°C");
        lv_label_set_text(s_lbl_cond, "");
        lv_label_set_text(s_lbl_sub, "");
        if (s_hero_icon) lv_obj_add_flag(s_hero_icon, LV_OBJ_FLAG_HIDDEN);
        for (int i = 0; i < 4; i++) lv_label_set_text(s_stat_val[i], "--");
        for (int i = 0; i < 8; i++) {
            lv_label_set_text(s_hr_time[i], "--");
            if (s_hr_icon[i]) lv_obj_add_flag(s_hr_icon[i], LV_OBJ_FLAG_HIDDEN);
            lv_label_set_text(s_hr_temp[i], "--");
            lv_label_set_text(s_hr_pop[i],  "");
        }
        for (int i = 0; i < 7; i++) {
            lv_label_set_text(s_day_date[i],  "--");
            if (s_day_icon[i]) lv_obj_add_flag(s_day_icon[i], LV_OBJ_FLAG_HIDDEN);
            lv_label_set_text(s_day_temps[i], "");
            lv_label_set_text(s_day_pop[i],   "");
            lv_obj_add_flag(s_day_bar[i], LV_OBJ_FLAG_HIDDEN);
        }
        return;
    }

    char buf[96];
    snprintf(buf, sizeof(buf), "%.1f°C", w.temp_c);
    lv_label_set_text(s_lbl_temp, buf);
    lv_label_set_text(s_lbl_cond, wmo_desc(w.wmo_code));
    if (s_hero_icon) {
        lv_image_set_src(s_hero_icon, g3k_wx_icon_for_wmo(w.wmo_code, w.is_night, true));
        lv_obj_remove_flag(s_hero_icon, LV_OBJ_FLAG_HIDDEN);
    }

    snprintf(buf, sizeof(buf), "Feels %.1f°C", w.feels_c);
    lv_label_set_text(s_lbl_sub, buf);

    snprintf(buf, sizeof(buf), "%d%%", w.humidity);
    lv_label_set_text(s_stat_val[0], buf);
    snprintf(buf, sizeof(buf), "%.0f km/h", w.wind_kmh);
    lv_label_set_text(s_stat_val[1], buf);
    snprintf(buf, sizeof(buf), "%.0f hPa", w.pressure_hpa);
    lv_label_set_text(s_stat_val[2], buf);
    snprintf(buf, sizeof(buf), "%d%%", w.daily_n > 0 ? w.daily[0].pop : 0);
    lv_label_set_text(s_stat_val[3], buf);

    for (int i = 0; i < 8; i++) {
        if (i < w.hourly_n) {
            bool hnight = (w.hourly[i].hour_num < 6 || w.hourly[i].hour_num >= 19);
            lv_label_set_text(s_hr_time[i], w.hourly[i].hour);
            if (s_hr_icon[i]) {
                lv_image_set_src(s_hr_icon[i], g3k_wx_icon_for_wmo(w.hourly[i].wmo_code, hnight, false));
                lv_obj_remove_flag(s_hr_icon[i], LV_OBJ_FLAG_HIDDEN);
            }
            snprintf(buf, sizeof(buf), "%.0f°", w.hourly[i].temp_c);
            lv_label_set_text(s_hr_temp[i], buf);
            snprintf(buf, sizeof(buf), "%d%%", w.hourly[i].pop);
            lv_label_set_text(s_hr_pop[i], buf);
        } else {
            lv_label_set_text(s_hr_time[i], "--");
            if (s_hr_icon[i]) lv_obj_add_flag(s_hr_icon[i], LV_OBJ_FLAG_HIDDEN);
            lv_label_set_text(s_hr_temp[i], "--");
            lv_label_set_text(s_hr_pop[i],  "");
        }
    }

    /* Compute week-wide min..max for visual temperature range bars */
    float wk_min = 999.0f, wk_max = -999.0f;
    for (int i = 0; i < w.daily_n; i++) {
        if (w.daily[i].tmin < wk_min) wk_min = w.daily[i].tmin;
        if (w.daily[i].tmax > wk_max) wk_max = w.daily[i].tmax;
    }
    float span = wk_max - wk_min;
    if (span < 1.0f) span = 1.0f;

    for (int i = 0; i < 7; i++) {
        if (i < w.daily_n) {
            char dlbl[24];
            fmt_day_label(w.daily[i].date, i, dlbl, sizeof(dlbl));
            lv_label_set_text(s_day_date[i], dlbl);
            if (s_day_icon[i]) {
                lv_image_set_src(s_day_icon[i], g3k_wx_icon_for_wmo(w.daily[i].wmo_code, false, false));
                lv_obj_remove_flag(s_day_icon[i], LV_OBJ_FLAG_HIDDEN);
            }

            int bx = (int)(((w.daily[i].tmin - wk_min) / span) * (float)BAR_TRACK_W);
            int bw = (int)(((w.daily[i].tmax - w.daily[i].tmin) / span) * (float)BAR_TRACK_W);
            if (bx < 0) bx = 0;
            if (bw < 10) bw = 10;
            if (bx > BAR_TRACK_W - 10) bx = BAR_TRACK_W - 10;
            if (bx + bw > BAR_TRACK_W) bw = BAR_TRACK_W - bx;
            lv_obj_set_pos(s_day_bar[i], bx, 0);
            lv_obj_set_width(s_day_bar[i], bw);
            lv_obj_remove_flag(s_day_bar[i], LV_OBJ_FLAG_HIDDEN);

            snprintf(buf, sizeof(buf), "%.0f° / %.0f°", w.daily[i].tmin, w.daily[i].tmax);
            lv_label_set_text(s_day_temps[i], buf);
            snprintf(buf, sizeof(buf), "%d%%", w.daily[i].pop);
            lv_label_set_text(s_day_pop[i], buf);
        } else {
            lv_label_set_text(s_day_date[i],  "--");
            if (s_day_icon[i]) lv_obj_add_flag(s_day_icon[i], LV_OBJ_FLAG_HIDDEN);
            lv_label_set_text(s_day_temps[i], "");
            lv_label_set_text(s_day_pop[i],   "");
            lv_obj_add_flag(s_day_bar[i], LV_OBJ_FLAG_HIDDEN);
        }
    }
}

/* ==================== CITY SEARCH MODAL ==================== */
static void update_hints(void)
{
    const g3k_hint_t h[] = {
        { "R",     "Refresh" },
        { "C",     "City" },
        { "Alt+Z", "Menu" },
        { "Esc",   "Home" },
    };
    ui_shell_set_hints(h, sizeof(h) / sizeof(h[0]));
}

static void close_city_modal(void)
{
    if (s_modal_scrim) {
        ui_shell_clear_custom_input(s_modal_scrim);
        lv_obj_delete(s_modal_scrim);
        s_modal_scrim = NULL;
        s_modal_ta    = NULL;
    }
    update_hints();
}

static void confirm_city_modal(void)
{
    if (!s_modal_ta) return;
    char city[64] = "";
    const char *t = lv_textarea_get_text(s_modal_ta);
    if (t) snprintf(city, sizeof(city), "%s", t);
    close_city_modal();
    if (city[0]) {
        hal_audio_play(HAL_SFX_CONFIRM);
        start_weather_fetch(city);
    }
}

static bool city_key_cb(uint32_t lv_key, uint8_t mod, uint8_t hid, void *ctx)
{
    (void)mod; (void)hid; (void)ctx;
    if (!s_modal_ta) return true;
    if (lv_key == LV_KEY_ESC)       { hal_audio_play(HAL_SFX_BACK); close_city_modal(); return true; }
    if (lv_key == LV_KEY_ENTER)     { confirm_city_modal(); return true; }
    if (lv_key == LV_KEY_BACKSPACE) { lv_textarea_delete_char(s_modal_ta); return true; }
    if (lv_key >= 0x20 && lv_key < 0x7F) { lv_textarea_add_char(s_modal_ta, lv_key); return true; }
    return true;
}

static void city_commit_cb(const char *utf8, void *ctx)
{
    (void)ctx;
    if (s_modal_ta && utf8 && utf8[0]) lv_textarea_add_text(s_modal_ta, utf8);
}

static void on_city_scrim_click(lv_event_t *e)
{
    if (lv_event_get_target(e) == s_modal_scrim) {
        hal_audio_play(HAL_SFX_BACK);
        close_city_modal();
    }
}
static void on_city_cancel_btn(lv_event_t *e) { (void)e; hal_audio_play(HAL_SFX_BACK); close_city_modal(); }
static void on_city_ok_btn(lv_event_t *e)     { (void)e; confirm_city_modal(); }

static void open_city_modal(void)
{
    if (s_modal_scrim || !s_root) return;
    ui_shell_blur_input();
    hal_audio_play(HAL_SFX_MENU);
    const g3k_fonts_t *f = g3k_fonts_get();
    lv_group_t *grp = hal_input_get_group();

    s_modal_scrim = lv_obj_create(lv_layer_top());
    lv_obj_set_size(s_modal_scrim, G3K_SCREEN_W, G3K_CONTENT_H);
    lv_obj_align(s_modal_scrim, LV_ALIGN_TOP_LEFT, 0, G3K_STATUS_BAR_H);
    lv_obj_remove_flag(s_modal_scrim, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(s_modal_scrim, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_modal_scrim, LV_OPA_60, 0);
    lv_obj_set_style_border_width(s_modal_scrim, 0, 0);
    lv_obj_set_style_radius(s_modal_scrim, 0, 0);
    lv_obj_set_style_pad_all(s_modal_scrim, 0, 0);
    lv_obj_add_event_cb(s_modal_scrim, on_city_scrim_click, LV_EVENT_CLICKED, NULL);

    lv_obj_t *dlg = lv_obj_create(s_modal_scrim);
    lv_obj_set_size(dlg, 500, LV_SIZE_CONTENT);
    lv_obj_center(dlg);
    lv_obj_remove_flag(dlg, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(dlg, G3K_COL_CTX_BG, 0);
    lv_obj_set_style_bg_opa(dlg, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(dlg, G3K_COL_CTX_BORDER, 0);
    lv_obj_set_style_border_width(dlg, 1, 0);
    lv_obj_set_style_radius(dlg, 0, 0);
    lv_obj_set_style_pad_all(dlg, 0, 0);
    lv_obj_set_flex_flow(dlg, LV_FLEX_FLOW_COLUMN);

    g3k_ui_pane_hdr(dlg, "SET CITY", "", NULL);
    lv_obj_t *body = g3k_ui_pane(dlg, G3K_COL_CTX_BG);
    lv_obj_remove_flag(body, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(body, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_pad_all(body, 18, 0);
    lv_obj_set_flex_flow(body, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(body, 14, 0);

    s_modal_ta = g3k_ui_input(body, "City name", false);
    lv_obj_set_width(s_modal_ta, LV_PCT(100));
    lv_obj_set_style_text_font(s_modal_ta, f->ui_md, 0);
    lv_obj_add_state(s_modal_ta, LV_STATE_FOCUSED);
    if (grp) lv_group_remove_obj(s_modal_ta);

    lv_obj_t *btns = lv_obj_create(body);
    lv_obj_remove_flag(btns, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(btns, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(btns, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(btns, 0, 0);
    lv_obj_set_style_pad_all(btns, 0, 0);
    lv_obj_set_flex_flow(btns, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(btns, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(btns, 10, 0);

    lv_obj_t *bc = g3k_ui_btn_outline(btns, "Cancel", on_city_cancel_btn, NULL);
    lv_obj_t *bo = g3k_ui_btn(btns, "Search", G3K_COL_FOCUS_BG, on_city_ok_btn, NULL);
    if (grp) { lv_group_remove_obj(bc); lv_group_remove_obj(bo); }

    ui_shell_set_custom_input(city_key_cb, city_commit_cb, s_modal_scrim);
    const g3k_hint_t mh[] = { { "Enter", "Search" }, { "Esc", "Cancel" } };
    ui_shell_set_hints(mh, 2);
}

static void ctx_refresh(void *ud) { (void)ud; start_weather_fetch(NULL); }
static void ctx_city(void *ud)    { (void)ud; open_city_modal(); }

static void open_weather_ctx(void)
{
    const g3k_ctx_item_t items[] = {
        { "Refresh",     "R", ctx_refresh, NULL, NULL },
        { "Change City", "C", ctx_city,    NULL, NULL },
    };
    ui_shell_open_ctx("WEATHER", items, 2);
}

static bool weather_key_cb(uint32_t lv_key, uint8_t mod, uint8_t hid, void *ctx)
{
    (void)ctx;
    if (s_modal_scrim) return true;
    if (HAL_IS_MENU_KEY(lv_key, mod, hid)) { open_weather_ctx(); return true; }
    if (lv_key == 'r' || lv_key == 'R') {
        if (!s_busy) {
            hal_audio_play(HAL_SFX_CONFIRM);
            start_weather_fetch(NULL);
        }
        return true;
    }
    if (lv_key == 'c' || lv_key == 'C') { open_city_modal(); return true; }
    return false;
}

static void weather_poll_cb(lv_timer_t *t)
{
    (void)t;
    if (s_gen != s_last_gen) {
        s_last_gen = s_gen;
        render_weather();
    }
    if (!s_busy && !s_modal_scrim && hal_power_get_state() != HAL_PWR_SLEEP) {
        int64_t now = esp_timer_get_time();
        int64_t interval = s_w.valid ? WEATHER_REFRESH_US : (60LL * 1000000LL);
        if (s_last_fetch_us == 0 || (now - s_last_fetch_us) >= interval) {
            bool wifi_ok = false;
            g3k_state_lock();
            wifi_ok = g3k_state_is_online(g3k_state_get());
            g3k_state_unlock();
            if (wifi_ok) {
                start_weather_fetch(NULL);
            }
        }
    }
}

void app_weather_create(lv_obj_t *parent)
{
    if (!s_mtx) s_mtx = xSemaphoreCreateMutex();
    const g3k_fonts_t *f = g3k_fonts_get();

    s_root = g3k_ui_pane(parent, G3K_COL_BG);
    lv_obj_set_size(s_root, LV_PCT(100), LV_PCT(100));
    lv_obj_remove_flag(s_root, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_flex_flow(s_root, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(s_root, 0, 0);

    /* ---------- Left Pane (540px): Current + 2x2 Telemetry + 8-Slot 24h Strip ---------- */
    lv_obj_t *left = g3k_ui_pane(s_root, G3K_COL_SURFACE);
    lv_obj_set_size(left, 540, LV_PCT(100));
    lv_obj_remove_flag(left, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_border_side(left, LV_BORDER_SIDE_RIGHT, 0);
    lv_obj_set_style_border_width(left, 1, 0);
    lv_obj_set_style_border_color(left, G3K_COL_BORDER, 0);
    lv_obj_set_flex_flow(left, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(left, 0, 0);

    lv_obj_t *lhdr = g3k_ui_pane(left, G3K_COL_PANEL);
    lv_obj_set_size(lhdr, LV_PCT(100), 48);
    lv_obj_remove_flag(lhdr, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_border_side(lhdr, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_width(lhdr, 1, 0);
    lv_obj_set_style_border_color(lhdr, G3K_COL_BORDER, 0);
    lv_obj_set_style_pad_hor(lhdr, 24, 0);
    lv_obj_set_flex_flow(lhdr, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(lhdr, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    s_lbl_city = lv_label_create(lhdr);
    lv_obj_set_flex_grow(s_lbl_city, 1);
    lv_label_set_long_mode(s_lbl_city, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_font(s_lbl_city, f->ui_bold_md, 0);
    lv_obj_set_style_text_color(s_lbl_city, G3K_COL_TEXT, 0);

    s_lbl_status = lv_label_create(lhdr);
    lv_obj_set_style_text_font(s_lbl_status, f->mono_sm, 0);
    lv_obj_set_style_text_color(s_lbl_status, G3K_COL_TEXT_MUTED, 0);

    /* Current temperature hero */
    lv_obj_t *hero = g3k_ui_pane(left, G3K_COL_SURFACE);
    lv_obj_set_size(hero, LV_PCT(100), 148);
    lv_obj_remove_flag(hero, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_border_side(hero, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_width(hero, 1, 0);
    lv_obj_set_style_border_color(hero, G3K_COL_BORDER, 0);
    lv_obj_set_style_pad_hor(hero, 24, 0);
    lv_obj_set_style_pad_ver(hero, 14, 0);
    lv_obj_set_flex_flow(hero, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(hero, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(hero, 14, 0);

    lv_obj_t *hinfo = lv_obj_create(hero);
    lv_obj_remove_flag(hinfo, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(hinfo, 0, LV_SIZE_CONTENT);
    lv_obj_set_flex_grow(hinfo, 1);
    lv_obj_set_style_bg_opa(hinfo, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(hinfo, 0, 0);
    lv_obj_set_style_pad_all(hinfo, 0, 0);
    lv_obj_set_flex_flow(hinfo, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(hinfo, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_row(hinfo, 6, 0);

    lv_obj_t *trow = lv_obj_create(hinfo);
    lv_obj_remove_flag(trow, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(trow, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(trow, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(trow, 0, 0);
    lv_obj_set_style_pad_all(trow, 0, 0);
    lv_obj_set_flex_flow(trow, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(trow, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_column(trow, 14, 0);

    s_lbl_temp = lv_label_create(trow);
    lv_obj_set_style_text_font(s_lbl_temp, f->ui_xl, 0);
    lv_obj_set_style_text_color(s_lbl_temp, G3K_COL_TEXT, 0);

    s_lbl_cond = lv_label_create(trow);
    lv_obj_set_flex_grow(s_lbl_cond, 1);
    lv_label_set_long_mode(s_lbl_cond, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_font(s_lbl_cond, f->ui_md, 0);
    lv_obj_set_style_text_color(s_lbl_cond, G3K_COL_TEXT_MUTED, 0);

    s_lbl_sub = lv_label_create(hinfo);
    lv_obj_set_style_text_font(s_lbl_sub, f->mono_sm, 0);
    lv_obj_set_style_text_color(s_lbl_sub, G3K_COL_TEXT_DIM, 0);

    s_hero_icon = lv_image_create(hero);
    lv_obj_set_size(s_hero_icon, 48, 48);
    lv_obj_remove_flag(s_hero_icon, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_image_recolor(s_hero_icon, G3K_COL_TEXT, 0);
    lv_obj_set_style_image_recolor_opa(s_hero_icon, LV_OPA_COVER, 0);
    lv_obj_add_flag(s_hero_icon, LV_OBJ_FLAG_HIDDEN);

    /* 2x2 Telemetry Grid */
    static const char *const k_stat_lbl[4] = { "HUMIDITY", "WIND", "PRESSURE", "RAIN" };
    for (int r = 0; r < 2; r++) {
        lv_obj_t *srow = lv_obj_create(left);
        lv_obj_remove_flag(srow, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_size(srow, LV_PCT(100), 94);
        lv_obj_set_style_bg_opa(srow, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_side(srow, LV_BORDER_SIDE_BOTTOM, 0);
        lv_obj_set_style_border_width(srow, 1, 0);
        lv_obj_set_style_border_color(srow, G3K_COL_BORDER, 0);
        lv_obj_set_style_radius(srow, 0, 0);
        lv_obj_set_style_pad_all(srow, 0, 0);
        lv_obj_set_style_pad_column(srow, 0, 0);
        lv_obj_set_flex_flow(srow, LV_FLEX_FLOW_ROW);

        for (int c = 0; c < 2; c++) {
            int idx = r * 2 + c;
            lv_obj_t *cell = lv_obj_create(srow);
            lv_obj_remove_flag(cell, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
            lv_obj_set_size(cell, LV_PCT(50), LV_PCT(100));
            lv_obj_set_style_bg_opa(cell, LV_OPA_TRANSP, 0);
            lv_obj_set_style_border_side(cell, c == 0 ? LV_BORDER_SIDE_RIGHT : LV_BORDER_SIDE_NONE, 0);
            lv_obj_set_style_border_width(cell, c == 0 ? 1 : 0, 0);
            lv_obj_set_style_border_color(cell, G3K_COL_BORDER, 0);
            lv_obj_set_style_radius(cell, 0, 0);
            lv_obj_set_style_pad_hor(cell, 24, 0);
            lv_obj_set_style_pad_ver(cell, 8, 0);
            lv_obj_set_flex_flow(cell, LV_FLEX_FLOW_COLUMN);
            lv_obj_set_flex_align(cell, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
            lv_obj_set_style_pad_row(cell, 2, 0);

            lv_obj_t *kl = lv_label_create(cell);
            lv_label_set_text(kl, k_stat_lbl[idx]);
            lv_obj_set_style_text_font(kl, f->ui_xs, 0);
            lv_obj_set_style_text_color(kl, G3K_COL_TEXT_DIM, 0);

            s_stat_val[idx] = lv_label_create(cell);
            lv_obj_set_style_text_font(s_stat_val[idx], f->ui_bold_md, 0);
            lv_obj_set_style_text_color(s_stat_val[idx], G3K_COL_TEXT, 0);
        }
    }

    /* Next 24 Hours strip (8 fixed columns, zero scroll, self-explanatory without header) */
    lv_obj_t *hgrid = g3k_ui_pane(left, G3K_COL_SURFACE);
    lv_obj_set_width(hgrid, LV_PCT(100));
    lv_obj_set_flex_grow(hgrid, 1);
    lv_obj_remove_flag(hgrid, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_flex_flow(hgrid, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(hgrid, 0, 0);

    for (int i = 0; i < 8; i++) {
        lv_obj_t *col = lv_obj_create(hgrid);
        lv_obj_remove_flag(col, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_size(col, 0, LV_PCT(100));
        lv_obj_set_flex_grow(col, 1);
        lv_obj_set_style_bg_opa(col, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_side(col, i < 7 ? LV_BORDER_SIDE_RIGHT : LV_BORDER_SIDE_NONE, 0);
        lv_obj_set_style_border_width(col, i < 7 ? 1 : 0, 0);
        lv_obj_set_style_border_color(col, G3K_COL_BORDER, 0);
        lv_obj_set_style_radius(col, 0, 0);
        lv_obj_set_style_pad_ver(col, 16, 0);
        lv_obj_set_style_pad_hor(col, 2, 0);
        lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_flex_align(col, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

        s_hr_time[i] = lv_label_create(col);
        lv_obj_set_width(s_hr_time[i], LV_PCT(100));
        lv_label_set_long_mode(s_hr_time[i], LV_LABEL_LONG_CLIP);
        lv_obj_set_style_text_align(s_hr_time[i], LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_font(s_hr_time[i], f->ui_xs, 0);
        lv_obj_set_style_text_color(s_hr_time[i], G3K_COL_TEXT_MUTED, 0);

        s_hr_icon[i] = lv_image_create(col);
        lv_obj_set_size(s_hr_icon[i], 28, 28);
        lv_obj_remove_flag(s_hr_icon[i], LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_image_recolor(s_hr_icon[i], G3K_COL_TEXT, 0);
        lv_obj_set_style_image_recolor_opa(s_hr_icon[i], LV_OPA_COVER, 0);
        lv_obj_add_flag(s_hr_icon[i], LV_OBJ_FLAG_HIDDEN);

        s_hr_temp[i] = lv_label_create(col);
        lv_obj_set_width(s_hr_temp[i], LV_PCT(100));
        lv_label_set_long_mode(s_hr_temp[i], LV_LABEL_LONG_CLIP);
        lv_obj_set_style_text_align(s_hr_temp[i], LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_font(s_hr_temp[i], f->ui_bold_sm, 0);
        lv_obj_set_style_text_color(s_hr_temp[i], G3K_COL_TEXT, 0);

        s_hr_pop[i] = lv_label_create(col);
        lv_obj_set_width(s_hr_pop[i], LV_PCT(100));
        lv_label_set_long_mode(s_hr_pop[i], LV_LABEL_LONG_CLIP);
        lv_obj_set_style_text_align(s_hr_pop[i], LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_font(s_hr_pop[i], f->ui_xs, 0);
        lv_obj_set_style_text_color(s_hr_pop[i], G3K_COL_TEXT_DIM, 0);
    }

    /* ---------- Right Pane (740px, Full 100% Height): 7 Fixed Daily Rows + Range Bars ---------- */
    lv_obj_t *right = g3k_ui_pane(s_root, G3K_COL_BG);
    lv_obj_set_flex_grow(right, 1);
    lv_obj_set_height(right, LV_PCT(100));
    lv_obj_remove_flag(right, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_flex_flow(right, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(right, 0, 0);

    lv_obj_t *rhdr = g3k_ui_pane(right, G3K_COL_PANEL);
    lv_obj_set_size(rhdr, LV_PCT(100), 48);
    lv_obj_remove_flag(rhdr, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_border_side(rhdr, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_width(rhdr, 1, 0);
    lv_obj_set_style_border_color(rhdr, G3K_COL_BORDER, 0);
    lv_obj_set_style_pad_hor(rhdr, 24, 0);
    lv_obj_set_flex_flow(rhdr, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(rhdr, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    lv_obj_t *rhl = lv_label_create(rhdr);
    lv_label_set_text(rhl, "7-DAY FORECAST");
    lv_obj_set_style_text_font(rhl, f->ui_xs, 0);
    lv_obj_set_style_text_color(rhl, G3K_COL_TEXT_MUTED, 0);

    lv_obj_t *rhcols = lv_obj_create(rhdr);
    lv_obj_remove_flag(rhcols, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(rhcols, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(rhcols, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(rhcols, 0, 0);
    lv_obj_set_style_pad_all(rhcols, 0, 0);
    lv_obj_set_flex_flow(rhcols, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(rhcols, 14, 0);

    lv_obj_t *rht = lv_label_create(rhcols);
    lv_obj_set_width(rht, 156);
    lv_label_set_long_mode(rht, LV_LABEL_LONG_CLIP);
    lv_label_set_text(rht, "LOW / HIGH");
    lv_obj_set_style_text_align(rht, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_set_style_text_font(rht, f->ui_xs, 0);
    lv_obj_set_style_text_color(rht, G3K_COL_TEXT_DIM, 0);

    lv_obj_t *rhp = lv_label_create(rhcols);
    lv_obj_set_width(rhp, 74);
    lv_label_set_long_mode(rhp, LV_LABEL_LONG_CLIP);
    lv_label_set_text(rhp, "RAIN");
    lv_obj_set_style_text_align(rhp, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_set_style_text_font(rhp, f->ui_xs, 0);
    lv_obj_set_style_text_color(rhp, G3K_COL_TEXT_DIM, 0);

    for (int i = 0; i < 7; i++) {
        lv_obj_t *row = lv_obj_create(right);
        lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_width(row, LV_PCT(100));
        lv_obj_set_flex_grow(row, 1);
        lv_obj_set_style_bg_color(row, i == 0 ? G3K_COL_SURFACE_ALT : G3K_COL_BG, 0);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
        lv_obj_set_style_border_side(row, i < 6 ? LV_BORDER_SIDE_BOTTOM : LV_BORDER_SIDE_NONE, 0);
        lv_obj_set_style_border_width(row, i < 6 ? 1 : 0, 0);
        lv_obj_set_style_border_color(row, G3K_COL_BORDER, 0);
        lv_obj_set_style_radius(row, 0, 0);
        lv_obj_set_style_pad_hor(row, 24, 0);
        lv_obj_set_style_pad_ver(row, 0, 0);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(row, 14, 0);

        s_day_date[i] = lv_label_create(row);
        lv_obj_set_width(s_day_date[i], 162);
        lv_label_set_long_mode(s_day_date[i], LV_LABEL_LONG_CLIP);
        lv_obj_set_style_text_font(s_day_date[i], i == 0 ? f->ui_bold_md : f->ui_bold_sm, 0);
        lv_obj_set_style_text_color(s_day_date[i], G3K_COL_TEXT, 0);

        s_day_icon[i] = lv_image_create(row);
        lv_obj_set_size(s_day_icon[i], 28, 28);
        lv_obj_remove_flag(s_day_icon[i], LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_image_recolor(s_day_icon[i], i == 0 ? G3K_COL_TEXT : G3K_COL_TEXT_MUTED, 0);
        lv_obj_set_style_image_recolor_opa(s_day_icon[i], LV_OPA_COVER, 0);
        lv_obj_add_flag(s_day_icon[i], LV_OBJ_FLAG_HIDDEN);

        /* Temperature range track + bar */
        lv_obj_t *track = lv_obj_create(row);
        lv_obj_remove_flag(track, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_size(track, BAR_TRACK_W, 6);
        lv_obj_set_style_bg_color(track, G3K_COL_BORDER, 0);
        lv_obj_set_style_bg_opa(track, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(track, 0, 0);
        lv_obj_set_style_radius(track, 0, 0);
        lv_obj_set_style_pad_all(track, 0, 0);

        s_day_bar[i] = lv_obj_create(track);
        lv_obj_remove_flag(s_day_bar[i], LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_size(s_day_bar[i], 40, 6);
        lv_obj_set_style_bg_color(s_day_bar[i], i == 0 ? G3K_COL_TEXT : G3K_COL_TEXT_MUTED, 0);
        lv_obj_set_style_bg_opa(s_day_bar[i], LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(s_day_bar[i], 0, 0);
        lv_obj_set_style_radius(s_day_bar[i], 0, 0);

        s_day_temps[i] = lv_label_create(row);
        lv_obj_set_width(s_day_temps[i], 156);
        lv_label_set_long_mode(s_day_temps[i], LV_LABEL_LONG_CLIP);
        lv_obj_set_style_text_align(s_day_temps[i], LV_TEXT_ALIGN_RIGHT, 0);
        lv_obj_set_style_text_font(s_day_temps[i], f->mono_sm, 0);
        lv_obj_set_style_text_color(s_day_temps[i], G3K_COL_TEXT, 0);

        s_day_pop[i] = lv_label_create(row);
        lv_obj_set_width(s_day_pop[i], 74);
        lv_label_set_long_mode(s_day_pop[i], LV_LABEL_LONG_CLIP);
        lv_obj_set_style_text_align(s_day_pop[i], LV_TEXT_ALIGN_RIGHT, 0);
        lv_obj_set_style_text_font(s_day_pop[i], f->mono_sm, 0);
        lv_obj_set_style_text_color(s_day_pop[i], G3K_COL_TEXT_DIM, 0);
    }

    load_weather_cache();
    s_last_gen = s_gen;
    render_weather();
    update_hints();

    ui_shell_set_app_key_cb(weather_key_cb, NULL);
    s_poll_tmr = lv_timer_create(weather_poll_cb, 250, NULL);

    int64_t now = esp_timer_get_time();
    if (!s_w.valid || s_last_fetch_us == 0 || (now - s_last_fetch_us) >= WEATHER_REFRESH_US) {
        start_weather_fetch(NULL);
    }
}

void app_weather_destroy(void)
{
    close_city_modal();
    ui_shell_set_app_key_cb(NULL, NULL);
    if (s_poll_tmr) { lv_timer_delete(s_poll_tmr); s_poll_tmr = NULL; }
    s_root = s_lbl_city = s_lbl_status = s_lbl_temp = s_lbl_cond = s_lbl_sub = s_hero_icon = NULL;
    memset(s_stat_val,  0, sizeof(s_stat_val));
    memset(s_hr_time,   0, sizeof(s_hr_time));
    memset(s_hr_icon,   0, sizeof(s_hr_icon));
    memset(s_hr_temp,   0, sizeof(s_hr_temp));
    memset(s_hr_pop,    0, sizeof(s_hr_pop));
    memset(s_day_date,  0, sizeof(s_day_date));
    memset(s_day_icon,  0, sizeof(s_day_icon));
    memset(s_day_bar,   0, sizeof(s_day_bar));
    memset(s_day_temps, 0, sizeof(s_day_temps));
    memset(s_day_pop,   0, sizeof(s_day_pop));
}
