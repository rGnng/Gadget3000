#include "hal/hal_launcher.h"
#include "hal/hal_input.h"
#include "hal/hal_power.h"
#include "hal/hal_bt.h"
#include "hal/hal_usb.h"
#include "hal/tusb_usbnet_host.h"
#include "ui/ui_shell.h"
#include "apps/app_video.h"
#include "apps/app_ssh.h"
#include "core/sys_state.h"
#include "core/ssh_key.h"
#include "mbedtls/pk.h"
#include "esp_random.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "esp_log.h"
#include "hal/wdt_hal.h"
#include "bsp/esp-bsp.h"
#include <sys/stat.h>
#include <dirent.h>
#include <unistd.h>

static const char *TAG = "hal_ota";

void hal_system_restart(bool quiesce_wifi)
{
    bsp_feature_enable(BSP_FEATURE_SPEAKER, false);
    if (quiesce_wifi) {
        esp_wifi_stop();
    }
    fflush(stdout);
    vTaskDelay(pdMS_TO_TICKS(50));

    /* Full HP digital core reset via LP_WDT (resets AHB/AXI bridge + SDMMC + AHB_PDMA
     * cleanly, unlike SW_CPU_RESET which leaves wedged AHB masters stuck across reboots). */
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

static void ota_stub_switch_task(void *arg)
{
    (void)arg;
    const esp_partition_t *factory = esp_partition_find_first(
        ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_FACTORY, NULL);
    if (factory) {
        ESP_LOGI(TAG, "Switching boot partition to Wi-Fi OTA stub (%s @ 0x%06lx)",
                 factory->label, (unsigned long)factory->address);
        esp_err_t err = esp_ota_set_boot_partition(factory);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_ota_set_boot_partition failed: %s", esp_err_to_name(err));
        }
    } else {
        ESP_LOGW(TAG, "Factory OTA stub partition not found");
    }
    vTaskDelay(pdMS_TO_TICKS(60));
    hal_system_restart(true);
}

void hal_ota_enter_stub(void)
{
    g3k_state_flush_sd();
    g3k_state_sync_ota_nvs();
    /* Flash write (otadata) must run on an internal-SRAM stack (LVGL uses PSRAM stack) */
    BaseType_t ok = xTaskCreateWithCaps(ota_stub_switch_task, "g3k_ota_sw", 4096, NULL, 10, NULL,
                                        MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "Failed to spawn internal-SRAM task for OTA stub switch");
    }
}

static bool ascii_to_hid(char ch, uint8_t *mod_out, uint8_t *hid_out)
{
    uint8_t mod = 0, hid = 0;
    if (ch >= 'a' && ch <= 'z')      { hid = (uint8_t)(0x04 + (ch - 'a')); }
    else if (ch >= 'A' && ch <= 'Z') { mod = HAL_MOD_LSHIFT; hid = (uint8_t)(0x04 + (ch - 'A')); }
    else if (ch >= '1' && ch <= '9') { hid = (uint8_t)(0x1E + (ch - '1')); }
    else if (ch == '0')              { hid = 0x27; }
    else {
        switch (ch) {
        case ' ':  hid = 0x2C; break;
        case '-':  hid = 0x2D; break;
        case '=':  hid = 0x2E; break;
        case '[':  hid = 0x2F; break;
        case ']':  hid = 0x30; break;
        case '\\': hid = 0x31; break;
        case ';':  hid = 0x33; break;
        case '\'': hid = 0x34; break;
        case '`':  hid = 0x35; break;
        case ',':  hid = 0x36; break;
        case '.':  hid = 0x37; break;
        case '/':  hid = 0x38; break;
        case ':':  mod = HAL_MOD_LSHIFT; hid = 0x33; break;
        case '_':  mod = HAL_MOD_LSHIFT; hid = 0x2D; break;
        case '+':  mod = HAL_MOD_LSHIFT; hid = 0x2E; break;
        default: return false;
        }
    }
    *mod_out = mod;
    *hid_out = hid;
    return true;
}

