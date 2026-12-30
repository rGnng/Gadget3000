#include "app_net.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_sntp.h"
#include "esp_wifi.h"
#include "esp_wireguard.h"
#include "mdns.h"

#include "lwip/inet.h"
#include "lwip/ip4_addr.h"
#include "lwip/tcpip.h"

#define TAG "app_net"

#define WIFI_GOT_IP_BIT BIT0

static EventGroupHandle_t s_net_eg = NULL;
static SemaphoreHandle_t  s_st_mtx = NULL;
static app_net_status_t   s_st;
static app_cfg_t          s_cfg;
static bool               s_sntp_started = false;
static bool               s_sta_enabled  = false;
static bool               s_mdns_started = false;
static bool               s_ap_fallback  = false;
static bool               s_sta_connecting = false;
static esp_netif_t       *s_sta_netif    = NULL;

static void lock_st(void)   { if (s_st_mtx) xSemaphoreTake(s_st_mtx, portMAX_DELAY); }
static void unlock_st(void) { if (s_st_mtx) xSemaphoreGive(s_st_mtx); }

const char *app_net_wg_state_str(wg_state_t st)
{
    switch (st) {
    case WG_STATE_OFF:        return "OFF";
    case WG_STATE_WAIT_WIFI:  return "WAIT_WIFI";
    case WG_STATE_WAIT_TIME:  return "WAIT_NTP";
    case WG_STATE_CONNECTING: return "CONNECTING";
    case WG_STATE_UP:         return "UP";
    case WG_STATE_ERROR:      return "ERROR";
    default:                  return "?";
    }
}

void app_net_get_status(app_net_status_t *out)
{
    if (!out) return;
    lock_st();
    *out = s_st;
    unlock_st();

    out->time_synced = (time(NULL) > 1700000000);
    if (out->wifi_connected) {
        wifi_ap_record_t ap = {0};
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
            out->wifi_rssi = ap.rssi;
        }
    }
}

static void start_sntp_once(void)
{
    if (s_sntp_started) return;
    s_sntp_started = true;
    esp_sntp_setoperatingmode(SNTP_OPMODE_POLL);
    const char *primary = s_cfg.ntp_server[0] ? s_cfg.ntp_server : "pool.ntp.org";
    esp_sntp_setservername(0, primary);
    esp_sntp_setservername(1, "time.cloudflare.com");
    esp_sntp_setservername(2, "ntp.aliyun.com");
    esp_sntp_init();
    ESP_LOGI(TAG, "SNTP started (primary=%s)", primary);
}

static void start_mdns(const char *hostname)
{
    if (!hostname || !hostname[0]) hostname = "m5cam";
    if (!s_mdns_started) {
        esp_err_t err = mdns_init();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "mdns_init failed: %s", esp_err_to_name(err));
            return;
        }
        s_mdns_started = true;
        mdns_instance_name_set("M5Cam Stream");
        mdns_service_add("M5Cam Web", "_http", "_tcp", 80, NULL, 0);
        mdns_txt_item_t txt[] = { { "path", "/stream" } };
        mdns_service_add("M5Cam Stream", "_http", "_tcp", 81, txt, 1);
    }
    mdns_hostname_set(hostname);
    if (s_sta_netif) {
        esp_netif_set_hostname(s_sta_netif, hostname);
    }
    ESP_LOGI(TAG, "mDNS ready: http://%s.local/ (stream: http://%s.local:81/stream)", hostname, hostname);
}

esp_err_t app_net_set_hostname(const char *hostname)
{
    if (!hostname || !hostname[0]) return ESP_ERR_INVALID_ARG;
    strlcpy(s_cfg.hostname, hostname, sizeof(s_cfg.hostname));
    start_mdns(s_cfg.hostname);
    return ESP_OK;
}

