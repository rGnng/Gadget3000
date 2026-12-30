#include "app_cli.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "driver/uart.h"
#include "esp_camera.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "nvs_flash.h"

#include "app_camera.h"
#include "app_config.h"
#include "app_net.h"

#define TAG "app_cli"
#define CLI_LINE_MAX 256

static int split_args(char *line, char *argv[], int max_args)
{
    int argc = 0;
    char *p = line;
    while (*p && argc < max_args) {
        while (*p && isspace((unsigned char)*p)) p++;
        if (!*p) break;
        if (*p == '"' || *p == '\'') {
            char q = *p++;
            argv[argc++] = p;
            while (*p && *p != q) p++;
            if (*p == q) *p++ = '\0';
        } else {
            argv[argc++] = p;
            while (*p && !isspace((unsigned char)*p)) p++;
            if (*p) *p++ = '\0';
        }
    }
    return argc;
}

static void print_help(void)
{
    printf("\n--- M5Cam Serial CLI ---\n");
    printf("  status | ip                    Show Wi-Fi, AP, WireGuard, Stream URLs\n");
    printf("  wifi <ssid> [password]         Save & connect Wi-Fi STA (quote spaces)\n");
    printf("  wifi clear                     Clear Wi-Fi credentials & enter AP mode\n");
    printf("  host <name>                    Set mDNS hostname (<name>.local)\n");
    printf("  ap on | off | always | auto    Control SoftAP (192.168.4.1)\n");
    printf("  wg status | on | off           Show or toggle WireGuard (on/off reboots)\n");
    printf("  wg set <addr> <priv> <pub> <endpoint> [port] [keepalive]\n");
    printf("  cam <qvga|vga|svga|360p|504p> [q] [fps] | cam test\n");
    printf("  osd on | off | rssi on|off | tz <h>  OSD, RSSI, timezone\n");
    printf("  led on | off                   Toggle status LED\n");
    printf("  ntp <server>                   Set NTP server & reboot\n");
    printf("  poweroff | off                 Power off (cut battery hold / deep sleep)\n");
    printf("  reboot                         Restart device\n");
    printf("  factory                        Erase all saved config & reboot\n");
    printf("  help                           Show this help\n\n");
}

static void print_status(void)
{
    app_cfg_t cfg;
    app_cfg_get(&cfg);
    app_net_status_t st;
    app_net_get_status(&st);

    printf("\n=== M5Cam Status ===\n");
    printf("Camera : %s (%s) fs=%u q=%u fps=%u hm=%d vf=%d osd=%d tz=%+d\n",
           app_camera_sensor_name(),
           app_camera_is_ready() ? "ready" : "err",
           (unsigned)cfg.cam_framesize, (unsigned)cfg.cam_quality,
           (unsigned)cfg.cam_fps_limit, (int)cfg.cam_hmirror, (int)cfg.cam_vflip,
           (int)cfg.cam_osd, (int)cfg.tz_offset);
    printf("Host   : %s.local (http://%s.local/ , http://%s.local:81/stream)\n",
           cfg.hostname, cfg.hostname, cfg.hostname);
    printf("Wi-Fi  : %s (saved SSID='%s')\n",
           st.wifi_connected ? "CONNECTED" : "DISCONNECTED",
           cfg.wifi_ssid[0] ? cfg.wifi_ssid : "(none)");
    if (st.wifi_connected) {
        printf("  STA IP : %s (RSSI %d dBm)\n", st.wifi_ip, (int)st.wifi_rssi);
        printf("  Web UI : http://%s/\n", st.wifi_ip);
        printf("  Stream : http://%s:81/stream\n", st.wifi_ip);
    }
    printf("SoftAP : %s (SSID='%s', always=%d)\n",
           st.ap_active ? "ACTIVE" : "OFF", st.ap_ssid, (int)cfg.ap_always);
    if (st.ap_active) {
        printf("  AP UI  : http://192.168.4.1/\n");
        printf("  Stream : http://192.168.4.1:81/stream\n");
    }
    printf("NTP    : %s (server='%s')\n", st.time_synced ? "synced" : "waiting", cfg.ntp_server);
    printf("WG     : %s (enable=%d addr='%s' ep='%s:%u' ka=%u def=%d)\n",
           app_net_wg_state_str(st.wg_state),
           (int)cfg.wg_enable, cfg.wg_address, cfg.wg_endpoint,
           (unsigned)cfg.wg_port, (unsigned)cfg.wg_keepalive, (int)cfg.wg_default_route);
    if (st.wg_ip[0]) {
        printf("  WG IP  : %s\n", st.wg_ip);
        printf("  Stream : http://%s:81/stream\n", st.wg_ip);
    }
    if (st.wg_last_handshake > 0) {
        time_t now = time(NULL);
        long age = (now > st.wg_last_handshake) ? (long)(now - st.wg_last_handshake) : 0;
        printf("  WG HS  : %lds ago\n", age);
    }
    if (st.wg_err[0]) {
        printf("  WG Err : %s\n", st.wg_err);
    }
    printf("====================\n");
}