static bool send_named_key(const char *spec)
{
    uint8_t mod = 0;
    const char *p = spec;
    while (true) {
        if (strncasecmp(p, "alt+", 4) == 0)        { mod |= HAL_MOD_LALT;   p += 4; }
        else if (strncasecmp(p, "ctrl+", 5) == 0)  { mod |= HAL_MOD_LCTRL;  p += 5; }
        else if (strncasecmp(p, "shift+", 6) == 0) { mod |= HAL_MOD_LSHIFT; p += 6; }
        else break;
    }

    uint8_t hid = 0;
    if (strcasecmp(p, "enter") == 0 || strcasecmp(p, "ret") == 0)        hid = 0x28;
    else if (strcasecmp(p, "esc") == 0)                                  hid = 0x29;
    else if (strcasecmp(p, "bs") == 0 || strcasecmp(p, "backspace") == 0) hid = 0x2A;
    else if (strcasecmp(p, "tab") == 0)                                  hid = 0x2B;
    else if (strcasecmp(p, "space") == 0)                                hid = 0x2C;
    else if (strcasecmp(p, "home") == 0)                                 hid = 0x4A;
    else if (strcasecmp(p, "pgup") == 0)                                 hid = 0x4B;
    else if (strcasecmp(p, "del") == 0 || strcasecmp(p, "delete") == 0)  hid = 0x4C;
    else if (strcasecmp(p, "end") == 0)                                  hid = 0x4D;
    else if (strcasecmp(p, "pgdn") == 0)                                 hid = 0x4E;
    else if (strcasecmp(p, "right") == 0)                                hid = 0x4F;
    else if (strcasecmp(p, "left") == 0)                                 hid = 0x50;
    else if (strcasecmp(p, "down") == 0)                                 hid = 0x51;
    else if (strcasecmp(p, "up") == 0)                                   hid = 0x52;
    else if (p[0] != '\0' && p[1] == '\0') {
        uint8_t cmod = 0;
        if (!ascii_to_hid(p[0], &cmod, &hid)) return false;
        mod |= cmod;
    } else {
        return false;
    }

    hal_input_push_hid_key(mod, hid);
    return true;
}

static int cmd_rng_cb(void *ctx, unsigned char *buf, size_t len)
{
    (void)ctx;
    esp_fill_random(buf, len);
    return 0;
}

typedef struct {
    char url[256];
    char dst[256];
} sd_fetch_job_t;

