#include "core/sd_config.h"
#include "core/sys_state.h"
#include "core/nextcloud.h"
#include "hal/hal_sdcard.h"
#include "app_config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <errno.h>
#include <unistd.h>
#include <sys/stat.h>
#include "cJSON.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_log.h"

static const char *TAG = "sd_config";
static SemaphoreHandle_t s_io_mtx = NULL;

static void io_lock(void)
{
    if (!s_io_mtx) s_io_mtx = xSemaphoreCreateMutex();
    if (s_io_mtx) xSemaphoreTake(s_io_mtx, portMAX_DELAY);
}

static void io_unlock(void)
{
    if (s_io_mtx) xSemaphoreGive(s_io_mtx);
}

static void copy_json_str(const cJSON *obj, const char *key, char *dst, size_t max_len)
{
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (cJSON_IsString(it) && it->valuestring) {
        snprintf(dst, max_len, "%.*s", (int)(max_len - 1), it->valuestring);
    }
}

static bool get_json_bool(const cJSON *obj, const char *key, bool def)
{
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(obj, key);
    return cJSON_IsBool(it) ? cJSON_IsTrue(it) : def;
}

static int get_json_int(const cJSON *obj, const char *key, int def)
{
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(obj, key);
    return cJSON_IsNumber(it) ? it->valueint : def;
}

static const char *codec_to_str(uint8_t c)
{
    switch (c) {
    case 1: return "mjpeg";
    case 2: return "jpeg";
    case 3: return "h264";
    default: return "auto";
    }
}

static uint8_t str_to_codec(const char *s)
{
    if (!s) return 0;
    if (strcasecmp(s, "mjpeg") == 0) return 1;
    if (strcasecmp(s, "jpeg") == 0 || strcasecmp(s, "jpg") == 0) return 2;
    if (strcasecmp(s, "h264") == 0 || strcasecmp(s, "h.264") == 0) return 3;
    return 0;
}

bool g3k_sd_config_exists(void)
{
    if (!hal_sdcard_is_mounted()) return false;
    struct stat st;
    return stat(G3K_CONFIG_PATH, &st) == 0 && S_ISREG(st.st_mode);
}

static bool sd_config_file_valid_json_obj(const char *path)
{
    FILE *fp = fopen(path, "rb");
    if (!fp) return false;
    if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return false; }
    long sz = ftell(fp);
    if (sz <= 0 || sz > 64 * 1024 || fseek(fp, 0, SEEK_SET) != 0) { fclose(fp); return false; }
    char *buf = malloc((size_t)sz + 1);
    if (!buf) { fclose(fp); return false; }
    size_t rd = fread(buf, 1, (size_t)sz, fp);
    bool io_err = (rd != (size_t)sz) || (ferror(fp) != 0);
    fclose(fp);
    if (io_err) { free(buf); return false; }
    buf[rd] = '\0';
    cJSON *root = cJSON_Parse(buf);
    free(buf);
    bool ok = (root != NULL && cJSON_IsObject(root));
    if (root) cJSON_Delete(root);
    return ok;
}