static void start_softap(bool keep_sta)
{
    wifi_config_t ap = {0};
    lock_st();
    strlcpy((char *)ap.ap.ssid, s_st.ap_ssid, sizeof(ap.ap.ssid));
    unlock_st();
    ap.ap.ssid_len       = (uint8_t)strlen((char *)ap.ap.ssid);
    ap.ap.channel        = 1;
    ap.ap.max_connection = 4;
    ap.ap.authmode       = WIFI_AUTH_OPEN;

    esp_err_t err = esp_wifi_set_mode(keep_sta ? WIFI_MODE_APSTA : WIFI_MODE_AP);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_set_mode failed: %s", esp_err_to_name(err));
        return;
    }
    err = esp_wifi_set_config(WIFI_IF_AP, &ap);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_set_config(AP) failed: %s", esp_err_to_name(err));
        return;
    }

    lock_st();
    s_st.ap_active = true;
    unlock_st();
    ESP_LOGW(TAG, "SoftAP active: SSID=%s IP=192.168.4.1", (char *)ap.ap.ssid);
}

esp_err_t app_net_set_ap(bool enable)
{
    if (enable) {
        start_softap(s_sta_enabled);
        if (s_sta_enabled) {
            esp_wifi_connect();
        }
        return ESP_OK;
    } else {
        if (!s_sta_enabled) {
            ESP_LOGW(TAG, "No Wi-Fi STA configured; keeping AP active");
            return ESP_ERR_INVALID_STATE;
        }
        esp_err_t err = esp_wifi_set_mode(WIFI_MODE_STA);
        if (err == ESP_OK) {
            lock_st();
            s_st.ap_active = false;
            unlock_st();
            ESP_LOGI(TAG, "SoftAP disabled (STA-only mode)");
        }
        return err;
    }
}

esp_err_t app_net_set_wifi_sta(const char *ssid, const char *pass)
{
    if (!ssid || ssid[0] == '\0') {
        s_sta_enabled = false;
        esp_wifi_disconnect();
        start_softap(false);
        return ESP_OK;
    }

    s_sta_enabled = true;
    strlcpy(s_cfg.wifi_ssid, ssid, sizeof(s_cfg.wifi_ssid));
    strlcpy(s_cfg.wifi_pass, pass ? pass : "", sizeof(s_cfg.wifi_pass));
    bool keep_ap = false;
    lock_st();
    keep_ap = s_st.ap_active || s_cfg.ap_always;
    unlock_st();

    wifi_config_t sta = {0};
    strlcpy((char *)sta.sta.ssid, ssid, sizeof(sta.sta.ssid));
    if (pass) strlcpy((char *)sta.sta.password, pass, sizeof(sta.sta.password));
    sta.sta.threshold.authmode = (pass && pass[0]) ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;

    esp_wifi_disconnect();
    if (keep_ap) {
        start_softap(true);
    } else {
        ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    }
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &sta));
    s_sta_connecting = true;
    esp_err_t err = esp_wifi_connect();
    if (err != ESP_OK && err != ESP_ERR_WIFI_CONN) s_sta_connecting = false;
    ESP_LOGI(TAG, "Switching Wi-Fi STA to '%s' (ap=%d)", ssid, (int)keep_ap);
    return err;
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base == WIFI_EVENT) {
        if (id == WIFI_EVENT_STA_START) {
            if (s_sta_enabled) {
                s_sta_connecting = true;
                esp_wifi_connect();
            }
        } else if (id == WIFI_EVENT_STA_DISCONNECTED) {
            xEventGroupClearBits(s_net_eg, WIFI_GOT_IP_BIT);
            s_sta_connecting = false;
            lock_st();
            s_st.wifi_connected = false;
            s_st.wifi_ip[0] = '\0';
            unlock_st();
            if (s_sta_enabled) {
                ESP_LOGW(TAG, "Wi-Fi disconnected (watchdog will retry indefinitely)");
            }
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *ev = (ip_event_got_ip_t *)data;
        char ipbuf[16];
        snprintf(ipbuf, sizeof(ipbuf), IPSTR, IP2STR(&ev->ip_info.ip));
        ESP_LOGI(TAG, "Wi-Fi STA IP: %s", ipbuf);

        s_sta_connecting = false;
        lock_st();
        s_st.wifi_connected = true;
        strlcpy(s_st.wifi_ip, ipbuf, sizeof(s_st.wifi_ip));
        unlock_st();

        xEventGroupSetBits(s_net_eg, WIFI_GOT_IP_BIT);
        start_sntp_once();
    }
}