static void sd_fetch_task(void *pv)
{
    sd_fetch_job_t *j = (sd_fetch_job_t *)pv;
    size_t bsz = 32768;
    uint8_t *buf = heap_caps_malloc(bsz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) {
        bsz = 8192;
        buf = malloc(bsz);
    }

    esp_http_client_config_t cfg = {
        .url            = j->url,
        .timeout_ms     = 30000,
        .buffer_size    = 8192,
    };
    esp_http_client_handle_t cli = esp_http_client_init(&cfg);
    if (!cli || !buf) {
        printf("@FETCH_ERR mem\n");
        fflush(stdout);
        if (cli) esp_http_client_cleanup(cli);
        free(buf);
        free(j);
        vTaskDeleteWithCaps(NULL);
        return;
    }

    esp_err_t err = esp_http_client_open(cli, 0);
    if (err != ESP_OK) {
        printf("@FETCH_ERR open=%d\n", (int)err);
        fflush(stdout);
        esp_http_client_cleanup(cli);
        free(buf);
        free(j);
        vTaskDeleteWithCaps(NULL);
        return;
    }

    int64_t clen = esp_http_client_fetch_headers(cli);
    int st = esp_http_client_get_status_code(cli);
    if (st != 200) {
        printf("@FETCH_ERR http=%d\n", st);
        fflush(stdout);
        esp_http_client_close(cli);
        esp_http_client_cleanup(cli);
        free(buf);
        free(j);
        vTaskDeleteWithCaps(NULL);
        return;
    }

    /* Ensure parent directories exist on SD card */
    {
        char dir[256];
        snprintf(dir, sizeof(dir), "%s", j->dst);
        for (char *p = dir + 1; *p; p++) {
            if (*p == '/') {
                *p = '\0';
                mkdir(dir, 0775);
                *p = '/';
            }
        }
    }

    char tmp[280];
    snprintf(tmp, sizeof(tmp), "%.250s.part", j->dst);
    FILE *fp = fopen(tmp, "wb");
    if (!fp) {
        printf("@FETCH_ERR fopen=%s\n", tmp);
        fflush(stdout);
        esp_http_client_close(cli);
        esp_http_client_cleanup(cli);
        free(buf);
        free(j);
        vTaskDeleteWithCaps(NULL);
        return;
    }

    size_t total = 0;
    bool ok = true;
    while (1) {
        int r = esp_http_client_read(cli, (char *)buf, (int)bsz);
        if (r < 0) { ok = false; break; }
        if (r == 0) break;
        if (fwrite(buf, 1, (size_t)r, fp) != (size_t)r) { ok = false; break; }
        total += (size_t)r;
    }
    if (ok && (ferror(fp) != 0 || fflush(fp) != 0)) ok = false;
    if (ok && fsync(fileno(fp)) != 0) ok = false;
    if (fclose(fp) != 0) ok = false;
    esp_http_client_close(cli);
    esp_http_client_cleanup(cli);
    free(buf);

    if (ok && (clen <= 0 || (int64_t)total == clen)) {
        /* Safe FATFS replacement: move existing file to .bak first so rename failure
         * restores the original and never destroys it before replacement succeeds. */
        struct stat st;
        bool had_orig = (stat(j->dst, &st) == 0);
        char bak[280];
        snprintf(bak, sizeof(bak), "%.250s.bak", j->dst);

        if (had_orig) {
            unlink(bak);
            if (rename(j->dst, bak) != 0) {
                unlink(tmp);
                printf("@FETCH_ERR backup\n");
                fflush(stdout);
                free(j);
                vTaskDeleteWithCaps(NULL);
                return;
            }
        }

        if (rename(tmp, j->dst) == 0) {
            if (had_orig) unlink(bak);
            printf("@FETCH_OK dst=%s bytes=%u\n", j->dst, (unsigned)total);
        } else {
            if (had_orig && rename(bak, j->dst) == 0) {
                unlink(tmp);
            }
            printf("@FETCH_ERR rename\n");
        }
    } else {
        unlink(tmp);
        printf("@FETCH_ERR trunc=%u/%lld\n", (unsigned)total, (long long)clen);
    }
    fflush(stdout);
    free(j);
    vTaskDeleteWithCaps(NULL);
}

static const char *reset_reason_str(esp_reset_reason_t r)
{
    switch (r) {
    case ESP_RST_POWERON:   return "POWERON";
    case ESP_RST_EXT:       return "EXT";
    case ESP_RST_SW:        return "SW";
    case ESP_RST_PANIC:     return "PANIC";
    case ESP_RST_INT_WDT:   return "INT_WDT";
    case ESP_RST_TASK_WDT:  return "TASK_WDT";
    case ESP_RST_WDT:       return "WDT";
    case ESP_RST_DEEPSLEEP: return "DEEPSLEEP";
    case ESP_RST_BROWNOUT:  return "BROWNOUT";
    case ESP_RST_SDIO:      return "SDIO";
    case ESP_RST_USB:       return "USB";
    case ESP_RST_JTAG:      return "JTAG";
    case ESP_RST_PWR_GLITCH:return "PWR_GLITCH";
    case ESP_RST_CPU_LOCKUP:return "CPU_LOCKUP";
    default:                return "UNKNOWN";
    }
}