esp_err_t g3k_sd_config_load(void)
{
    if (!hal_sdcard_is_mounted()) return ESP_ERR_INVALID_STATE;

    io_lock();
    errno = 0;
    FILE *fp = fopen(G3K_CONFIG_PATH, "rb");
    if (!fp) {
        int open_err = errno;
        if (open_err != ENOENT) {
            io_unlock();
            ESP_LOGW(TAG, "Cannot open %s (errno=%d)", G3K_CONFIG_PATH, open_err);
            return ESP_FAIL;
        }

        /* Confirmed ENOENT on config.json: check for interrupted atomic swap (.tmp / .bak) */
        char tmp_path[128], bak_path[128];
        snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", G3K_CONFIG_PATH);
        snprintf(bak_path, sizeof(bak_path), "%s.bak", G3K_CONFIG_PATH);

        struct stat st;
        errno = 0;
        bool has_tmp = (stat(tmp_path, &st) == 0);
        if (!has_tmp && errno != ENOENT) {
            io_unlock();
            ESP_LOGW(TAG, "Cannot stat %s (errno=%d)", tmp_path, errno);
            return ESP_FAIL;
        }
        errno = 0;
        bool has_bak = (stat(bak_path, &st) == 0);
        if (!has_bak && errno != ENOENT) {
            io_unlock();
            ESP_LOGW(TAG, "Cannot stat %s (errno=%d)", bak_path, errno);
            return ESP_FAIL;
        }

        if (!has_tmp && !has_bak) {
            io_unlock();
            return ESP_ERR_NOT_FOUND;
        }

        if (has_tmp && sd_config_file_valid_json_obj(tmp_path)) {
            if (rename(tmp_path, G3K_CONFIG_PATH) == 0) {
                if (has_bak) unlink(bak_path);
                ESP_LOGW(TAG, "Recovered interrupted config save from %s", tmp_path);
                fp = fopen(G3K_CONFIG_PATH, "rb");
            }
        }
        if (!fp && has_bak && sd_config_file_valid_json_obj(bak_path)) {
            if (rename(bak_path, G3K_CONFIG_PATH) == 0) {
                ESP_LOGW(TAG, "Recovered config backup from %s", bak_path);
                fp = fopen(G3K_CONFIG_PATH, "rb");
            }
        }
        if (!fp) {
            io_unlock();
            ESP_LOGW(TAG, "Recovery files present but unable to restore %s", G3K_CONFIG_PATH);
            return ESP_FAIL;
        }
    }

    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        io_unlock();
        return ESP_FAIL;
    }
    long sz = ftell(fp);
    if (fseek(fp, 0, SEEK_SET) != 0 || sz <= 0 || sz > 64 * 1024) {
        fclose(fp);
        io_unlock();
        ESP_LOGW(TAG, "Invalid config size (%ld)", sz);
        return ESP_ERR_INVALID_SIZE;
    }

    char *buf = malloc((size_t)sz + 1);
    if (!buf) {
        fclose(fp);
        io_unlock();
        return ESP_ERR_NO_MEM;
    }
    size_t rd = fread(buf, 1, (size_t)sz, fp);
    bool rd_err = (rd != (size_t)sz) || (ferror(fp) != 0);
    fclose(fp);
    io_unlock();

    if (rd_err) {
        free(buf);
        ESP_LOGW(TAG, "Read error on %s", G3K_CONFIG_PATH);
        return ESP_FAIL;
    }
    buf[rd] = '\0';

    cJSON *root = cJSON_Parse(buf);
    free(buf);
    if (!root || !cJSON_IsObject(root)) {
        if (root) cJSON_Delete(root);
        ESP_LOGW(TAG, "Failed to parse %s", G3K_CONFIG_PATH);
        return ESP_FAIL;
    }

    g3k_state_lock();
    g3k_state_t *s = g3k_state_get();

    const cJSON *set = cJSON_GetObjectItemCaseSensitive(root, "settings");
    if (cJSON_IsObject(set)) {
        copy_json_str(set, "hostname", s->settings.hostname, sizeof(s->settings.hostname));
        if (!s->settings.hostname[0]) {
            snprintf(s->settings.hostname, sizeof(s->settings.hostname), "GADGET3000");
        }
        copy_json_str(set, "timezone", s->settings.timezone, sizeof(s->settings.timezone));
        copy_json_str(set, "language", s->settings.language, sizeof(s->settings.language));
        s->settings.ntp_enabled   = get_json_bool(set, "ntp_enabled", s->settings.ntp_enabled);
        s->settings.use_24h       = get_json_bool(set, "use_24h", s->settings.use_24h);
        s->settings.sound_enabled = get_json_bool(set, "sound_enabled", s->settings.sound_enabled);
        s->settings.touch_enabled = get_json_bool(set, "touch_enabled", s->settings.touch_enabled);
        s->settings.md_render     = get_json_bool(set, "md_render", s->settings.md_render);

        int br = get_json_int(set, "brightness", s->settings.brightness);
        if (br >= 10 && br <= 100) s->settings.brightness = br;
        int dm = get_json_int(set, "dim_after_min", (int)s->settings.dim_after_min);
        if (dm >= 0 && dm <= 120) s->settings.dim_after_min = (uint16_t)dm;
        int sm = get_json_int(set, "sleep_after_min", (int)s->settings.sleep_after_min);
        if (sm >= 0 && sm <= 240) s->settings.sleep_after_min = (uint16_t)sm;
        int om = get_json_int(set, "poweroff_after_min", (int)s->settings.poweroff_after_min);
        if (om >= 0 && om <= 480) s->settings.poweroff_after_min = (uint16_t)om;

        int fd = get_json_int(set, "font_delta", s->settings.font_delta);
        if (fd >= 12 && fd <= 15) s->settings.font_delta = 12;
        else                      s->settings.font_delta = 9;

        int vol = get_json_int(set, "sound_volume", s->settings.sound_volume);
        if (vol >= 0 && vol <= 100) s->settings.sound_volume = vol;

        int ez = get_json_int(set, "editor_zoom", s->settings.editor_zoom);
        if (ez >= -8 && ez <= 16) s->settings.editor_zoom = ez;

        const cJSON *usbc = cJSON_GetObjectItemCaseSensitive(set, "usbc_mode");
        if (cJSON_IsString(usbc) && usbc->valuestring) {
            s->settings.usbc_mode = (strcasecmp(usbc->valuestring, "otg_host") == 0)
                                    ? G3K_USBC_OTG_HOST : G3K_USBC_SERIAL_JTAG;
        }
        const cJSON *th = cJSON_GetObjectItemCaseSensitive(set, "theme");
        if (cJSON_IsString(th) && th->valuestring) {
            s->settings.theme = (strcasecmp(th->valuestring, "aqua") == 0)
                                ? G3K_THEME_AQUA : G3K_THEME_GRAY;
        }
        const cJSON *ime = cJSON_GetObjectItemCaseSensitive(set, "ime_scheme");
        if (cJSON_IsString(ime) && ime->valuestring) {
            s->settings.ime_scheme = (strcasecmp(ime->valuestring, "wubi86") == 0) ? 1 : 0;
        }
    }

    const cJSON *ser = cJSON_GetObjectItemCaseSensitive(root, "serial");
    if (cJSON_IsObject(ser)) {
        int baud = get_json_int(ser, "baud", (int)s->settings.serial_baud);
        if (baud >= 1200 && baud <= 2000000) s->settings.serial_baud = (uint32_t)baud;
        int eol = get_json_int(ser, "eol", (int)s->settings.serial_eol);
        if (eol >= 0 && eol <= 3) s->settings.serial_eol = (uint8_t)eol;
        s->settings.serial_hex        = get_json_bool(ser, "hex", s->settings.serial_hex);
        s->settings.serial_live       = get_json_bool(ser, "live_mode", s->settings.serial_live);
        s->settings.serial_local_echo = get_json_bool(ser, "local_echo", s->settings.serial_local_echo);
        copy_json_str(ser, "ble_rx_uuid", s->settings.serial_ble_rx, sizeof(s->settings.serial_ble_rx));
        copy_json_str(ser, "ble_tx_uuid", s->settings.serial_ble_tx, sizeof(s->settings.serial_ble_tx));
        copy_json_str(ser, "ble_mac",     s->settings.serial_ble_mac, sizeof(s->settings.serial_ble_mac));
        s->settings.serial_ble_atype = (uint8_t)get_json_int(ser, "ble_addr_type", s->settings.serial_ble_atype);
        copy_json_str(ser, "ble_name",    s->settings.serial_ble_name, sizeof(s->settings.serial_ble_name));
    }

    const cJSON *rem = cJSON_GetObjectItemCaseSensitive(root, "ble_remote");
    if (cJSON_IsObject(rem)) {
        copy_json_str(rem, "mac",  s->settings.remote_ble_mac, sizeof(s->settings.remote_ble_mac));
        s->settings.remote_ble_atype = (uint8_t)get_json_int(rem, "addr_type", s->settings.remote_ble_atype);
        copy_json_str(rem, "name", s->settings.remote_ble_name, sizeof(s->settings.remote_ble_name));
        s->settings.remote_hid_bat_val_h  = (uint16_t)get_json_int(rem, "bat_val_h",  0);
        s->settings.remote_hid_bat_cccd_h = (uint16_t)get_json_int(rem, "bat_cccd_h", 0);
        const cJSON *reps = cJSON_GetObjectItemCaseSensitive(rem, "hid_reports");
        if (cJSON_IsArray(reps)) {
            s->settings.remote_hid_rep_cnt = 0;
            const cJSON *ri = NULL;
            cJSON_ArrayForEach(ri, reps) {
                if (!cJSON_IsObject(ri) || s->settings.remote_hid_rep_cnt >= 8) break;
                uint16_t vh = (uint16_t)get_json_int(ri, "val", 0);
                if (vh == 0) continue;
                uint8_t idx = s->settings.remote_hid_rep_cnt++;
                s->settings.remote_hid_reps[idx].val_handle  = vh;
                s->settings.remote_hid_reps[idx].cccd_handle = (uint16_t)get_json_int(ri, "cccd", 0);
                s->settings.remote_hid_reps[idx].report_id   = (uint8_t)get_json_int(ri, "id", 0);
                s->settings.remote_hid_reps[idx].report_type = (uint8_t)get_json_int(ri, "type", 1);
            }
        }
    }

    const cJSON *ssh_cfg = cJSON_GetObjectItemCaseSensitive(root, "ssh_settings");
    if (cJSON_IsObject(ssh_cfg)) {
        int port = get_json_int(ssh_cfg, "default_port", (int)s->settings.ssh_default_port);
        if (port > 0 && port <= 65535) s->settings.ssh_default_port = (uint16_t)port;
        int term = get_json_int(ssh_cfg, "term_type", (int)s->settings.ssh_term_type);
        if (term >= 0 && term <= 2) s->settings.ssh_term_type = (uint8_t)term;
        int ka = get_json_int(ssh_cfg, "keepalive", (int)s->settings.ssh_keepalive);
        if (ka >= 0 && ka <= 600) s->settings.ssh_keepalive = (uint16_t)ka;
        int to = get_json_int(ssh_cfg, "timeout", (int)s->settings.ssh_timeout);
        if (to >= 3 && to <= 120) s->settings.ssh_timeout = (uint16_t)to;
        s->settings.ssh_live = get_json_bool(ssh_cfg, "live_mode", s->settings.ssh_live);
    }

    const cJSON *tel_cfg = cJSON_GetObjectItemCaseSensitive(root, "telnet_settings");
    if (cJSON_IsObject(tel_cfg)) {
        int term = get_json_int(tel_cfg, "term_type", (int)s->settings.telnet_term_type);
        if (term >= 0 && term <= 2) s->settings.telnet_term_type = (uint8_t)term;
        int ka = get_json_int(tel_cfg, "keepalive", (int)s->settings.telnet_keepalive);
        if (ka >= 0 && ka <= 600) s->settings.telnet_keepalive = (uint16_t)ka;
        int to = get_json_int(tel_cfg, "timeout", (int)s->settings.telnet_timeout);
        if (to >= 3 && to <= 120) s->settings.telnet_timeout = (uint16_t)to;
        s->settings.telnet_live = get_json_bool(tel_cfg, "live_mode", s->settings.telnet_live);
    }

    const cJSON *todo_cfg = cJSON_GetObjectItemCaseSensitive(root, "todo");
    if (cJSON_IsObject(todo_cfg)) {
        copy_json_str(todo_cfg, "cal_href", s->settings.todo_cal_href, sizeof(s->settings.todo_cal_href));
        copy_json_str(todo_cfg, "cal_name", s->settings.todo_cal_name, sizeof(s->settings.todo_cal_name));
    }

    const cJSON *w_cfg = cJSON_GetObjectItemCaseSensitive(root, "weather");
    if (cJSON_IsObject(w_cfg)) {
        copy_json_str(w_cfg, "city", s->settings.weather_city, sizeof(s->settings.weather_city));
        const cJSON *jlat = cJSON_GetObjectItemCaseSensitive(w_cfg, "lat");
        const cJSON *jlon = cJSON_GetObjectItemCaseSensitive(w_cfg, "lon");
        if (cJSON_IsNumber(jlat)) s->settings.weather_lat = (float)jlat->valuedouble;
        if (cJSON_IsNumber(jlon)) s->settings.weather_lon = (float)jlon->valuedouble;
    }

    const cJSON *t_cfg = cJSON_GetObjectItemCaseSensitive(root, "timer");
    if (cJSON_IsObject(t_cfg)) {
        int cd = get_json_int(t_cfg, "cd_sec", (int)s->settings.timer_cd_sec);
        if (cd >= 5 && cd <= 35999) s->settings.timer_cd_sec = cd;
        int pw = get_json_int(t_cfg, "pomo_work", (int)s->settings.timer_pomo_work);
        if (pw >= 5 && pw <= 60) s->settings.timer_pomo_work = pw;
        int pb = get_json_int(t_cfg, "pomo_brk", (int)s->settings.timer_pomo_brk);
        if (pb >= 1 && pb <= 30) s->settings.timer_pomo_brk = pb;
        int pr = get_json_int(t_cfg, "pomo_rounds", (int)s->settings.timer_pomo_rounds);
        if (pr >= 1 && pr <= 8) s->settings.timer_pomo_rounds = pr;
        int iw = get_json_int(t_cfg, "int_work", (int)s->settings.timer_int_work);
        if (iw >= 5 && iw <= 300) s->settings.timer_int_work = iw;
        int ir = get_json_int(t_cfg, "int_rest", (int)s->settings.timer_int_rest);
        if (ir >= 0 && ir <= 180) s->settings.timer_int_rest = ir;
        int in = get_json_int(t_cfg, "int_rounds", (int)s->settings.timer_int_rounds);
        if (in >= 1 && in <= 30) s->settings.timer_int_rounds = in;
        int rt = get_json_int(t_cfg, "ringtone", (int)s->settings.timer_ringtone);
        if (rt >= 0 && rt < G3K_RING_COUNT) s->settings.timer_ringtone = (uint8_t)rt;
    }

    const cJSON *alarms = cJSON_GetObjectItemCaseSensitive(root, "alarms");
    if (cJSON_IsArray(alarms)) {
        s->alarm_count = 0;
        const cJSON *item = NULL;
        cJSON_ArrayForEach(item, alarms) {
            if (!cJSON_IsObject(item) || s->alarm_count >= G3K_MAX_ALARMS) break;
            g3k_alarm_t *al = &s->alarms[s->alarm_count];
            memset(al, 0, sizeof(*al));
            al->enabled = get_json_bool(item, "enabled", false);
            int hh = get_json_int(item, "hour", 7);
            int mm = get_json_int(item, "minute", 0);
            int rm = get_json_int(item, "repeat_mask", G3K_ALARM_REPEAT_DAILY);
            int rt = get_json_int(item, "ringtone", G3K_RING_CHIME);
            if (hh < 0 || hh > 23) hh = 7;
            if (mm < 0 || mm > 59) mm = 0;
            if (rt < 0 || rt >= G3K_RING_COUNT) rt = G3K_RING_CHIME;
            al->hour        = (uint8_t)hh;
            al->minute      = (uint8_t)mm;
            al->repeat_mask = (uint8_t)(rm & 0x7F);
            al->ringtone    = (uint8_t)rt;
            copy_json_str(item, "label", al->label, sizeof(al->label));
            s->alarm_count++;
        }
    }

    const cJSON *wcs = cJSON_GetObjectItemCaseSensitive(root, "world_clocks");
    if (cJSON_IsArray(wcs)) {
        s->world_city_count = 0;
        const cJSON *item = NULL;
        cJSON_ArrayForEach(item, wcs) {
            if (!cJSON_IsObject(item) || s->world_city_count >= G3K_MAX_WORLD_CITIES) break;
            g3k_world_city_t *wc = &s->world_cities[s->world_city_count];
            memset(wc, 0, sizeof(*wc));
            copy_json_str(item, "city", wc->city, sizeof(wc->city));
            copy_json_str(item, "tz",   wc->tz,   sizeof(wc->tz));
            int off = get_json_int(item, "offset_min", 0);
            if (off < -720) off = -720;
            if (off > 840)  off = 840;
            wc->utc_offset_min = (int16_t)off;
            if (wc->city[0]) s->world_city_count++;
        }
    }

    const cJSON *wifi = cJSON_GetObjectItemCaseSensitive(root, "wifi");
    if (cJSON_IsObject(wifi)) {
        s->wifi.enabled = get_json_bool(wifi, "enabled", s->wifi.enabled);
        const cJSON *ssid = cJSON_GetObjectItemCaseSensitive(wifi, "ssid");
        if (cJSON_IsString(ssid) && ssid->valuestring && ssid->valuestring[0]) {
            copy_json_str(wifi, "ssid", s->wifi.ssid, sizeof(s->wifi.ssid));
            copy_json_str(wifi, "password", s->wifi.password, sizeof(s->wifi.password));
        }

        const cJSON *saved = cJSON_GetObjectItemCaseSensitive(wifi, "saved");
        if (cJSON_IsArray(saved)) {
            s->wifi.saved_count = 0;
            const cJSON *item = NULL;
            cJSON_ArrayForEach(item, saved) {
                if (!cJSON_IsObject(item) || s->wifi.saved_count >= G3K_MAX_SAVED_WIFI) break;
                char essid[64] = "", epass[64] = "";
                copy_json_str(item, "ssid", essid, sizeof(essid));
                copy_json_str(item, "password", epass, sizeof(epass));
                if (!essid[0]) continue;
                bool dup = false;
                for (size_t j = 0; j < s->wifi.saved_count; j++) {
                    if (strcmp(s->wifi.saved[j].ssid, essid) == 0) { dup = true; break; }
                }
                if (dup) continue;
                snprintf(s->wifi.saved[s->wifi.saved_count].ssid,
                         sizeof(s->wifi.saved[0].ssid), "%s", essid);
                snprintf(s->wifi.saved[s->wifi.saved_count].password,
                         sizeof(s->wifi.saved[0].password), "%s", epass);
                s->wifi.saved_count++;
            }
        }
        /* Ensure active last-used Wi-Fi is at index 0 of saved list */
        if (s->wifi.ssid[0]) {
            g3k_state_wifi_remember(s->wifi.ssid, s->wifi.password);
        }
    }

    const cJSON *nc = cJSON_GetObjectItemCaseSensitive(root, "nextcloud");
    if (cJSON_IsObject(nc)) {
        copy_json_str(nc, "url",        s->nextcloud.url,        sizeof(s->nextcloud.url));
        copy_json_str(nc, "username",   s->nextcloud.username,   sizeof(s->nextcloud.username));
        copy_json_str(nc, "password",   s->nextcloud.password,   sizeof(s->nextcloud.password));
        copy_json_str(nc, "remote_dir", s->nextcloud.remote_dir, sizeof(s->nextcloud.remote_dir));
        s->nextcloud.auto_sync = get_json_bool(nc, "auto_sync_v2", true);
        if (s->nextcloud.url[0]) {
            s->nextcloud.status = G3K_NC_IDLE;
            strcpy(s->nextcloud.last_sync_msg, "Ready");
        }
    }

    const cJSON *tel = cJSON_GetObjectItemCaseSensitive(root, "telnet_hosts");
    if (cJSON_IsArray(tel)) {
        s->telnet_host_count = 0;
        const cJSON *item = NULL;
        cJSON_ArrayForEach(item, tel) {
            if (!cJSON_IsObject(item) || s->telnet_host_count >= G3K_MAX_TELNET_HOSTS) break;
            g3k_telnet_host_t *th = &s->telnet_hosts[s->telnet_host_count];
            memset(th, 0, sizeof(*th));
            copy_json_str(item, "name", th->name, sizeof(th->name));
            copy_json_str(item, "host", th->host, sizeof(th->host));
            copy_json_str(item, "cmd",  th->cmd,  sizeof(th->cmd));
            int port = get_json_int(item, "port", 23);
            th->port = (port > 0 && port <= 65535) ? (uint16_t)port : 23;
            if (th->host[0]) s->telnet_host_count++;
        }
    }

    const cJSON *ssh = cJSON_GetObjectItemCaseSensitive(root, "ssh_hosts");
    if (cJSON_IsArray(ssh)) {
        s->ssh_host_count = 0;
        const cJSON *item = NULL;
        cJSON_ArrayForEach(item, ssh) {
            if (!cJSON_IsObject(item) || s->ssh_host_count >= G3K_MAX_SSH_HOSTS) break;
            g3k_ssh_host_t *h = &s->ssh_hosts[s->ssh_host_count];
            memset(h, 0, sizeof(*h));
            copy_json_str(item, "name", h->name, sizeof(h->name));
            copy_json_str(item, "host", h->host, sizeof(h->host));
            copy_json_str(item, "user", h->user, sizeof(h->user));
            copy_json_str(item, "pass", h->pass, sizeof(h->pass));
            copy_json_str(item, "cmd",  h->cmd,  sizeof(h->cmd));
            int port = get_json_int(item, "port", 22);
            h->port = (port > 0 && port <= 65535) ? (uint16_t)port : 22;
            const cJSON *mo = cJSON_GetObjectItemCaseSensitive(item, "mode");
            if (cJSON_IsString(mo) && mo->valuestring) {
                h->mode = (strcasecmp(mo->valuestring, "rex") == 0) ? G3K_SSH_MODE_REX : G3K_SSH_MODE_SSH;
            } else if (cJSON_IsNumber(mo)) {
                h->mode = (mo->valueint == G3K_SSH_MODE_REX) ? G3K_SSH_MODE_REX : G3K_SSH_MODE_SSH;
            } else {
                h->mode = G3K_SSH_MODE_SSH;
            }
            if (h->host[0]) s->ssh_host_count++;
        }
    }

    const cJSON *streams = cJSON_GetObjectItemCaseSensitive(root, "media_streams");
    if (cJSON_IsArray(streams)) {
        s->stream_count = 0;
        const cJSON *item = NULL;
        cJSON_ArrayForEach(item, streams) {
            if (!cJSON_IsObject(item) || s->stream_count >= G3K_MAX_STREAMS) break;
            g3k_media_stream_t *st = &s->streams[s->stream_count];
            memset(st, 0, sizeof(*st));
            copy_json_str(item, "name", st->name, sizeof(st->name));
            copy_json_str(item, "url",  st->url,  sizeof(st->url));
            const cJSON *co = cJSON_GetObjectItemCaseSensitive(item, "codec");
            if (cJSON_IsString(co))      st->codec = str_to_codec(co->valuestring);
            else if (cJSON_IsNumber(co)) st->codec = (uint8_t)co->valueint;
            if (st->url[0]) s->stream_count++;
        }
    }

    g3k_state_unlock();
    cJSON_Delete(root);
    ESP_LOGI(TAG, "Loaded config from %s", G3K_CONFIG_PATH);
    return ESP_OK;
}