/* Parse "a.b.c.d/prefix" (or "a.b.c.d") into ip string, mask string, and prefix length. */
static bool parse_cidr(const char *in, char *ip_out, size_t ip_sz,
                       char *mask_out, size_t mask_sz, int default_prefix, int *prefix_out)
{
    if (!in || !in[0]) return false;
    while (*in == ' ' || *in == '\t') in++;

    char tmp[32];
    strlcpy(tmp, in, sizeof(tmp));
    /* Trim trailing whitespace */
    size_t len = strlen(tmp);
    while (len > 0 && (tmp[len - 1] == ' ' || tmp[len - 1] == '\t' || tmp[len - 1] == '\r' || tmp[len - 1] == '\n')) {
        tmp[--len] = '\0';
    }
    if (len == 0) return false;

    int prefix = default_prefix;
    char *slash = strchr(tmp, '/');
    if (slash) {
        *slash = '\0';
        prefix = atoi(slash + 1);
        if (prefix < 0 || prefix > 32) return false;
    }

    ip4_addr_t addr;
    if (!ip4addr_aton(tmp, &addr)) return false;

    uint32_t mask_host = (prefix == 0) ? 0U : (0xFFFFFFFFU << (32 - prefix));
    ip4_addr_t mask;
    mask.addr = htonl(mask_host);

    if (ip_out && ip_sz)     strlcpy(ip_out, tmp, ip_sz);
    if (mask_out && mask_sz) strlcpy(mask_out, ip4addr_ntoa(&mask), mask_sz);
    if (prefix_out)          *prefix_out = prefix;
    return true;
}

static bool ipv4_in_cidr(const char *ip_str, const char *net_str, const char *mask_str)
{
    ip4_addr_t a, n, m;
    if (!ip4addr_aton(ip_str, &a) || !ip4addr_aton(net_str, &n) || !ip4addr_aton(mask_str, &m)) {
        return false;
    }
    return ((a.addr & m.addr) == (n.addr & m.addr));
}

static void add_allowed_ips(wireguard_ctx_t *ctx, const char *allowed_csv)
{
    char copy[96];
    strlcpy(copy, (allowed_csv && allowed_csv[0]) ? allowed_csv : "0.0.0.0/0", sizeof(copy));

    int added = 0;
    char *saveptr = NULL;
    for (char *tok = strtok_r(copy, ",", &saveptr); tok != NULL; tok = strtok_r(NULL, ",", &saveptr)) {
        char net_ip[16], net_mask[16];
        if (parse_cidr(tok, net_ip, sizeof(net_ip), net_mask, sizeof(net_mask), 32, NULL)) {
            LOCK_TCPIP_CORE();
            esp_err_t err = esp_wireguard_add_allowed_ip(ctx, net_ip, net_mask);
            UNLOCK_TCPIP_CORE();
            if (err == ESP_OK) {
                added++;
            } else {
                ESP_LOGW(TAG, "add_allowed_ip(%s/%s) failed: %s", net_ip, net_mask, esp_err_to_name(err));
            }
        }
    }
    if (added == 0) {
        LOCK_TCPIP_CORE();
        esp_wireguard_add_allowed_ip(ctx, "0.0.0.0", "0.0.0.0");
        UNLOCK_TCPIP_CORE();
    }
}

static void set_wg_status(wg_state_t st, const char *err_msg)
{
    lock_st();
    s_st.wg_state = st;
    if (err_msg) {
        strlcpy(s_st.wg_err, err_msg, sizeof(s_st.wg_err));
    } else if (st == WG_STATE_UP || st == WG_STATE_OFF) {
        s_st.wg_err[0] = '\0';
    }
    unlock_st();
}