static void handle_line(char *line)
{
    char *argv[10];
    int argc = split_args(line, argv, 10);
    if (argc == 0) return;

    const char *cmd = argv[0];

    if (strcmp(cmd, "help") == 0 || strcmp(cmd, "?") == 0) {
        print_help();
    } else if (strcmp(cmd, "status") == 0 || strcmp(cmd, "ip") == 0 || strcmp(cmd, "info") == 0) {
        print_status();
    } else if (strcmp(cmd, "wifi") == 0) {
        if (argc < 2) {
            printf("Usage: wifi <ssid> [password] | wifi clear\n");
            return;
        }
        app_cfg_t cfg;
        app_cfg_get(&cfg);
        if (argc == 2 && strcmp(argv[1], "clear") == 0) {
            cfg.wifi_ssid[0] = '\0';
            cfg.wifi_pass[0] = '\0';
            app_cfg_save(&cfg);
            app_net_set_wifi_sta("", "");
            printf("Wi-Fi cleared. SoftAP active at 192.168.4.1\n");
            return;
        }
        strlcpy(cfg.wifi_ssid, argv[1], sizeof(cfg.wifi_ssid));
        if (argc >= 3) {
            strlcpy(cfg.wifi_pass, argv[2], sizeof(cfg.wifi_pass));
        } else {
            cfg.wifi_pass[0] = '\0';
        }
        app_cfg_save(&cfg);
        app_net_set_wifi_sta(cfg.wifi_ssid, cfg.wifi_pass);
        printf("Saved & connecting to Wi-Fi SSID='%s'...\n", cfg.wifi_ssid);
    } else if (strcmp(cmd, "host") == 0 || strcmp(cmd, "hostname") == 0) {
        if (argc < 2) {
            app_cfg_t cfg;
            app_cfg_get(&cfg);
            printf("Hostname: %s.local (Usage: host <name>)\n", cfg.hostname);
            return;
        }
        app_cfg_t cfg;
        app_cfg_get(&cfg);
        strlcpy(cfg.hostname, argv[1], sizeof(cfg.hostname));
        app_cfg_save(&cfg);
        app_cfg_get(&cfg); /* read sanitized hostname */
        app_net_set_hostname(cfg.hostname);
        printf("Hostname set to %s.local\n", cfg.hostname);
    } else if (strcmp(cmd, "ap") == 0) {
        if (argc < 2) {
            printf("Usage: ap on | off | always | auto\n");
            return;
        }
        if (strcmp(argv[1], "on") == 0) {
            app_net_set_ap(true);
            printf("SoftAP enabled (192.168.4.1)\n");
        } else if (strcmp(argv[1], "off") == 0) {
            if (app_net_set_ap(false) == ESP_OK) {
                printf("SoftAP disabled\n");
            } else {
                printf("Cannot disable AP while Wi-Fi STA is unconfigured\n");
            }
        } else if (strcmp(argv[1], "always") == 0) {
            app_cfg_t cfg;
            app_cfg_get(&cfg);
            cfg.ap_always = true;
            app_cfg_save(&cfg);
            app_net_set_ap(true);
            printf("SoftAP set to ALWAYS ON (saved)\n");
        } else if (strcmp(argv[1], "auto") == 0) {
            app_cfg_t cfg;
            app_cfg_get(&cfg);
            cfg.ap_always = false;
            app_cfg_save(&cfg);
            printf("SoftAP set to AUTO fallback (saved)\n");
        } else {
            printf("Usage: ap on | off | always | auto\n");
        }
    } else if (strcmp(cmd, "wg") == 0) {
        if (argc < 2 || strcmp(argv[1], "status") == 0) {
            print_status();
            return;
        }
        app_cfg_t cfg;
        app_cfg_get(&cfg);
        if (strcmp(argv[1], "on") == 0) {
            cfg.wg_enable = true;
            app_cfg_save(&cfg);
            printf("WireGuard enabled. Rebooting...\n");
            vTaskDelay(pdMS_TO_TICKS(300));
            esp_restart();
        } else if (strcmp(argv[1], "off") == 0) {
            cfg.wg_enable = false;
            app_cfg_save(&cfg);
            printf("WireGuard disabled. Rebooting...\n");
            vTaskDelay(pdMS_TO_TICKS(300));
            esp_restart();
        } else if (strcmp(argv[1], "set") == 0) {
            if (argc < 6) {
                printf("Usage: wg set <addr/cidr> <privkey> <peer_pubkey> <endpoint> [port] [keepalive]\n");
                return;
            }
            cfg.wg_enable = true;
            strlcpy(cfg.wg_address, argv[2], sizeof(cfg.wg_address));
            strlcpy(cfg.wg_privkey, argv[3], sizeof(cfg.wg_privkey));
            strlcpy(cfg.wg_pubkey, argv[4], sizeof(cfg.wg_pubkey));
            strlcpy(cfg.wg_endpoint, argv[5], sizeof(cfg.wg_endpoint));
            if (argc >= 7) cfg.wg_port = (uint16_t)atoi(argv[6]);
            if (argc >= 8) cfg.wg_keepalive = (uint16_t)atoi(argv[7]);
            app_cfg_save(&cfg);
            printf("WireGuard saved & enabled. Rebooting...\n");
            vTaskDelay(pdMS_TO_TICKS(300));
            esp_restart();
        } else {
            printf("Usage: wg status | on | off | set <addr> <priv> <pub> <endpoint> [port] [ka]\n");
        }
    } else if (strcmp(cmd, "cam") == 0) {
        if (argc < 2) {
            printf("Usage: cam <qvga|vga|svga|360p|504p> [quality] [fps] | cam test\n");
            return;
        }
        if (strcasecmp(argv[1], "test") == 0) {
            if (!app_camera_is_ready()) {
                printf("Camera not ready\n");
                return;
            }
            for (int i = 0; i < 3; i++) {
                int64_t t0 = esp_timer_get_time();
                camera_fb_t *fb = esp_camera_fb_get();
                int64_t dt = (esp_timer_get_time() - t0) / 1000;
                if (!fb) {
                    printf("  frame %d: CAPTURE FAILED\n", i);
                } else {
                    bool soi = (fb->len >= 2 && fb->buf[0] == 0xFF && fb->buf[1] == 0xD8);
                    bool eoi = (fb->len >= 2 && fb->buf[fb->len - 2] == 0xFF && fb->buf[fb->len - 1] == 0xD9);
                    printf("  frame %d: %ux%u %u bytes (%lld ms) JPEG=%s\n",
                           i, (unsigned)fb->width, (unsigned)fb->height, (unsigned)fb->len,
                           (long long)dt, (soi && eoi) ? "OK" : "BAD");
                    esp_camera_fb_return(fb);
                }
            }
            return;
        }
        app_cfg_t cfg;
        app_cfg_get(&cfg);
        if      (strcasecmp(argv[1], "qvga") == 0) cfg.cam_framesize = 0;
        else if (strcasecmp(argv[1], "vga")  == 0) cfg.cam_framesize = 1;
        else if (strcasecmp(argv[1], "svga") == 0) cfg.cam_framesize = 2;
        else if (strcasecmp(argv[1], "360p") == 0 || strcasecmp(argv[1], "nhd") == 0) cfg.cam_framesize = 3;
        else if (strcasecmp(argv[1], "504p") == 0 || strcasecmp(argv[1], "qhd") == 0) cfg.cam_framesize = 4;
        else { printf("Unknown framesize: %s\n", argv[1]); return; }
        if (argc >= 3) cfg.cam_quality   = (uint8_t)atoi(argv[2]);
        if (argc >= 4) cfg.cam_fps_limit = (uint8_t)atoi(argv[3]);
        app_cfg_save(&cfg);
        app_camera_apply_cfg(&cfg);
        printf("Camera updated & saved (fs=%u q=%u fps=%u)\n",
               (unsigned)cfg.cam_framesize, (unsigned)cfg.cam_quality, (unsigned)cfg.cam_fps_limit);
    } else if (strcmp(cmd, "osd") == 0) {
        if (argc < 2) {
            printf("Usage: osd on | off | tz <hours>\n");
            return;
        }
        app_cfg_t cfg;
        app_cfg_get(&cfg);
        if (strcmp(argv[1], "on") == 0) {
            cfg.cam_osd = true;
            app_cfg_save(&cfg);
            printf("Timestamp OSD enabled\n");
        } else if (strcmp(argv[1], "off") == 0) {
            cfg.cam_osd = false;
            app_cfg_save(&cfg);
            printf("Timestamp OSD disabled\n");
        } else if (strcmp(argv[1], "rssi") == 0 && argc >= 3) {
            cfg.cam_rssi = (strcmp(argv[2], "on") == 0 || strcmp(argv[2], "1") == 0);
            app_cfg_save(&cfg);
            printf("OSD RSSI %s\n", cfg.cam_rssi ? "ON" : "OFF");
        } else if (strcmp(argv[1], "tz") == 0 && argc >= 3) {
            cfg.tz_offset = (int8_t)atoi(argv[2]);
            app_cfg_save(&cfg);
            printf("Timezone offset set to UTC%+d\n", (int)cfg.tz_offset);
        } else {
            printf("Usage: osd on | off | tz <hours>\n");
        }
    } else if (strcmp(cmd, "led") == 0) {
        if (argc < 2) {
            printf("Usage: led on | off\n");
            return;
        }
        app_cfg_t cfg;
        app_cfg_get(&cfg);
        cfg.led_enable = (strcmp(argv[1], "on") == 0 || strcmp(argv[1], "1") == 0);
        app_cfg_save(&cfg);
        app_board_set_led(cfg.led_enable);
        printf("LED %s\n", cfg.led_enable ? "ON" : "OFF");
    } else if (strcmp(cmd, "ntp") == 0) {
        if (argc < 2) {
            app_cfg_t cfg;
            app_cfg_get(&cfg);
            printf("NTP server: %s (Usage: ntp <host_or_ip>)\n", cfg.ntp_server);
            return;
        }
        app_cfg_t cfg;
        app_cfg_get(&cfg);
        strlcpy(cfg.ntp_server, argv[1], sizeof(cfg.ntp_server));
        app_cfg_save(&cfg);
        printf("NTP server set to '%s'. Rebooting...\n", cfg.ntp_server);
        vTaskDelay(pdMS_TO_TICKS(300));
        esp_restart();
    } else if (strcmp(cmd, "poweroff") == 0 || strcmp(cmd, "off") == 0) {
        printf("Powering off...\n");
        fflush(stdout);
        vTaskDelay(pdMS_TO_TICKS(100));
        app_board_power_off();
    } else if (strcmp(cmd, "reboot") == 0) {
        printf("Rebooting...\n");
        vTaskDelay(pdMS_TO_TICKS(200));
        esp_restart();
    } else if (strcmp(cmd, "factory") == 0) {
        printf("Erasing NVS & rebooting...\n");
        nvs_flash_erase();
        vTaskDelay(pdMS_TO_TICKS(200));
        esp_restart();
    } else {
        printf("Unknown command '%s'. Type 'help'.\n", cmd);
    }
}