esp_err_t g3k_sd_config_save(void)
{
    if (!hal_sdcard_is_mounted()) return ESP_ERR_INVALID_STATE;

    mkdir(G3K_DIR_CONFIG, 0775);

    g3k_state_t *snap = malloc(sizeof(g3k_state_t));
    if (!snap) return ESP_ERR_NO_MEM;
    g3k_state_lock();
    *snap = *g3k_state_get();
    g3k_state_unlock();

    cJSON *root = cJSON_CreateObject();
    if (!root) { free(snap); return ESP_ERR_NO_MEM; }

    cJSON_AddNumberToObject(root, "version", 1);

    cJSON *set = cJSON_AddObjectToObject(root, "settings");
    cJSON_AddStringToObject(set, "hostname", snap->settings.hostname);
    cJSON_AddStringToObject(set, "timezone", snap->settings.timezone);
    cJSON_AddBoolToObject(set,   "ntp_enabled", snap->settings.ntp_enabled);
    cJSON_AddBoolToObject(set,   "use_24h", snap->settings.use_24h);
    cJSON_AddNumberToObject(set, "brightness", snap->settings.brightness);
    cJSON_AddBoolToObject(set,   "touch_enabled", snap->settings.touch_enabled);
    cJSON_AddNumberToObject(set, "dim_after_min", snap->settings.dim_after_min);
    cJSON_AddNumberToObject(set, "sleep_after_min", snap->settings.sleep_after_min);
    cJSON_AddNumberToObject(set, "poweroff_after_min", snap->settings.poweroff_after_min);
    cJSON_AddNumberToObject(set, "font_delta", snap->settings.font_delta);
    cJSON_AddStringToObject(set, "usbc_mode",
                            snap->settings.usbc_mode == G3K_USBC_OTG_HOST ? "otg_host" : "serial_jtag");
    cJSON_AddStringToObject(set, "theme",
                            snap->settings.theme == G3K_THEME_AQUA ? "aqua" : "gray");
    cJSON_AddBoolToObject(set,   "sound_enabled", snap->settings.sound_enabled);
    cJSON_AddNumberToObject(set, "sound_volume", snap->settings.sound_volume);
    cJSON_AddStringToObject(set, "ime_scheme", snap->settings.ime_scheme == 1 ? "wubi86" : "pinyin");
    cJSON_AddBoolToObject(set,   "md_render", snap->settings.md_render);
    cJSON_AddNumberToObject(set, "editor_zoom", snap->settings.editor_zoom);
    cJSON_AddStringToObject(set, "language", snap->settings.language);

    cJSON *ser = cJSON_AddObjectToObject(root, "serial");
    cJSON_AddNumberToObject(ser, "baud", snap->settings.serial_baud);
    cJSON_AddNumberToObject(ser, "eol", snap->settings.serial_eol);
    cJSON_AddBoolToObject(ser,   "hex", snap->settings.serial_hex);
    cJSON_AddBoolToObject(ser,   "live_mode", snap->settings.serial_live);
    cJSON_AddBoolToObject(ser,   "local_echo", snap->settings.serial_local_echo);
    cJSON_AddStringToObject(ser, "ble_rx_uuid", snap->settings.serial_ble_rx);
    cJSON_AddStringToObject(ser, "ble_tx_uuid", snap->settings.serial_ble_tx);
    cJSON_AddStringToObject(ser, "ble_mac", snap->settings.serial_ble_mac);
    cJSON_AddNumberToObject(ser, "ble_addr_type", snap->settings.serial_ble_atype);
    cJSON_AddStringToObject(ser, "ble_name", snap->settings.serial_ble_name);

    cJSON *rem = cJSON_AddObjectToObject(root, "ble_remote");
    cJSON_AddStringToObject(rem, "mac", snap->settings.remote_ble_mac);
    cJSON_AddNumberToObject(rem, "addr_type", snap->settings.remote_ble_atype);
    cJSON_AddStringToObject(rem, "name", snap->settings.remote_ble_name);
    if (snap->settings.remote_hid_bat_val_h) {
        cJSON_AddNumberToObject(rem, "bat_val_h", snap->settings.remote_hid_bat_val_h);
    }
    if (snap->settings.remote_hid_bat_cccd_h) {
        cJSON_AddNumberToObject(rem, "bat_cccd_h", snap->settings.remote_hid_bat_cccd_h);
    }
    if (snap->settings.remote_hid_rep_cnt > 0) {
        cJSON *reps = cJSON_AddArrayToObject(rem, "hid_reports");
        for (uint8_t i = 0; i < snap->settings.remote_hid_rep_cnt && i < 8; i++) {
            cJSON *ri = cJSON_CreateObject();
            cJSON_AddNumberToObject(ri, "val",  snap->settings.remote_hid_reps[i].val_handle);
            cJSON_AddNumberToObject(ri, "cccd", snap->settings.remote_hid_reps[i].cccd_handle);
            cJSON_AddNumberToObject(ri, "id",   snap->settings.remote_hid_reps[i].report_id);
            cJSON_AddNumberToObject(ri, "type", snap->settings.remote_hid_reps[i].report_type);
            cJSON_AddItemToArray(reps, ri);
        }
    }

    cJSON *ssh_cfg = cJSON_AddObjectToObject(root, "ssh_settings");
    cJSON_AddNumberToObject(ssh_cfg, "default_port", snap->settings.ssh_default_port);
    cJSON_AddNumberToObject(ssh_cfg, "term_type", snap->settings.ssh_term_type);
    cJSON_AddNumberToObject(ssh_cfg, "keepalive", snap->settings.ssh_keepalive);
    cJSON_AddNumberToObject(ssh_cfg, "timeout", snap->settings.ssh_timeout);
    cJSON_AddBoolToObject(ssh_cfg,   "live_mode", snap->settings.ssh_live);

    cJSON *tel_cfg = cJSON_AddObjectToObject(root, "telnet_settings");
    cJSON_AddNumberToObject(tel_cfg, "term_type", snap->settings.telnet_term_type);
    cJSON_AddNumberToObject(tel_cfg, "keepalive", snap->settings.telnet_keepalive);
    cJSON_AddNumberToObject(tel_cfg, "timeout", snap->settings.telnet_timeout);
    cJSON_AddBoolToObject(tel_cfg,   "live_mode", snap->settings.telnet_live);

    cJSON *todo_cfg = cJSON_AddObjectToObject(root, "todo");
    cJSON_AddStringToObject(todo_cfg, "cal_href", snap->settings.todo_cal_href);
    cJSON_AddStringToObject(todo_cfg, "cal_name", snap->settings.todo_cal_name);

    cJSON *w_cfg = cJSON_AddObjectToObject(root, "weather");
    cJSON_AddStringToObject(w_cfg, "city", snap->settings.weather_city);
    cJSON_AddNumberToObject(w_cfg, "lat",  snap->settings.weather_lat);
    cJSON_AddNumberToObject(w_cfg, "lon",  snap->settings.weather_lon);

    cJSON *t_cfg = cJSON_AddObjectToObject(root, "timer");
    cJSON_AddNumberToObject(t_cfg, "cd_sec",      snap->settings.timer_cd_sec);
    cJSON_AddNumberToObject(t_cfg, "pomo_work",   snap->settings.timer_pomo_work);
    cJSON_AddNumberToObject(t_cfg, "pomo_brk",    snap->settings.timer_pomo_brk);
    cJSON_AddNumberToObject(t_cfg, "pomo_rounds", snap->settings.timer_pomo_rounds);
    cJSON_AddNumberToObject(t_cfg, "int_work",    snap->settings.timer_int_work);
    cJSON_AddNumberToObject(t_cfg, "int_rest",    snap->settings.timer_int_rest);
    cJSON_AddNumberToObject(t_cfg, "int_rounds",  snap->settings.timer_int_rounds);
    cJSON_AddNumberToObject(t_cfg, "ringtone",    snap->settings.timer_ringtone);

    cJSON *alarms = cJSON_AddArrayToObject(root, "alarms");
    for (size_t i = 0; i < snap->alarm_count && i < G3K_MAX_ALARMS; i++) {
        cJSON *it = cJSON_CreateObject();
        cJSON_AddBoolToObject(it,   "enabled",     snap->alarms[i].enabled);
        cJSON_AddNumberToObject(it, "hour",        snap->alarms[i].hour);
        cJSON_AddNumberToObject(it, "minute",      snap->alarms[i].minute);
        cJSON_AddNumberToObject(it, "repeat_mask", snap->alarms[i].repeat_mask);
        cJSON_AddNumberToObject(it, "ringtone",    snap->alarms[i].ringtone);
        cJSON_AddStringToObject(it, "label",       snap->alarms[i].label);
        cJSON_AddItemToArray(alarms, it);
    }

    cJSON *wcs = cJSON_AddArrayToObject(root, "world_clocks");
    for (size_t i = 0; i < snap->world_city_count && i < G3K_MAX_WORLD_CITIES; i++) {
        if (!snap->world_cities[i].city[0]) continue;
        cJSON *it = cJSON_CreateObject();
        cJSON_AddStringToObject(it, "city",       snap->world_cities[i].city);
        cJSON_AddStringToObject(it, "tz",         snap->world_cities[i].tz);
        cJSON_AddNumberToObject(it, "offset_min", snap->world_cities[i].utc_offset_min);
        cJSON_AddItemToArray(wcs, it);
    }

    cJSON *wifi = cJSON_AddObjectToObject(root, "wifi");
    cJSON_AddBoolToObject(wifi,   "enabled", snap->wifi.enabled);
    cJSON_AddStringToObject(wifi, "ssid", snap->wifi.ssid);
    cJSON_AddStringToObject(wifi, "password", snap->wifi.password);
    cJSON *wsaved = cJSON_AddArrayToObject(wifi, "saved");
    for (size_t i = 0; i < snap->wifi.saved_count && i < G3K_MAX_SAVED_WIFI; i++) {
        if (!snap->wifi.saved[i].ssid[0]) continue;
        cJSON *it = cJSON_CreateObject();
        cJSON_AddStringToObject(it, "ssid", snap->wifi.saved[i].ssid);
        cJSON_AddStringToObject(it, "password", snap->wifi.saved[i].password);
        cJSON_AddItemToArray(wsaved, it);
    }

    cJSON *nc = cJSON_AddObjectToObject(root, "nextcloud");
    cJSON_AddStringToObject(nc, "url", snap->nextcloud.url);
    cJSON_AddStringToObject(nc, "username", snap->nextcloud.username);
    cJSON_AddStringToObject(nc, "password", snap->nextcloud.password);
    cJSON_AddStringToObject(nc, "remote_dir", snap->nextcloud.remote_dir);
    cJSON_AddBoolToObject(nc,   "auto_sync_v2", snap->nextcloud.auto_sync);

    cJSON *ssh = cJSON_AddArrayToObject(root, "ssh_hosts");
    for (size_t i = 0; i < snap->ssh_host_count && i < G3K_MAX_SSH_HOSTS; i++) {
        cJSON *it = cJSON_CreateObject();
        cJSON_AddStringToObject(it, "name", snap->ssh_hosts[i].name);
        cJSON_AddStringToObject(it, "host", snap->ssh_hosts[i].host);
        cJSON_AddNumberToObject(it, "port", snap->ssh_hosts[i].port);
        cJSON_AddStringToObject(it, "user", snap->ssh_hosts[i].user);
        cJSON_AddStringToObject(it, "pass", snap->ssh_hosts[i].pass);
        cJSON_AddStringToObject(it, "cmd",  snap->ssh_hosts[i].cmd);
        cJSON_AddStringToObject(it, "mode", snap->ssh_hosts[i].mode == G3K_SSH_MODE_REX ? "rex" : "ssh");
        cJSON_AddItemToArray(ssh, it);
    }

    cJSON *tel = cJSON_AddArrayToObject(root, "telnet_hosts");
    for (size_t i = 0; i < snap->telnet_host_count && i < G3K_MAX_TELNET_HOSTS; i++) {
        cJSON *it = cJSON_CreateObject();
        cJSON_AddStringToObject(it, "name", snap->telnet_hosts[i].name);
        cJSON_AddStringToObject(it, "host", snap->telnet_hosts[i].host);
        cJSON_AddNumberToObject(it, "port", snap->telnet_hosts[i].port);
        cJSON_AddStringToObject(it, "cmd",  snap->telnet_hosts[i].cmd);
        cJSON_AddItemToArray(tel, it);
    }

    cJSON *streams = cJSON_AddArrayToObject(root, "media_streams");
    for (size_t i = 0; i < snap->stream_count && i < G3K_MAX_STREAMS; i++) {
        cJSON *it = cJSON_CreateObject();
        cJSON_AddStringToObject(it, "name", snap->streams[i].name);
        cJSON_AddStringToObject(it, "url",  snap->streams[i].url);
        cJSON_AddStringToObject(it, "codec", codec_to_str(snap->streams[i].codec));
        cJSON_AddItemToArray(streams, it);
    }

    free(snap);

    char *json = cJSON_Print(root);
    cJSON_Delete(root);
    if (!json) return ESP_ERR_NO_MEM;

    /* Atomic write: write tmp -> flush/fsync/close -> backup orig to .bak -> rename tmp -> unlink .bak */
    io_lock();
    char tmp_path[128], bak_path[128];
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", G3K_CONFIG_PATH);
    snprintf(bak_path, sizeof(bak_path), "%s.bak", G3K_CONFIG_PATH);

    FILE *fp = fopen(tmp_path, "wb");
    if (!fp) {
        io_unlock();
        cJSON_free(json);
        ESP_LOGW(TAG, "Cannot open %s for write", tmp_path);
        return ESP_FAIL;
    }
    size_t len = strlen(json);
    bool io_err = false;
    if (fwrite(json, 1, len, fp) != len) io_err = true;
    if (!io_err && fputc('\n', fp) == EOF) io_err = true;
    if (!io_err && ferror(fp) != 0) io_err = true;
    if (!io_err && fflush(fp) != 0) io_err = true;
    if (!io_err && fsync(fileno(fp)) != 0) io_err = true;
    if (fclose(fp) != 0) io_err = true;
    cJSON_free(json);

    if (io_err) {
        unlink(tmp_path);
        io_unlock();
        ESP_LOGW(TAG, "Write/sync failed for %s", tmp_path);
        return ESP_FAIL;
    }

    struct stat st;
    errno = 0;
    bool had_orig = (stat(G3K_CONFIG_PATH, &st) == 0);
    if (!had_orig && errno != ENOENT) {
        unlink(tmp_path);
        io_unlock();
        ESP_LOGW(TAG, "Cannot stat %s before replace (errno=%d)", G3K_CONFIG_PATH, errno);
        return ESP_FAIL;
    }

    if (had_orig) {
        unlink(bak_path);
        if (rename(G3K_CONFIG_PATH, bak_path) != 0) {
            unlink(tmp_path);
            io_unlock();
            ESP_LOGW(TAG, "Backup rename failed for %s", G3K_CONFIG_PATH);
            return ESP_FAIL;
        }
    }

    if (rename(tmp_path, G3K_CONFIG_PATH) != 0) {
        if (had_orig && rename(bak_path, G3K_CONFIG_PATH) == 0) {
            unlink(tmp_path);
            ESP_LOGW(TAG, "Atomic rename failed for %s (original restored)", G3K_CONFIG_PATH);
        } else {
            ESP_LOGW(TAG, "Atomic rename failed for %s (kept recovery files)", G3K_CONFIG_PATH);
        }
        io_unlock();
        return ESP_FAIL;
    }

    if (had_orig) {
        unlink(bak_path);
    }
    io_unlock();

    ESP_LOGI(TAG, "Saved config to %s (%u bytes)", G3K_CONFIG_PATH, (unsigned)len);
    g3k_nextcloud_notify_dirty();
    return ESP_OK;
}