static void wg_task(void *arg)
{
    (void)arg;
    char local_ip[16] = {0};
    char local_mask[16] = {0};
    int  prefix = 24;

    if (!parse_cidr(s_cfg.wg_address, local_ip, sizeof(local_ip),
                    local_mask, sizeof(local_mask), 24, &prefix)) {
        ESP_LOGE(TAG, "Invalid WireGuard address: '%s'", s_cfg.wg_address);
        set_wg_status(WG_STATE_ERROR, "Invalid WG Address");
        vTaskDelete(NULL);
        return;
    }

    /* If user wrote /32 without WG default route, widen netif mask to matching allowed subnet (or /24)
     * so peers on the VPN subnet receive replies via wg0 while LAN still routes via Wi-Fi. */
    if (prefix == 32 && !s_cfg.wg_default_route) {
        bool found = false;
        char copy[96];
        strlcpy(copy, s_cfg.wg_allowed, sizeof(copy));
        char *sp = NULL;
        for (char *tok = strtok_r(copy, ",", &sp); tok != NULL; tok = strtok_r(NULL, ",", &sp)) {
            char nip[16], nmask[16];
            int np = 0;
            if (parse_cidr(tok, nip, sizeof(nip), nmask, sizeof(nmask), 32, &np) &&
                np >= 8 && np <= 30 && ipv4_in_cidr(local_ip, nip, nmask)) {
                strlcpy(local_mask, nmask, sizeof(local_mask));
                found = true;
                break;
            }
        }
        if (!found) {
            strlcpy(local_mask, "255.255.255.0", sizeof(local_mask));
        }
        ESP_LOGI(TAG, "WG /32 address -> netif mask %s for peer reachability", local_mask);
    }

    lock_st();
    strlcpy(s_st.wg_ip, local_ip, sizeof(s_st.wg_ip));
    unlock_st();

    if (strlen(s_cfg.wg_privkey) < 40 || strlen(s_cfg.wg_pubkey) < 40 || s_cfg.wg_endpoint[0] == '\0') {
        ESP_LOGE(TAG, "Incomplete WireGuard config");
        set_wg_status(WG_STATE_ERROR, "Missing key or endpoint");
        vTaskDelete(NULL);
        return;
    }

    static wireguard_config_t s_wg_cfg;
    wireguard_ctx_t wg_ctx = ESP_WIREGUARD_CONTEXT_DEFAULT();
    bool wg_active = false;
    bool def_set   = false;

    while (1) {
        /* 1. Wait for Wi-Fi IP */
        if ((xEventGroupGetBits(s_net_eg) & WIFI_GOT_IP_BIT) == 0) {
            if (wg_active) {
                LOCK_TCPIP_CORE();
                if (def_set) {
                    esp_wireguard_restore_default(&wg_ctx);
                    def_set = false;
                }
                esp_wireguard_disconnect(&wg_ctx);
                UNLOCK_TCPIP_CORE();
                wg_active = false;
            }
            set_wg_status(WG_STATE_WAIT_WIFI, NULL);
            xEventGroupWaitBits(s_net_eg, WIFI_GOT_IP_BIT, pdFALSE, pdTRUE, pdMS_TO_TICKS(1000));
            continue;
        }

        /* 2. Wait for SNTP time sync (TAI64N handshake timestamp) */
        time_t now = time(NULL);
        if (now < 1700000000) {
            set_wg_status(WG_STATE_WAIT_TIME, NULL);
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }
        lock_st();
        s_st.time_synced = true;
        unlock_st();

        /* 3. Bring up WireGuard if not active */
        if (!wg_active) {
            set_wg_status(WG_STATE_CONNECTING, NULL);

            s_wg_cfg = (wireguard_config_t)ESP_WIREGUARD_CONFIG_DEFAULT();
            s_wg_cfg.private_key          = s_cfg.wg_privkey;
            s_wg_cfg.public_key           = s_cfg.wg_pubkey;
            s_wg_cfg.preshared_key        = (s_cfg.wg_psk[0] != '\0') ? s_cfg.wg_psk : NULL;
            s_wg_cfg.address              = local_ip;
            s_wg_cfg.netmask              = local_mask;
            s_wg_cfg.endpoint             = s_cfg.wg_endpoint;
            s_wg_cfg.port                 = s_cfg.wg_port ? s_cfg.wg_port : 51820;
            s_wg_cfg.persistent_keepalive = s_cfg.wg_keepalive;

            memset(&wg_ctx, 0, sizeof(wg_ctx));

            LOCK_TCPIP_CORE();
            esp_err_t err = esp_wireguard_init(&s_wg_cfg, &wg_ctx);
            UNLOCK_TCPIP_CORE();
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "esp_wireguard_init failed: %s", esp_err_to_name(err));
                set_wg_status(WG_STATE_ERROR, "WG init failed");
                vTaskDelay(pdMS_TO_TICKS(5000));
                continue;
            }

            /* Connect (retry while DNS resolves) */
            for (int tries = 0; tries < 30; tries++) {
                if ((xEventGroupGetBits(s_net_eg) & WIFI_GOT_IP_BIT) == 0) {
                    err = ESP_FAIL;
                    break;
                }
                LOCK_TCPIP_CORE();
                err = esp_wireguard_connect(&wg_ctx);
                UNLOCK_TCPIP_CORE();
                if (err == ESP_OK) break;
                if (err == ESP_ERR_RETRY) {
                    vTaskDelay(pdMS_TO_TICKS(500));
                    continue;
                }
                break;
            }

            if (err != ESP_OK) {
                ESP_LOGE(TAG, "esp_wireguard_connect failed: %s", esp_err_to_name(err));
                LOCK_TCPIP_CORE();
                if (wg_ctx.netif) esp_wireguard_disconnect(&wg_ctx);
                UNLOCK_TCPIP_CORE();
                set_wg_status(WG_STATE_ERROR,
                              (err == ESP_ERR_INVALID_IP) ? "DNS resolve failed" : "Connect failed");
                vTaskDelay(pdMS_TO_TICKS(5000));
                continue;
            }

            add_allowed_ips(&wg_ctx, s_cfg.wg_allowed);
            wg_active = true;
            ESP_LOGI(TAG, "WireGuard started: local=%s/%s endpoint=%s:%u keepalive=%us",
                     local_ip, local_mask, s_cfg.wg_endpoint, (unsigned)s_wg_cfg.port,
                     (unsigned)s_wg_cfg.persistent_keepalive);
        }

        /* 4. Poll tunnel state */
        LOCK_TCPIP_CORE();
        esp_err_t up = esp_wireguard_peer_is_up(&wg_ctx);
        time_t hs = 0;
        esp_wireguard_latest_handshake(&wg_ctx, &hs);
        if (s_cfg.wg_default_route) {
            if (up == ESP_OK && !def_set) {
                esp_wireguard_set_default(&wg_ctx);
                def_set = true;
            } else if (up != ESP_OK && def_set) {
                esp_wireguard_restore_default(&wg_ctx);
                def_set = false;
            }
        }
        UNLOCK_TCPIP_CORE();

        lock_st();
        s_st.wg_last_handshake = hs;
        unlock_st();

        set_wg_status((up == ESP_OK) ? WG_STATE_UP : WG_STATE_CONNECTING, NULL);
        vTaskDelay(pdMS_TO_TICKS(2000));
    }
}