static void cli_task(void *arg)
{
    (void)arg;
    esp_err_t err = uart_driver_install(UART_NUM_0, 512, 0, 0, NULL, 0);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "uart_driver_install failed: %s", esp_err_to_name(err));
        vTaskDelete(NULL);
        return;
    }

    vTaskDelay(pdMS_TO_TICKS(500));
    printf("\nM5Cam CLI ready. Type 'help' or 'status'.\n> ");
    fflush(stdout);

    char line[CLI_LINE_MAX];
    size_t pos = 0;
    uint8_t prev = 0;

    while (1) {
        uint8_t ch = 0;
        int n = uart_read_bytes(UART_NUM_0, &ch, 1, pdMS_TO_TICKS(200));
        if (n <= 0) continue;

        if (ch == '\n' && prev == '\r') {
            prev = ch;
            continue;
        }
        prev = ch;

        if (ch == '\r' || ch == '\n') {
            printf("\n");
            if (pos > 0) {
                line[pos] = '\0';
                handle_line(line);
                pos = 0;
            }
            printf("> ");
            fflush(stdout);
        } else if (ch == '\b' || ch == 0x7F) {
            if (pos > 0) {
                pos--;
                printf("\b \b");
                fflush(stdout);
            }
        } else if (ch >= 0x20 && ch < 0x7F) {
            if (pos + 1 < sizeof(line)) {
                line[pos++] = (char)ch;
                putchar((int)ch);
                fflush(stdout);
            }
        }
    }
}

void app_cli_start(void)
{
    xTaskCreate(cli_task, "cli", 4096, NULL, 3, NULL);
}