static void handle_serial_cmd(const char *line)
{
    while (*line == ' ' || *line == '\t') line++;
    if (*line == '\0') return;

    if (strcasecmp(line, "ping") == 0) {
        printf("@PONG tick=%lu\n", (unsigned long)lv_tick_get());
    } else if (strcasecmp(line, "help") == 0) {
        printf("@HELP ping|stat|streams|stream <idx>|app <0..7>|key <name>|type <txt>|ota|reboot\n");
    } else if (strcasecmp(line, "stat") == 0) {
        bool lv_ok = bsp_display_lock(400);
        g3k_app_id_t app = ui_shell_current_app();
        uint32_t vfps = app_video_get_fps();
        bool vfs = app_video_is_fullscreen();
        bool vsig = app_video_has_signal();
        uint32_t jpg_us = 0, ppa_us = 0;
        app_video_get_timing(&jpg_us, &ppa_us);
        uint32_t vdrop = app_video_get_dropped();
        uint32_t vgap  = app_video_get_max_gap_ms();
        if (lv_ok) bsp_display_unlock();
        g3k_state_lock();
        g3k_battery_state_t bat = g3k_state_get()->battery;
        g3k_state_unlock();
        esp_reset_reason_t rr = esp_reset_reason();
        printf("@STAT lv=%s app=%d sram=%u psram=%u fps=%lu drop=%lu gap_ms=%lu fs=%d sig=%d jpg_us=%lu ppa_us=%lu bat=%d:%.2fV:%.0fmA:%d%%:chg%d rst=%d:%s tick=%lu\n",
               lv_ok ? "OK" : "LOCKED", (int)app,
               (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
               (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024),
               (unsigned long)vfps, (unsigned long)vdrop, (unsigned long)vgap, (int)vfs, (int)vsig,
               (unsigned long)jpg_us, (unsigned long)ppa_us,
               (int)bat.present, bat.voltage_v, bat.current_ma, bat.percent, (int)bat.charging,
               (int)rr, reset_reason_str(rr),
               (unsigned long)lv_tick_get());
    } else if (strcasecmp(line, "hosts") == 0) {
        g3k_state_lock();
        g3k_state_t *st = g3k_state_get();
        printf("@HOSTS count=%u\n", (unsigned)st->ssh_host_count);
        for (size_t i = 0; i < st->ssh_host_count; i++) {
            printf("@HOST %u name=\"%s\" host=\"%s\" port=%u user=\"%s\" has_pass=%d mode=%s\n",
                   (unsigned)i, st->ssh_hosts[i].name, st->ssh_hosts[i].host,
                   (unsigned)st->ssh_hosts[i].port, st->ssh_hosts[i].user,
                   st->ssh_hosts[i].pass[0] ? 1 : 0,
                   st->ssh_hosts[i].mode == G3K_SSH_MODE_REX ? "rex" : "ssh");
        }
        printf("@TELNET_HOSTS count=%u\n", (unsigned)st->telnet_host_count);
        for (size_t i = 0; i < st->telnet_host_count; i++) {
            printf("@TELNET_HOST %u name=\"%s\" host=\"%s\" port=%u\n",
                   (unsigned)i, st->telnet_hosts[i].name, st->telnet_hosts[i].host,
                   (unsigned)st->telnet_hosts[i].port);
        }
        g3k_state_unlock();
    } else if (strcasecmp(line, "term") == 0) {
        if (lvgl_port_lock(500)) {
            app_ssh_debug_dump();
            lvgl_port_unlock();
        } else {
            printf("@ERR lvgl_lock\n");
        }
    } else if (strcasecmp(line, "sshkey") == 0) {
        char priv[96] = {0}, pub[96] = {0};
        bool found = g3k_ssh_key_find_pair(priv, sizeof(priv), pub, sizeof(pub));
        printf("@SSHKEY found=%d priv=\"%s\" pub=\"%s\"\n", (int)found, priv, pub);
        if (found) {
            FILE *fp = fopen(priv, "rb");
            if (fp) {
                char hdr[64] = {0};
                fseek(fp, 0, SEEK_END);
                long fsz = ftell(fp);
                fseek(fp, 0, SEEK_SET);
                size_t rd = fread(hdr, 1, sizeof(hdr) - 1, fp);
                fclose(fp);
                for (size_t i = 0; i < rd; i++) if (hdr[i] == '\r' || hdr[i] == '\n') hdr[i] = '|';
                printf("@SSHKEY priv_sz=%ld hdr=\"%s\"\n", fsz, hdr);
            }
            mbedtls_pk_context pk;
            mbedtls_pk_init(&pk);
            int rc = mbedtls_pk_parse_keyfile(&pk, priv, NULL, cmd_rng_cb, NULL);
            printf("@SSHKEY mbedtls_parse rc=-0x%04X type=%d\n",
                   rc < 0 ? (unsigned)(-rc) : 0U, (int)mbedtls_pk_get_type(&pk));
            mbedtls_pk_free(&pk);
        }
    } else if (strcasecmp(line, "streams") == 0) {
        g3k_state_lock();
        g3k_state_t *st = g3k_state_get();
        printf("@STREAMS count=%u\n", (unsigned)st->stream_count);
        for (size_t i = 0; i < st->stream_count; i++) {
            printf("@STREAM %u name=\"%s\" url=\"%s\" codec=%u\n",
                   (unsigned)i, st->streams[i].name, st->streams[i].url, (unsigned)st->streams[i].codec);
        }
        g3k_state_unlock();
    } else if (strncasecmp(line, "ssh ", 4) == 0) {
        int idx = atoi(line + 4);
        if (bsp_display_lock(1000)) {
            app_ssh_set_next_launch(idx);
            ui_shell_open_app(G3K_APP_SSH);
            bsp_display_unlock();
            printf("@OK ssh=%d\n", idx);
        } else {
            printf("@ERR lvgl_locked\n");
        }
    } else if (strncasecmp(line, "telnet ", 7) == 0) {
        int idx = atoi(line + 7);
        if (bsp_display_lock(1000)) {
            app_telnet_set_next_launch(idx);
            ui_shell_open_app(G3K_APP_TELNET);
            bsp_display_unlock();
            printf("@OK telnet=%d\n", idx);
        } else {
            printf("@ERR lvgl_locked\n");
        }
    } else if (strncasecmp(line, "stream ", 7) == 0) {
        int idx = atoi(line + 7);
        if (bsp_display_lock(1000)) {
            app_video_set_next_launch(idx);
            ui_shell_open_app(G3K_APP_VIDEO);
            bsp_display_unlock();
            printf("@OK stream=%d\n", idx);
        } else {
            printf("@ERR lvgl_locked\n");
        }
    } else if (strncasecmp(line, "app ", 4) == 0) {
        int id = atoi(line + 4);
        if (((id >= 0 && id <= G3K_APP_TELNET && id != G3K_APP_UTILITY) || id == G3K_APP_SETTINGS) && bsp_display_lock(1000)) {
            ui_shell_open_app((g3k_app_id_t)id);
            bsp_display_unlock();
            printf("@OK app=%d\n", id);
        } else {
            printf("@ERR app\n");
        }
    } else if (strncasecmp(line, "fetch ", 6) == 0) {
        const char *p = line + 6;
        while (*p == ' ') p++;
        const char *sp = strchr(p, ' ');
        if (!sp) {
            printf("@ERR usage=fetch <url> <dst>\n");
        } else {
            sd_fetch_job_t *j = calloc(1, sizeof(sd_fetch_job_t));
            if (!j) {
                printf("@ERR nomem\n");
            } else {
                size_t ulen = (size_t)(sp - p);
                if (ulen >= sizeof(j->url)) ulen = sizeof(j->url) - 1;
                memcpy(j->url, p, ulen);
                const char *dst = sp + 1;
                while (*dst == ' ') dst++;
                snprintf(j->dst, sizeof(j->dst), "%s", dst);
                if (xTaskCreatePinnedToCoreWithCaps(sd_fetch_task, "g3k_fetch", 8192, j, 3, NULL, 1,
                                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) == pdPASS) {
                    printf("@OK fetching %s -> %s\n", j->url, j->dst);
                } else {
                    free(j);
                    printf("@ERR spawn\n");
                }
            }
        }
    } else if (strncasecmp(line, "ls ", 3) == 0) {
        const char *dir = line + 3;
        while (*dir == ' ') dir++;
        DIR *d = opendir(dir);
        if (!d) {
            printf("@ERR opendir=%s\n", dir);
        } else {
            struct dirent *ent;
            while ((ent = readdir(d)) != NULL) {
                if (ent->d_name[0] == '.') continue;
                char fp[320];
                snprintf(fp, sizeof(fp), "%.150s/%.150s", dir, ent->d_name);
                struct stat st;
                long sz = (stat(fp, &st) == 0) ? (long)st.st_size : -1;
                printf("@LS %s %ld\n", ent->d_name, sz);
            }
            closedir(d);
            printf("@LS_END\n");
        }
    } else if (strncasecmp(line, "key ", 4) == 0) {
        const char *spec = line + 4;
        while (*spec == ' ') spec++;
        if (send_named_key(spec)) printf("@OK key=%s\n", spec);
        else                      printf("@ERR key=%s\n", spec);
    } else if (strncasecmp(line, "type ", 5) == 0) {
        const char *txt = line + 5;
        int n = 0;
        for (; *txt; txt++) {
            uint8_t m = 0, h = 0;
            if (ascii_to_hid(*txt, &m, &h)) {
                hal_input_push_hid_key(m, h);
                n++;
            }
        }
        printf("@OK typed=%d\n", n);
    } else if (strncasecmp(line, "bt ", 3) == 0) {
        const char *sub = line + 3;
        while (*sub == ' ') sub++;
        if (strcasecmp(sub, "on") == 0) {
            esp_err_t e = hal_bt_set_enabled(true);
            printf("@OK bt=on err=%d\n", (int)e);
        } else if (strcasecmp(sub, "off") == 0) {
            esp_err_t e = hal_bt_set_enabled(false);
            printf("@OK bt=off err=%d\n", (int)e);
        } else if (strcasecmp(sub, "scan") == 0) {
            if (!hal_bt_is_enabled()) hal_bt_set_enabled(true);
            esp_err_t e = hal_bt_scan_start();
            printf("@OK bt=scan err=%d\n", (int)e);
        } else if (strcasecmp(sub, "list") == 0) {
            hal_bt_device_t devs[24];
            size_t n = hal_bt_get_devices(devs, 24);
            printf("@BTLIST count=%u\n", (unsigned)n);
            for (size_t i = 0; i < n; i++) {
                printf("@BTDEV %u mac=%02X:%02X:%02X:%02X:%02X:%02X at=%u rssi=%d hid=%d uart=%d name=\"%s\"\n",
                       (unsigned)i,
                       devs[i].addr[5], devs[i].addr[4], devs[i].addr[3],
                       devs[i].addr[2], devs[i].addr[1], devs[i].addr[0],
                       (unsigned)devs[i].addr_type, (int)devs[i].rssi,
                       (int)devs[i].has_hid, (int)devs[i].has_nus, devs[i].name);
            }
        } else if (strncasecmp(sub, "hid ", 4) == 0) {
            const char *arg = sub + 4;
            while (*arg == ' ') arg++;
            if (strchr(arg, ':')) {
                esp_err_t e = hal_bt_hid_connect_addr(arg, 0, "UR02");
                printf("@OK bt_hid mac=%s err=%d\n", arg, (int)e);
            } else {
                int idx = atoi(arg);
                hal_bt_device_t devs[24];
                size_t n = hal_bt_get_devices(devs, 24);
                if (idx >= 0 && (size_t)idx < n) {
                    esp_err_t e = hal_bt_hid_connect(&devs[idx]);
                    printf("@OK bt_hid idx=%d name=\"%s\" err=%d\n", idx, devs[idx].name, (int)e);
                } else {
                    printf("@ERR bt_hid idx\n");
                }
            }
        } else if (strcasecmp(sub, "unpair") == 0) {
            hal_bt_hid_unpair();
            printf("@OK bt=unpair\n");
        } else if (strcasecmp(sub, "ver") == 0) {
            hal_bt_hid_requery_ver();
            printf("@BTVER fw=%lu raw=\"%s\"\n",
                   (unsigned long)hal_bt_hid_fw_version(), hal_bt_hid_ver_raw());
        } else if (strcasecmp(sub, "stat") == 0) {
            g3k_state_lock();
            g3k_bt_state_t bt = g3k_state_get()->bt;
            char smac[24], snm[40];
            snprintf(smac, sizeof(smac), "%s", g3k_state_get()->settings.remote_ble_mac);
            snprintf(snm, sizeof(snm), "%s", g3k_state_get()->settings.remote_ble_name);
            g3k_state_unlock();
            printf("@BTSTAT en=%d scan=%d conn=%d hid=%d bat=%d fw=%lu raw=\"%s\" hid_name=\"%s\" hid_addr=\"%s\" saved=\"%s\"(%s)\n",
                   (int)bt.enabled, (int)bt.scanning, (int)bt.connected, (int)bt.hid_connected,
                   bt.hid_battery, (unsigned long)hal_bt_hid_fw_version(), hal_bt_hid_ver_raw(),
                   bt.hid_name, bt.hid_addr, snm, smac);
        } else {
            printf("@ERR bt\n");
        }
    } else if (strncasecmp(line, "pwr ", 4) == 0) {
        const char *m = line + 4;
        if (strcasecmp(m, "dim") == 0)        { hal_power_set_state(HAL_PWR_DIMMED); printf("@OK pwr=%d inh=%d\n", (int)hal_power_get_state(), (int)hal_power_is_idle_inhibited()); }
        else if (strcasecmp(m, "sleep") == 0) { hal_power_set_state(HAL_PWR_SLEEP);  printf("@OK pwr=%d inh=%d\n", (int)hal_power_get_state(), (int)hal_power_is_idle_inhibited()); }
        else if (strcasecmp(m, "wake") == 0)  { hal_power_note_activity();           printf("@OK pwr=%d inh=%d\n", (int)hal_power_get_state(), (int)hal_power_is_idle_inhibited()); }
        else                                  { printf("@ERR pwr\n"); }
    } else if (strcasecmp(line, "usb") == 0) {
        hal_usb_debug_dump();
        tusb_usbnet_debug_dump();
    } else if (strcasecmp(line, "usbnet") == 0) {
        tusb_usbnet_debug_dump();
    } else if (strcasecmp(line, "usbnet forget") == 0) {
        esp_err_t fe = tusb_usbnet_forget_pairing();
        printf("@USBNET forget=%s\n", esp_err_to_name(fe));
    } else if (strcasecmp(line, "usbnet reconn") == 0) {
        tusb_usbnet_reconnect();
        printf("@USBNET reconn=OK\n");
    } else if (strcasecmp(line, "ota") == 0) {
        printf("@OK entering Wi-Fi OTA stub\n");
        fflush(stdout);
        hal_ota_enter_stub();
    } else if (strcasecmp(line, "reboot") == 0) {
        printf("@OK rebooting\n");
        fflush(stdout);
        g3k_state_flush_sd();
        hal_system_restart(true);
    } else {
        printf("@ERR unknown=%s\n", line);
    }
    fflush(stdout);
}

static void launcher_cmd_task(void *arg)
{
    (void)arg;
    char line[384];
    size_t pos = 0;

    while (1) {
        int c = fgetc(stdin);
        if (c == EOF) {
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        if (c == '\r') continue;
        if (c == '\n') {
            line[pos] = '\0';
            pos = 0;
            handle_serial_cmd(line);
        } else if (pos + 1 < sizeof(line)) {
            line[pos++] = (char)c;
        } else {
            pos = 0;
        }
    }
}

esp_err_t hal_launcher_init(void)
{
    xTaskCreate(launcher_cmd_task, "g3k_cmd", 4096, NULL, 4, NULL);
    return ESP_OK;
}