/* Infinite Wi-Fi STA reconnect watchdog + automatic SoftAP fallback & cleanup */
static void wifi_watchdog_task(void *arg)
{
    (void)arg;
    uint32_t down_sec = 0;

    while (1) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        if (!s_sta_enabled) {
            down_sec = 0;
            continue;
        }

        bool connected = ((xEventGroupGetBits(s_net_eg) & WIFI_GOT_IP_BIT) != 0);
        if (connected) {
            down_sec = 0;
            /* If fallback AP was auto-enabled during outage and user didn't want ap_always, turn it off */
            if (s_ap_fallback && !s_cfg.ap_always) {
                ESP_LOGI(TAG, "STA recovered; disabling temporary fallback SoftAP");
                s_ap_fallback = false;
                app_net_set_ap(false);
            }
            continue;
        }

        down_sec++;

        /* After 15s offline, enable fallback SoftAP (AP+STA) so Web UI at 192.168.4.1 stays reachable */
        bool ap_on = false;
        lock_st();
        ap_on = s_st.ap_active;
        unlock_st();
        if (down_sec == 15 && !ap_on) {
            ESP_LOGW(TAG, "STA connect timeout (15s), enabling fallback SoftAP while keeping infinite STA retries");
            s_ap_fallback = true;
            start_softap(true);
            s_sta_connecting = false;
        }

        /* Retry interval: every 3s in STA-only mode, every 5s when SoftAP is also active */
        uint32_t interval = ap_on ? 5 : 3;
        if (!s_sta_connecting && (down_sec % interval) == 0) {
            ESP_LOGI(TAG, "Retrying Wi-Fi STA '%s' (offline %us)...", s_cfg.wifi_ssid, (unsigned)down_sec);
            s_sta_connecting = true;
            esp_err_t err = esp_wifi_connect();
            if (err != ESP_OK && err != ESP_ERR_WIFI_CONN) {
                ESP_LOGW(TAG, "esp_wifi_connect returned %s", esp_err_to_name(err));
                s_sta_connecting = false;
            }
        }
    }
}

esp_err_t app_net_init(const app_cfg_t *cfg)
{
    if (!cfg) return ESP_ERR_INVALID_ARG;
    s_cfg = *cfg;
    s_net_eg = xEventGroupCreate();
    s_st_mtx = xSemaphoreCreateMutex();
    memset(&s_st, 0, sizeof(s_st));

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    s_sta_netif = esp_netif_create_default_wifi_sta();
    esp_netif_create_default_wifi_ap();
    if (s_sta_netif && s_cfg.hostname[0]) {
        esp_netif_set_hostname(s_sta_netif, s_cfg.hostname);
    }

    wifi_init_config_t wic = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&wic));

    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(s_st.ap_ssid, sizeof(s_st.ap_ssid), "M5Cam-%02X%02X", mac[4], mac[5]);

    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL));

    if (s_cfg.wifi_ssid[0] != '\0') {
        s_sta_enabled = true;
        wifi_config_t sta = {0};
        strlcpy((char *)sta.sta.ssid, s_cfg.wifi_ssid, sizeof(sta.sta.ssid));
        strlcpy((char *)sta.sta.password, s_cfg.wifi_pass, sizeof(sta.sta.password));
        sta.sta.threshold.authmode = (s_cfg.wifi_pass[0] != '\0') ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;

        ESP_ERROR_CHECK(esp_wifi_set_mode(s_cfg.ap_always ? WIFI_MODE_APSTA : WIFI_MODE_STA));
        ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &sta));
        if (s_cfg.ap_always) {
            wifi_config_t ap = {0};
            strlcpy((char *)ap.ap.ssid, s_st.ap_ssid, sizeof(ap.ap.ssid));
            ap.ap.ssid_len       = (uint8_t)strlen((char *)ap.ap.ssid);
            ap.ap.channel        = 1;
            ap.ap.max_connection = 4;
            ap.ap.authmode       = WIFI_AUTH_OPEN;
            ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap));
            lock_st();
            s_st.ap_active = true;
            unlock_st();
        }
        ESP_ERROR_CHECK(esp_wifi_start());
        ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
        ESP_LOGI(TAG, "Connecting Wi-Fi STA: '%s' (ap_always=%d)", s_cfg.wifi_ssid, (int)s_cfg.ap_always);
    } else {
        s_sta_enabled = false;
        ESP_ERROR_CHECK(esp_wifi_start());
        ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
        start_softap(false);
    }

    xTaskCreate(wifi_watchdog_task, "wifi_wd", 3072, NULL, 4, NULL);

    start_mdns(s_cfg.hostname);

    if (s_cfg.wg_enable) {
        xTaskCreate(wg_task, "wg_mgr", 6144, NULL, 5, NULL);
    } else {
        set_wg_status(WG_STATE_OFF, NULL);
    }

    return ESP_OK;
}
