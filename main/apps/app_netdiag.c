#include "apps/app_netdiag.h"
#include "core/fonts.h"
#include "core/theme.h"
#include "core/sys_state.h"
#include "core/nextcloud.h"
#include "ui/ui_shell.h"
#include "hal/hal_audio.h"
#include "hal/hal_input.h"
#include "hal/hal_sdcard.h"
#include "app_config.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"

/* ==================== TOOL DEFINITIONS ==================== */
typedef enum {
    TOOL_INFO = 0,
    TOOL_PING,
    TOOL_NSLOOKUP,
    TOOL_TRACEROUTE,
    TOOL_PORTSCAN,
    TOOL_HTTP,
    TOOL_LANSCAN,
    TOOL_COUNT,
} netdiag_tool_t;

static const struct {
    const char *num;
    const char *name;
    const char *slug;
    bool        needs_target;
} k_tools[TOOL_COUNT] = {
    { "1", "Net Info",   "info",       false },
    { "2", "Ping",       "ping",       true  },
    { "3", "NSLookup",   "nslookup",   true  },
    { "4", "Traceroute", "traceroute", true  },
    { "5", "Port Scan",  "portscan",   true  },
    { "6", "HTTP Probe", "http",       true  },
    { "7", "LAN Scan",   "lanscan",    false },
};

/* ==================== LOG RING & STATE ==================== */
#define LOG_MAX_LINES 256
#define LOG_LINE_LEN  112
#define LOG_SLOTS     18

typedef enum {
    LC_TEXT = 0,
    LC_MUTED,
    LC_DIM,
    LC_OK,
    LC_WARN,
    LC_ERR,
} log_col_t;

typedef struct {
    char    text[LOG_LINE_LEN];
    uint8_t col;
} log_line_t;

typedef struct {
    netdiag_tool_t tool;
    char           target[128];
    uint32_t       gen;
    volatile bool  cancel;
    bool           used_caps;
} netdiag_job_t;

static SemaphoreHandle_t s_log_mtx     = NULL;
static log_line_t       *s_lines       = NULL;
static int               s_line_n      = 0;
static int               s_scroll      = 0;
static bool              s_auto_follow = true;
static volatile uint32_t s_log_gen     = 0;
static uint32_t          s_drawn_gen   = 0;

static volatile bool     s_running     = false;
static uint32_t          s_active_gen  = 0;
static netdiag_job_t    *s_active_job  = NULL;
static int               s_worker_cnt  = 0;
static char              s_status[24]  = "IDLE";
static uint8_t           s_status_col  = LC_DIM;

static netdiag_tool_t    s_tool       = TOOL_INFO;
static bool              s_editing    = false;
static char              s_targets[TOOL_COUNT][128];
static char              s_edit_buf[128];
static bool              s_targets_inited = false;

/* LVGL widgets */
static lv_obj_t   *s_root           = NULL;
static lv_obj_t   *s_tool_rows[TOOL_COUNT];
static lv_obj_t   *s_tool_nums[TOOL_COUNT];
static lv_obj_t   *s_tool_lbls[TOOL_COUNT];
static lv_obj_t   *s_link_lbl       = NULL;
static lv_obj_t   *s_target_bar     = NULL;
static lv_obj_t   *s_target_prompt  = NULL;
static lv_obj_t   *s_target_lbl     = NULL;
static lv_obj_t   *s_status_lbl     = NULL;
static lv_obj_t   *s_log_vp         = NULL;
static lv_timer_t *s_poll_tmr       = NULL;
static int         s_vis_slots      = LOG_SLOTS;

/* ==================== LOGGING HELPERS ==================== */
static void log_clear(void)
{
    if (!s_log_mtx) return;
    xSemaphoreTake(s_log_mtx, portMAX_DELAY);
    s_line_n      = 0;
    s_scroll      = 0;
    s_auto_follow = true;
    s_log_gen++;
    xSemaphoreGive(s_log_mtx);
}

static void log_append_locked(log_col_t col, const char *tmp)
{
    if (!s_lines) return;
    if (s_line_n >= LOG_MAX_LINES) {
        memmove(&s_lines[0], &s_lines[1], (LOG_MAX_LINES - 1) * sizeof(log_line_t));
        s_line_n = LOG_MAX_LINES - 1;
    }
    snprintf(s_lines[s_line_n].text, LOG_LINE_LEN, "%s", tmp);
    s_lines[s_line_n].col = (uint8_t)col;
    s_line_n++;
    s_log_gen++;
}

static void log_add(log_col_t col, const char *fmt, ...)
{
    if (!s_log_mtx) return;
    char tmp[LOG_LINE_LEN];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);

    xSemaphoreTake(s_log_mtx, portMAX_DELAY);
    log_append_locked(col, tmp);
    xSemaphoreGive(s_log_mtx);
}

static void job_log_add(const netdiag_job_t *job, log_col_t col, const char *fmt, ...)
{
    if (!s_log_mtx || !job || job->cancel) return;
    char tmp[LOG_LINE_LEN];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);

    xSemaphoreTake(s_log_mtx, portMAX_DELAY);
    if (!job->cancel && job->gen == s_active_gen && s_lines) {
        log_append_locked(col, tmp);
    }
    xSemaphoreGive(s_log_mtx);
}

static void set_status(const char *txt, log_col_t col)
{
    if (!s_log_mtx) return;
    xSemaphoreTake(s_log_mtx, portMAX_DELAY);
    snprintf(s_status, sizeof(s_status), "%s", txt ? txt : "");
    s_status_col = (uint8_t)col;
    s_log_gen++;
    xSemaphoreGive(s_log_mtx);
}

static void job_set_status(const netdiag_job_t *job, const char *txt, log_col_t col)
{
    if (!s_log_mtx || !job || job->cancel) return;
    xSemaphoreTake(s_log_mtx, portMAX_DELAY);
    if (!job->cancel && job->gen == s_active_gen) {
        snprintf(s_status, sizeof(s_status), "%s", txt ? txt : "");
        s_status_col = (uint8_t)col;
        s_log_gen++;
    }
    xSemaphoreGive(s_log_mtx);
}

static lv_color_t col_from_kind(uint8_t kind)
{
    switch (kind) {
    case LC_OK:    return G3K_COL_SUCCESS;
    case LC_WARN:  return G3K_COL_WARN;
    case LC_ERR:   return G3K_COL_DANGER;
    case LC_MUTED: return G3K_COL_TEXT_MUTED;
    case LC_DIM:   return G3K_COL_TEXT_DIM;
    default:       return G3K_COL_TEXT;
    }
}

/* ==================== NETWORK HELPERS ==================== */
static uint16_t rfc1071_chksum(const void *data, size_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    uint32_t sum = 0;
    while (len > 1) {
        sum += ((uint32_t)p[0] << 8) | p[1];
        p += 2;
        len -= 2;
    }
    if (len == 1) {
        sum += ((uint32_t)p[0] << 8);
    }
    while (sum >> 16) {
        sum = (sum & 0xFFFF) + (sum >> 16);
    }
    return (uint16_t)(~sum);
}

static bool resolve_ipv4(const char *host, struct in_addr *out_ip, char *ip_str, size_t ip_sz)
{
    if (!host || !host[0]) return false;
    struct in_addr a;
    if (inet_pton(AF_INET, host, &a) == 1) {
        *out_ip = a;
        if (ip_str) inet_ntop(AF_INET, &a, ip_str, (socklen_t)ip_sz);
        return true;
    }
    struct addrinfo hints = {0};
    hints.ai_family   = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo *res = NULL;
    if (getaddrinfo(host, NULL, &hints, &res) != 0 || !res) {
        return false;
    }
    struct sockaddr_in *sin = (struct sockaddr_in *)res->ai_addr;
    *out_ip = sin->sin_addr;
    if (ip_str) inet_ntop(AF_INET, &sin->sin_addr, ip_str, (socklen_t)ip_sz);
    freeaddrinfo(res);
    return true;
}

static bool get_wifi_net_info(esp_netif_ip_info_t *ip_out, esp_netif_dns_info_t *dns1, esp_netif_dns_info_t *dns2)
{
    esp_netif_t *netif = NULL;
    g3k_state_lock();
    bool usb_up = g3k_state_get()->usb_net.connected;
    g3k_state_unlock();
    if (usb_up) {
        netif = esp_netif_get_handle_from_ifkey("USB_NET");
    }
    if (!netif) {
        netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    }
    if (!netif) return false;
    if (ip_out) {
        memset(ip_out, 0, sizeof(*ip_out));
        if (esp_netif_get_ip_info(netif, ip_out) != ESP_OK) return false;
    }
    if (dns1) {
        memset(dns1, 0, sizeof(*dns1));
        esp_netif_get_dns_info(netif, ESP_NETIF_DNS_MAIN, dns1);
    }
    if (dns2) {
        memset(dns2, 0, sizeof(*dns2));
        esp_netif_get_dns_info(netif, ESP_NETIF_DNS_BACKUP, dns2);
    }
    return true;
}

/* Single ICMP Echo probe; returns 0=EchoReply, 1=TimeExceeded, -1=Timeout/Err */
static int icmp_probe_once(const netdiag_job_t *job, int sock, struct in_addr dst, uint16_t id,
                           uint16_t seq, int ttl, int timeout_ms, struct in_addr *from_ip,
                           uint8_t *reply_ttl, float *rtt_ms)
{
    if (ttl > 0) {
        setsockopt(sock, IPPROTO_IP, IP_TTL, &ttl, sizeof(ttl));
    }

    uint8_t pkt[40];
    memset(pkt, 0, sizeof(pkt));
    pkt[0] = 8; /* ICMP Echo Request */
    pkt[1] = 0;
    pkt[4] = (uint8_t)(id >> 8);
    pkt[5] = (uint8_t)(id & 0xFF);
    pkt[6] = (uint8_t)(seq >> 8);
    pkt[7] = (uint8_t)(seq & 0xFF);
    for (size_t i = 8; i < sizeof(pkt); i++) pkt[i] = (uint8_t)(0x20 + i);
    uint16_t ck = rfc1071_chksum(pkt, sizeof(pkt));
    pkt[2] = (uint8_t)(ck >> 8);
    pkt[3] = (uint8_t)(ck & 0xFF);

    struct sockaddr_in to = {0};
    to.sin_family = AF_INET;
    to.sin_addr   = dst;

    int64_t t0 = esp_timer_get_time();
    if (sendto(sock, pkt, sizeof(pkt), 0, (struct sockaddr *)&to, sizeof(to)) < 0) {
        return -1;
    }

    uint8_t rx[128];
    int64_t deadline = t0 + (int64_t)timeout_ms * 1000LL;

    while (!job->cancel) {
        int64_t rem_us = deadline - esp_timer_get_time();
        if (rem_us <= 0) return -1;
        if (rem_us > 200000LL) rem_us = 200000LL; /* Check s_cancel every 200ms */

        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(sock, &rfds);
        struct timeval tv = { .tv_sec = 0, .tv_usec = (suseconds_t)rem_us };
        int sel = select(sock + 1, &rfds, NULL, NULL, &tv);
        if (sel <= 0) continue;

        struct sockaddr_in src = {0};
        socklen_t slen = sizeof(src);
        ssize_t n = recvfrom(sock, rx, sizeof(rx), 0, (struct sockaddr *)&src, &slen);
        if (n < 28) continue;

        int ihl = (rx[0] & 0x0F) * 4;
        if (ihl < 20 || n < ihl + 8) continue;
        uint8_t itype = rx[ihl];

        if (itype == 0) {
            /* Echo Reply */
            uint16_t rid  = ((uint16_t)rx[ihl + 4] << 8) | rx[ihl + 5];
            uint16_t rseq = ((uint16_t)rx[ihl + 6] << 8) | rx[ihl + 7];
            if (rid == id && rseq == seq) {
                if (from_ip)   *from_ip   = src.sin_addr;
                if (reply_ttl) *reply_ttl = rx[8];
                if (rtt_ms)    *rtt_ms    = (float)(esp_timer_get_time() - t0) / 1000.0f;
                return 0;
            }
        } else if (itype == 11 || itype == 3) {
            /* Time Exceeded or Dest Unreachable: embedded orig IP + 8 bytes ICMP */
            int emb = ihl + 8;
            if (n >= emb + 28) {
                int eihl = (rx[emb] & 0x0F) * 4;
                if (eihl >= 20 && n >= emb + eihl + 8) {
                    uint16_t rid  = ((uint16_t)rx[emb + eihl + 4] << 8) | rx[emb + eihl + 5];
                    uint16_t rseq = ((uint16_t)rx[emb + eihl + 6] << 8) | rx[emb + eihl + 7];
                    if (rid == id && rseq == seq) {
                        if (from_ip)   *from_ip   = src.sin_addr;
                        if (reply_ttl) *reply_ttl = rx[8];
                        if (rtt_ms)    *rtt_ms    = (float)(esp_timer_get_time() - t0) / 1000.0f;
                        return (itype == 11) ? 1 : 2;
                    }
                }
            }
        }
    }
    return -1;
}

/* ==================== TOOL 1: NET INFO ==================== */
static void run_net_info(const netdiag_job_t *job)
{
    g3k_state_lock();
    g3k_wifi_state_t w = g3k_state_get()->wifi;
    g3k_usb_net_state_t u = g3k_state_get()->usb_net;
    g3k_state_unlock();

    job_log_add(job, LC_TEXT, "=== INTERFACE & LINK ===");
    if (u.connected) {
        job_log_add(job, LC_OK,   "USB        : %s (Primary)",
                    u.kind == G3K_USB_NET_IPHONE ? "iPhone USB Tethering" : "USB CDC-ECM");
        if (u.mac_str[0]) job_log_add(job, LC_MUTED, "MAC        : %s", u.mac_str);
        job_log_add(job, LC_MUTED, "Wi-Fi      : Paused (USB Priority)");
    } else {
        if (u.attached) {
            job_log_add(job, LC_WARN, "USB        : %s", u.status_msg[0] ? u.status_msg : "Attached");
        }
        job_log_add(job, LC_MUTED, "Wi-Fi      : %s", w.enabled ? (w.connected ? "Connected" : "Enabled (Offline)") : "Off");

        wifi_ap_record_t ap = {0};
        if (w.connected && esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
            job_log_add(job, LC_TEXT,  "SSID       : %.32s", (const char *)ap.ssid);
            job_log_add(job, LC_MUTED, "BSSID      : %02X:%02X:%02X:%02X:%02X:%02X  |  Ch %u  |  %d dBm",
                        ap.bssid[0], ap.bssid[1], ap.bssid[2], ap.bssid[3], ap.bssid[4], ap.bssid[5],
                        (unsigned)ap.primary, (int)ap.rssi);
        } else if (w.ssid[0]) {
            job_log_add(job, LC_MUTED, "SSID       : %s", w.ssid);
        }

        uint8_t mac[6] = {0};
        if (esp_wifi_get_mac(WIFI_IF_STA, mac) == ESP_OK) {
            job_log_add(job, LC_MUTED, "MAC        : %02X:%02X:%02X:%02X:%02X:%02X",
                        mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
        }
    }

    esp_netif_ip_info_t ip = {0};
    esp_netif_dns_info_t d1 = {0}, d2 = {0};
    if (get_wifi_net_info(&ip, &d1, &d2) && ip.ip.addr != 0) {
        char s_ip[20], s_nm[20], s_gw[20], s_d1[20], s_d2[20];
        snprintf(s_ip, sizeof(s_ip), IPSTR, IP2STR(&ip.ip));
        snprintf(s_nm, sizeof(s_nm), IPSTR, IP2STR(&ip.netmask));
        snprintf(s_gw, sizeof(s_gw), IPSTR, IP2STR(&ip.gw));
        snprintf(s_d1, sizeof(s_d1), IPSTR, IP2STR(&d1.ip.u_addr.ip4));
        snprintf(s_d2, sizeof(s_d2), IPSTR, IP2STR(&d2.ip.u_addr.ip4));
        job_log_add(job, LC_TEXT,  "IPv4       : %s", s_ip);
        job_log_add(job, LC_MUTED, "Netmask    : %s", s_nm);
        job_log_add(job, LC_TEXT,  "Gateway    : %s", s_gw);
        job_log_add(job, LC_MUTED, "DNS        : %s%s%s",
                    d1.ip.u_addr.ip4.addr ? s_d1 : "-",
                    d2.ip.u_addr.ip4.addr ? " | " : "",
                    d2.ip.u_addr.ip4.addr ? s_d2 : "");

        job_log_add(job, LC_DIM, "");
        job_log_add(job, LC_TEXT, "=== QUICK HEALTH CHECK ===");

        int sock = socket(AF_INET, SOCK_RAW, IPPROTO_ICMP);
        if (sock >= 0) {
            struct in_addr from = {0};
            uint8_t rttl = 0;
            float rtt = 0;
            uint16_t id = (uint16_t)(esp_timer_get_time() & 0xFFFF);

            struct in_addr gw_addr = { .s_addr = ip.gw.addr };
            if (gw_addr.s_addr != 0 && !job->cancel) {
                int r = icmp_probe_once(job, sock, gw_addr, id, 1, 64, 1000, &from, &rttl, &rtt);
                if (r == 0) job_log_add(job, LC_OK,  "Gateway (%s)  OK  |  %.1f ms  ttl=%u", s_gw, rtt, (unsigned)rttl);
                else        job_log_add(job, LC_ERR, "Gateway (%s)  TIMEOUT", s_gw);
            }

            struct in_addr pub = {0};
            inet_pton(AF_INET, "1.1.1.1", &pub);
            if (!job->cancel) {
                int r = icmp_probe_once(job, sock, pub, id, 2, 64, 1500, &from, &rttl, &rtt);
                if (r == 0) job_log_add(job, LC_OK,  "Internet (1.1.1.1) OK  |  %.1f ms  ttl=%u", rtt, (unsigned)rttl);
                else        job_log_add(job, LC_ERR, "Internet (1.1.1.1) TIMEOUT");
            }
            close(sock);
        }

        if (!job->cancel) {
            int64_t dt0 = esp_timer_get_time();
            struct in_addr test_ip = {0};
            char tip[20] = "";
            bool ok = resolve_ipv4("cloudflare.com", &test_ip, tip, sizeof(tip));
            float dms = (float)(esp_timer_get_time() - dt0) / 1000.0f;
            if (ok) job_log_add(job, LC_OK,  "DNS (cloudflare.com) OK  |  %s  (%.1f ms)", tip, dms);
            else    job_log_add(job, LC_ERR, "DNS (cloudflare.com) FAILED");
        }
    } else {
        job_log_add(job, LC_WARN, "No IPv4 address assigned.");
    }
}

/* ==================== TOOL 2: ICMP PING ==================== */
static void run_ping(const netdiag_job_t *job)
{
    const char *target = job->target;
    if (!target || !target[0]) { job_log_add(job, LC_ERR, "No target specified."); return; }

    struct in_addr dst = {0};
    char ip_str[20] = "";
    job_log_add(job, LC_MUTED, "Resolving %s...", target);
    if (!resolve_ipv4(target, &dst, ip_str, sizeof(ip_str))) {
        job_log_add(job, LC_ERR, "Cannot resolve host: %s", target);
        return;
    }

    int sock = socket(AF_INET, SOCK_RAW, IPPROTO_ICMP);
    if (sock < 0) {
        job_log_add(job, LC_ERR, "Raw ICMP socket failed (errno=%d)", errno);
        return;
    }

    const int count = 8;
    uint16_t id = (uint16_t)(esp_timer_get_time() & 0xFFFF);
    job_log_add(job, LC_TEXT, "PING %s (%s): 40 data bytes, %d packets", target, ip_str, count);

    int sent = 0, recv_n = 0;
    float rtt_min = 1e9f, rtt_max = 0.0f, rtt_sum = 0.0f;

    for (int seq = 1; seq <= count && !job->cancel; seq++) {
        sent++;
        struct in_addr from = {0};
        uint8_t rttl = 0;
        float rtt = 0;
        int rc = icmp_probe_once(job, sock, dst, id, (uint16_t)seq, 64, 1500, &from, &rttl, &rtt);
        if (rc == 0) {
            char fip[20];
            inet_ntop(AF_INET, &from, fip, sizeof(fip));
            job_log_add(job, LC_OK, "40 bytes from %s: icmp_seq=%d ttl=%u time=%.1f ms",
                        fip, seq, (unsigned)rttl, rtt);
            recv_n++;
            if (rtt < rtt_min) rtt_min = rtt;
            if (rtt > rtt_max) rtt_max = rtt;
            rtt_sum += rtt;
        } else if (!job->cancel) {
            job_log_add(job, LC_ERR, "Request timeout for icmp_seq=%d", seq);
        }

        for (int w = 0; w < 8 && seq < count && !job->cancel; w++) {
            vTaskDelay(pdMS_TO_TICKS(100));
        }
    }

    close(sock);
    job_log_add(job, LC_DIM, "");
    int loss = sent > 0 ? ((sent - recv_n) * 100) / sent : 0;
    job_log_add(job, LC_TEXT, "--- %s ping statistics ---", target);
    job_log_add(job, recv_n > 0 ? LC_MUTED : LC_ERR, "%d transmitted, %d received, %d%% packet loss",
                sent, recv_n, loss);
    if (recv_n > 0) {
        job_log_add(job, LC_MUTED, "rtt min/avg/max = %.1f / %.1f / %.1f ms",
                    rtt_min, rtt_sum / (float)recv_n, rtt_max);
    }
}

/* ==================== TOOL 3: RFC 1035 DNS NSLOOKUP ==================== */
static int dns_encode_name(const char *host, uint8_t *out, size_t max_len)
{
    size_t pos = 0;
    const char *p = host;
    while (*p) {
        while (*p == '.') p++;
        if (!*p) break;
        const char *dot = strchr(p, '.');
        size_t llen = dot ? (size_t)(dot - p) : strlen(p);
        if (llen == 0 || llen > 63 || pos + 1 + llen + 1 >= max_len) return -1;
        out[pos++] = (uint8_t)llen;
        memcpy(out + pos, p, llen);
        pos += llen;
        p = dot ? (dot + 1) : (p + llen);
    }
    if (pos + 1 > max_len) return -1;
    out[pos++] = 0;
    return (int)pos;
}

/* Safely decode DNS compressed name; returns bytes consumed at orig offset, or -1 */
static int dns_decode_name(const uint8_t *msg, size_t mlen, size_t off, char *out, size_t out_sz)
{
    size_t cur = off;
    size_t opos = 0;
    int consumed = -1;
    int hops = 0;

    while (cur < mlen && hops < 16) {
        uint8_t len = msg[cur];
        if (len == 0) {
            if (consumed < 0) consumed = (int)(cur - off + 1);
            break;
        }
        if ((len & 0xC0) == 0xC0) {
            if (cur + 1 >= mlen) return -1;
            if (consumed < 0) consumed = (int)(cur - off + 2);
            cur = ((size_t)(len & 0x3F) << 8) | msg[cur + 1];
            hops++;
            continue;
        }
        cur++;
        if (cur + len > mlen) return -1;
        if (opos > 0 && opos + 1 < out_sz) out[opos++] = '.';
        for (uint8_t i = 0; i < len && opos + 1 < out_sz; i++) {
            char ch = (char)msg[cur + i];
            out[opos++] = (ch >= 0x20 && ch < 0x7F) ? ch : '?';
        }
        cur += len;
    }
    out[opos] = '\0';
    return consumed > 0 ? consumed : -1;
}

static int dns_query_type(const netdiag_job_t *job, struct in_addr dns_srv, const char *qname,
                          uint16_t qtype, const char *type_lbl, float *out_ms)
{
    uint8_t req[256];
    memset(req, 0, sizeof(req));
    uint16_t tid = (uint16_t)((esp_timer_get_time() ^ (qtype * 131)) & 0xFFFF);
    req[0] = (uint8_t)(tid >> 8);
    req[1] = (uint8_t)(tid & 0xFF);
    req[2] = 0x01; /* Standard query, RD=1 */
    req[5] = 0x01; /* QDCOUNT=1 */

    int nlen = dns_encode_name(qname, req + 12, sizeof(req) - 16);
    if (nlen < 0) return -1;
    size_t qlen = 12 + (size_t)nlen;
    req[qlen++] = (uint8_t)(qtype >> 8);
    req[qlen++] = (uint8_t)(qtype & 0xFF);
    req[qlen++] = 0x00;
    req[qlen++] = 0x01; /* IN */

    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) return -1;

    struct sockaddr_in to = {0};
    to.sin_family = AF_INET;
    to.sin_port   = htons(53);
    to.sin_addr   = dns_srv;

    int64_t t0 = esp_timer_get_time();
    if (sendto(sock, req, qlen, 0, (struct sockaddr *)&to, sizeof(to)) < 0) {
        close(sock);
        return -1;
    }

    uint8_t *rx = heap_caps_malloc(1024, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!rx) rx = malloc(1024);
    if (!rx) { close(sock); return -1; }

    ssize_t rlen = -1;
    int64_t deadline = t0 + 2000000LL;
    while (!job->cancel) {
        int64_t rem = deadline - esp_timer_get_time();
        if (rem <= 0) break;
        if (rem > 200000LL) rem = 200000LL;
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(sock, &rfds);
        struct timeval tv = { .tv_sec = 0, .tv_usec = (suseconds_t)rem };
        if (select(sock + 1, &rfds, NULL, NULL, &tv) > 0) {
            rlen = recv(sock, rx, 1024, 0);
            if (rlen >= 12 && rx[0] == req[0] && rx[1] == req[1]) break;
            rlen = -1;
        }
    }
    close(sock);

    if (out_ms) *out_ms = (float)(esp_timer_get_time() - t0) / 1000.0f;
    if (rlen < 12) { free(rx); return -1; }

    uint8_t rcode  = rx[3] & 0x0F;
    uint16_t qdcnt = ((uint16_t)rx[4] << 8) | rx[5];
    uint16_t ancnt = ((uint16_t)rx[6] << 8) | rx[7];

    if (rcode == 3) {
        free(rx);
        return -2; /* NXDOMAIN */
    }
    if (rcode != 0) {
        free(rx);
        return -3;
    }

    size_t off = 12;
    char tmp_name[128];
    for (uint16_t i = 0; i < qdcnt; i++) {
        int c = dns_decode_name(rx, (size_t)rlen, off, tmp_name, sizeof(tmp_name));
        if (c < 0 || off + (size_t)c + 4 > (size_t)rlen) { free(rx); return 0; }
        off += (size_t)c + 4;
    }

    int printed = 0;
    for (uint16_t i = 0; i < ancnt && off < (size_t)rlen; i++) {
        int c = dns_decode_name(rx, (size_t)rlen, off, tmp_name, sizeof(tmp_name));
        if (c < 0 || off + (size_t)c + 10 > (size_t)rlen) break;
        off += (size_t)c;

        uint16_t rtype = ((uint16_t)rx[off] << 8) | rx[off + 1];
        uint32_t ttl   = ((uint32_t)rx[off + 4] << 24) | ((uint32_t)rx[off + 5] << 16) |
                         ((uint32_t)rx[off + 6] << 8)  | rx[off + 7];
        uint16_t rdlen = ((uint16_t)rx[off + 8] << 8) | rx[off + 9];
        off += 10;
        if (off + rdlen > (size_t)rlen) break;

        if (rtype == 1 && rdlen == 4) {
            char ip[20];
            inet_ntop(AF_INET, rx + off, ip, sizeof(ip));
            job_log_add(job, LC_OK, "%-6s %s  (TTL %lus)", "A", ip, (unsigned long)ttl);
            printed++;
        } else if (rtype == 28 && rdlen == 16) {
            char ip6[48];
            inet_ntop(AF_INET6, rx + off, ip6, sizeof(ip6));
            job_log_add(job, LC_OK, "%-6s %s  (TTL %lus)", "AAAA", ip6, (unsigned long)ttl);
            printed++;
        } else if (rtype == 5 || rtype == 2 || rtype == 12) {
            char val[96] = "";
            dns_decode_name(rx, (size_t)rlen, off, val, sizeof(val));
            const char *tl = (rtype == 5) ? "CNAME" : (rtype == 2 ? "NS" : "PTR");
            job_log_add(job, rtype == 5 ? LC_MUTED : LC_OK, "%-6s %.72s  (TTL %lus)",
                        tl, val, (unsigned long)ttl);
            printed++;
        } else if (rtype == 15 && rdlen > 2) {
            uint16_t prio = ((uint16_t)rx[off] << 8) | rx[off + 1];
            char val[96] = "";
            dns_decode_name(rx, (size_t)rlen, off + 2, val, sizeof(val));
            job_log_add(job, LC_OK, "%-6s [%u] %.64s  (TTL %lus)", "MX", (unsigned)prio, val, (unsigned long)ttl);
            printed++;
        } else if (rtype == 16 && rdlen >= 1) {
            char txt[84] = "";
            size_t tpos = 0, p = off, end = off + rdlen;
            while (p < end && tpos + 1 < sizeof(txt)) {
                uint8_t slen = rx[p++];
                for (uint8_t k = 0; k < slen && p < end && tpos + 1 < sizeof(txt); k++, p++) {
                    char ch = (char)rx[p];
                    txt[tpos++] = (ch >= 0x20 && ch < 0x7F) ? ch : '.';
                }
            }
            txt[tpos] = '\0';
            job_log_add(job, LC_MUTED, "%-6s \"%s\"", "TXT", txt);
            printed++;
        } else if (type_lbl) {
            job_log_add(job, LC_DIM, "%-6s (%u bytes)", type_lbl, (unsigned)rdlen);
        }
        off += rdlen;
    }

    free(rx);
    return printed;
}

static void run_nslookup(const netdiag_job_t *job)
{
    const char *target = job->target;
    if (!target || !target[0]) { job_log_add(job, LC_ERR, "No domain or IP specified."); return; }

    /* Pick active DHCP DNS, fallback to 1.1.1.1 */
    struct in_addr dns_srv = {0};
    esp_netif_dns_info_t d1 = {0};
    if (get_wifi_net_info(NULL, &d1, NULL) && d1.ip.u_addr.ip4.addr != 0) {
        dns_srv.s_addr = d1.ip.u_addr.ip4.addr;
    } else {
        inet_pton(AF_INET, "1.1.1.1", &dns_srv);
    }
    char dns_str[20];
    inet_ntop(AF_INET, &dns_srv, dns_str, sizeof(dns_str));
    job_log_add(job, LC_TEXT, "DNS Server : %s:53", dns_str);

    /* Reverse PTR lookup if target is an IPv4 address */
    struct in_addr ip_in = {0};
    if (inet_pton(AF_INET, target, &ip_in) == 1) {
        const uint8_t *b = (const uint8_t *)&ip_in.s_addr;
        char rev[64];
        snprintf(rev, sizeof(rev), "%u.%u.%u.%u.in-addr.arpa", b[3], b[2], b[1], b[0]);
        job_log_add(job, LC_MUTED, "Reverse PTR: %s", rev);
        job_log_add(job, LC_DIM, "");
        float qms = 0;
        int n = dns_query_type(job, dns_srv, rev, 12, "PTR", &qms);
        if (n > 0)        job_log_add(job, LC_MUTED, "Query time : %.1f ms", qms);
        else if (n == -2) job_log_add(job, LC_WARN,  "NXDOMAIN (no PTR record)  |  %.1f ms", qms);
        else if (n == 0)  job_log_add(job, LC_WARN,  "No PTR record  |  %.1f ms", qms);
        else              job_log_add(job, LC_ERR,   "DNS query timeout");
        return;
    }

    job_log_add(job, LC_TEXT, "Query      : %s", target);
    job_log_add(job, LC_DIM, "");

    static const struct { uint16_t type; const char *lbl; } k_q[] = {
        { 1,  "A"    },
        { 28, "AAAA" },
        { 15, "MX"   },
        { 2,  "NS"   },
        { 16, "TXT"  },
    };

    int total = 0;
    float first_ms = 0;
    for (size_t i = 0; i < sizeof(k_q) / sizeof(k_q[0]) && !job->cancel; i++) {
        float qms = 0;
        int n = dns_query_type(job, dns_srv, target, k_q[i].type, k_q[i].lbl, &qms);
        if (i == 0) first_ms = qms;
        if (n == -2) {
            job_log_add(job, LC_ERR, "NXDOMAIN: %s does not exist  (%.1f ms)", target, qms);
            return;
        }
        if (n == -1 && i == 0 && !job->cancel) {
            job_log_add(job, LC_WARN, "Primary DNS %s timed out; retrying via 1.1.1.1...", dns_str);
            inet_pton(AF_INET, "1.1.1.1", &dns_srv);
            n = dns_query_type(job, dns_srv, target, k_q[i].type, k_q[i].lbl, &qms);
            first_ms = qms;
            if (n < 0) {
                job_log_add(job, LC_ERR, "DNS lookup failed (no response)");
                return;
            }
        }
        if (n > 0) total += n;
    }

    job_log_add(job, LC_DIM, "");
    if (total > 0) job_log_add(job, LC_MUTED, "%d record(s) returned  |  A latency %.1f ms", total, first_ms);
    else           job_log_add(job, LC_WARN,  "No records found for %s", target);
}

/* ==================== TOOL 4: TRACEROUTE ==================== */
static void run_traceroute(const netdiag_job_t *job)
{
    const char *target = job->target;
    if (!target || !target[0]) { job_log_add(job, LC_ERR, "No target specified."); return; }

    struct in_addr dst = {0};
    char ip_str[20] = "";
    job_log_add(job, LC_MUTED, "Resolving %s...", target);
    if (!resolve_ipv4(target, &dst, ip_str, sizeof(ip_str))) {
        job_log_add(job, LC_ERR, "Cannot resolve host: %s", target);
        return;
    }

    int sock = socket(AF_INET, SOCK_RAW, IPPROTO_ICMP);
    if (sock < 0) {
        job_log_add(job, LC_ERR, "Raw ICMP socket failed (errno=%d)", errno);
        return;
    }

    const int max_hops = 20;
    uint16_t id = (uint16_t)(esp_timer_get_time() & 0xFFFF);
    job_log_add(job, LC_TEXT, "traceroute to %s (%s), %d hops max (ICMP)", target, ip_str, max_hops);

    bool reached = false;
    uint16_t seq = 1;

    for (int hop = 1; hop <= max_hops && !job->cancel && !reached; hop++) {
        struct in_addr hop_ip = {0};
        bool got_any = false;
        char rtt_buf[48] = "";
        size_t rpos = 0;

        for (int p = 0; p < 2 && !job->cancel; p++) {
            struct in_addr from = {0};
            uint8_t rttl = 0;
            float rtt = 0;
            int rc = icmp_probe_once(job, sock, dst, id, seq++, hop, 1000, &from, &rttl, &rtt);
            if (rc >= 0) {
                hop_ip = from;
                got_any = true;
                rpos += (size_t)snprintf(rtt_buf + rpos, sizeof(rtt_buf) - rpos,
                                         "%s%.1f ms", rpos ? "  " : "", rtt);
                if (rc == 0 || from.s_addr == dst.s_addr) {
                    reached = true;
                }
            } else {
                rpos += (size_t)snprintf(rtt_buf + rpos, sizeof(rtt_buf) - rpos,
                                         "%s*", rpos ? "  " : "");
            }
        }

        if (got_any) {
            char hip[20];
            inet_ntop(AF_INET, &hop_ip, hip, sizeof(hip));
            job_log_add(job, reached ? LC_OK : LC_TEXT, "%2d  %-16s  %s%s",
                        hop, hip, rtt_buf, reached ? "  [DEST]" : "");
        } else if (!job->cancel) {
            job_log_add(job, LC_DIM, "%2d  *                 *  *", hop);
        }
    }

    close(sock);
    if (!job->cancel) {
        job_log_add(job, LC_DIM, "");
        job_log_add(job, reached ? LC_OK : LC_WARN, reached ? "Destination reached." : "Max hops reached without final reply.");
    }
}

/* ==================== TOOL 5: TCP PORT SCAN ==================== */
static const char *port_svc_name(uint16_t p)
{
    switch (p) {
    case 21:   return "ftp";
    case 22:   return "ssh";
    case 23:   return "telnet";
    case 25:   return "smtp";
    case 53:   return "dns";
    case 80:   return "http";
    case 110:  return "pop3";
    case 143:  return "imap";
    case 443:  return "https";
    case 445:  return "smb";
    case 554:  return "rtsp";
    case 1883: return "mqtt";
    case 3306: return "mysql";
    case 3389: return "rdp";
    case 5432: return "postgres";
    case 5900: return "vnc";
    case 6379: return "redis";
    case 8080: return "http-alt";
    case 8443: return "https-alt";
    case 9000: return "app";
    default:   return "";
    }
}

static void grab_banner(int sock, char *out, size_t sz)
{
    out[0] = '\0';
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(sock, &rfds);
    struct timeval tv = { .tv_sec = 0, .tv_usec = 180000 };
    if (select(sock + 1, &rfds, NULL, NULL, &tv) <= 0) return;
    char buf[64];
    ssize_t n = recv(sock, buf, sizeof(buf) - 1, 0);
    if (n <= 0) return;
    size_t o = 0;
    for (ssize_t i = 0; i < n && o + 1 < sz; i++) {
        if (buf[i] == '\r' || buf[i] == '\n') break;
        out[o++] = (buf[i] >= 0x20 && buf[i] < 0x7F) ? buf[i] : '.';
    }
    out[o] = '\0';
}

static void run_portscan(const netdiag_job_t *job)
{
    const char *target = job->target;
    if (!target || !target[0]) { job_log_add(job, LC_ERR, "No target specified."); return; }

    char host[96] = "";
    uint16_t ports[256];
    int port_n = 0;

    const char *colon = strchr(target, ':');
    if (colon) {
        size_t hlen = (size_t)(colon - target);
        if (hlen >= sizeof(host)) hlen = sizeof(host) - 1;
        memcpy(host, target, hlen);
        host[hlen] = '\0';
        int p1 = 0, p2 = 0;
        if (sscanf(colon + 1, "%d-%d", &p1, &p2) == 2 && p1 > 0 && p2 >= p1 && p2 <= 65535) {
            if (p2 - p1 + 1 > 256) p2 = p1 + 255;
            for (int p = p1; p <= p2; p++) ports[port_n++] = (uint16_t)p;
        } else if (sscanf(colon + 1, "%d", &p1) == 1 && p1 > 0 && p1 <= 65535) {
            ports[port_n++] = (uint16_t)p1;
        }
    } else {
        snprintf(host, sizeof(host), "%.95s", target);
    }

    if (port_n == 0) {
        static const uint16_t k_common[] = {
            21, 22, 23, 25, 53, 80, 110, 143, 443, 445,
            554, 1883, 3306, 3389, 5432, 5900, 6379, 8080, 8443, 9000
        };
        port_n = (int)(sizeof(k_common) / sizeof(k_common[0]));
        memcpy(ports, k_common, sizeof(k_common));
    }

    struct in_addr dst = {0};
    char ip_str[20] = "";
    job_log_add(job, LC_MUTED, "Resolving %s...", host);
    if (!resolve_ipv4(host, &dst, ip_str, sizeof(ip_str))) {
        job_log_add(job, LC_ERR, "Cannot resolve host: %s", host);
        return;
    }

    job_log_add(job, LC_TEXT, "Scanning %s (%s)  |  %d TCP port(s)", host, ip_str, port_n);
    int64_t t_all = esp_timer_get_time();
    int open_cnt = 0;

    /* Parallel non-blocking batches of 8 sockets */
    enum { BATCH = 8 };
    for (int base = 0; base < port_n && !job->cancel; base += BATCH) {
        int bcnt = port_n - base;
        if (bcnt > BATCH) bcnt = BATCH;

        int socks[BATCH];
        int64_t t0s[BATCH];
        bool done[BATCH];
        int maxfd = -1;

        for (int i = 0; i < bcnt; i++) {
            socks[i] = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            done[i]  = (socks[i] < 0);
            t0s[i]   = esp_timer_get_time();
            if (socks[i] < 0) continue;

            int flags = fcntl(socks[i], F_GETFL, 0);
            fcntl(socks[i], F_SETFL, flags | O_NONBLOCK);

            struct sockaddr_in sin = {0};
            sin.sin_family = AF_INET;
            sin.sin_port   = htons(ports[base + i]);
            sin.sin_addr   = dst;

            int rc = connect(socks[i], (struct sockaddr *)&sin, sizeof(sin));
            if (rc == 0) {
                char ban[40] = "";
                grab_banner(socks[i], ban, sizeof(ban));
                const char *svc = port_svc_name(ports[base + i]);
                job_log_add(job, LC_OK, "  %-5u/tcp  OPEN   %-9s  0.1 ms%s%s",
                            (unsigned)ports[base + i], svc, ban[0] ? "  | " : "", ban);
                open_cnt++;
                close(socks[i]);
                socks[i] = -1;
                done[i] = true;
            } else if (errno != EINPROGRESS) {
                close(socks[i]);
                socks[i] = -1;
                done[i] = true;
            } else if (socks[i] > maxfd) {
                maxfd = socks[i];
            }
        }

        int64_t deadline = esp_timer_get_time() + 450000LL;
        while (!job->cancel) {
            fd_set wfds;
            FD_ZERO(&wfds);
            int pending = 0;
            maxfd = -1;
            for (int i = 0; i < bcnt; i++) {
                if (!done[i] && socks[i] >= 0) {
                    FD_SET(socks[i], &wfds);
                    if (socks[i] > maxfd) maxfd = socks[i];
                    pending++;
                }
            }
            if (pending == 0) break;
            int64_t rem = deadline - esp_timer_get_time();
            if (rem <= 0) break;
            if (rem > 150000LL) rem = 150000LL;

            struct timeval tv = { .tv_sec = 0, .tv_usec = (suseconds_t)rem };
            int sel = select(maxfd + 1, NULL, &wfds, NULL, &tv);
            if (sel <= 0) continue;

            for (int i = 0; i < bcnt; i++) {
                if (!done[i] && socks[i] >= 0 && FD_ISSET(socks[i], &wfds)) {
                    int so_err = 0;
                    socklen_t elen = sizeof(so_err);
                    getsockopt(socks[i], SOL_SOCKET, SO_ERROR, &so_err, &elen);
                    if (so_err == 0) {
                        float ms = (float)(esp_timer_get_time() - t0s[i]) / 1000.0f;
                        char ban[40] = "";
                        grab_banner(socks[i], ban, sizeof(ban));
                        const char *svc = port_svc_name(ports[base + i]);
                        job_log_add(job, LC_OK, "  %-5u/tcp  OPEN   %-9s  %.1f ms%s%s",
                                    (unsigned)ports[base + i], svc, ms, ban[0] ? "  | " : "", ban);
                        open_cnt++;
                    }
                    close(socks[i]);
                    socks[i] = -1;
                    done[i] = true;
                }
            }
        }

        for (int i = 0; i < bcnt; i++) {
            if (socks[i] >= 0) close(socks[i]);
        }
    }

    float dur = (float)(esp_timer_get_time() - t_all) / 1000000.0f;
    job_log_add(job, LC_DIM, "");
    job_log_add(job, open_cnt > 0 ? LC_TEXT : LC_WARN,
                "Scan finished: %d open / %d tested in %.2f s", open_cnt, port_n, dur);
}

/* ==================== TOOL 6: HTTP / TLS PROBE ==================== */
typedef struct {
    char server[64];
    char ctype[64];
    char loc[80];
    int  hdr_cnt;
} http_probe_ctx_t;

static esp_err_t http_probe_ev(esp_http_client_event_t *ev)
{
    http_probe_ctx_t *ctx = (http_probe_ctx_t *)ev->user_data;
    if (!ctx || ev->event_id != HTTP_EVENT_ON_HEADER || !ev->header_key || !ev->header_value) {
        return ESP_OK;
    }
    ctx->hdr_cnt++;
    if (strcasecmp(ev->header_key, "Server") == 0) {
        snprintf(ctx->server, sizeof(ctx->server), "%s", ev->header_value);
    } else if (strcasecmp(ev->header_key, "Content-Type") == 0) {
        snprintf(ctx->ctype, sizeof(ctx->ctype), "%s", ev->header_value);
    } else if (strcasecmp(ev->header_key, "Location") == 0) {
        snprintf(ctx->loc, sizeof(ctx->loc), "%s", ev->header_value);
    }
    return ESP_OK;
}

static void run_http_probe(const netdiag_job_t *job)
{
    const char *target = job->target;
    if (!target || !target[0]) { job_log_add(job, LC_ERR, "No URL specified."); return; }

    char url[160];
    if (strncasecmp(target, "http://", 7) == 0 || strncasecmp(target, "https://", 8) == 0) {
        snprintf(url, sizeof(url), "%.159s", target);
    } else {
        snprintf(url, sizeof(url), "https://%.150s", target);
    }

    /* Extract host to measure DNS independently */
    const char *hs = strstr(url, "://");
    hs = hs ? (hs + 3) : url;
    char host[96] = "";
    size_t hl = 0;
    while (hs[hl] && hs[hl] != '/' && hs[hl] != ':' && hl + 1 < sizeof(host)) {
        host[hl] = hs[hl];
        hl++;
    }
    host[hl] = '\0';

    job_log_add(job, LC_TEXT, "GET %s", url);

    int64_t t_dns0 = esp_timer_get_time();
    struct in_addr ip = {0};
    char ip_str[20] = "";
    if (!resolve_ipv4(host, &ip, ip_str, sizeof(ip_str))) {
        job_log_add(job, LC_ERR, "DNS resolution failed for %s", host);
        return;
    }
    float dns_ms = (float)(esp_timer_get_time() - t_dns0) / 1000.0f;
    job_log_add(job, LC_MUTED, "Resolved   : %s  (%.1f ms)", ip_str, dns_ms);
    if (job->cancel) return;

    http_probe_ctx_t ctx = {0};
    esp_http_client_config_t cfg = {
        .url                  = url,
        .method               = HTTP_METHOD_GET,
        .timeout_ms           = 6000,
        .disable_auto_redirect = true,
        .crt_bundle_attach    = esp_crt_bundle_attach,
        .event_handler        = http_probe_ev,
        .user_data            = &ctx,
        .buffer_size          = 1024,
        .buffer_size_tx       = 512,
    };

    esp_http_client_handle_t cli = esp_http_client_init(&cfg);
    if (!cli) {
        job_log_add(job, LC_ERR, "HTTP client init failed");
        return;
    }

    int64_t t_req0 = esp_timer_get_time();
    esp_err_t err = esp_http_client_open(cli, 0);
    if (err != ESP_OK) {
        job_log_add(job, LC_ERR, "Connect/TLS failed: %s", esp_err_to_name(err));
        esp_http_client_cleanup(cli);
        return;
    }

    int64_t clen = esp_http_client_fetch_headers(cli);
    float ttfb_ms = (float)(esp_timer_get_time() - t_req0) / 1000.0f;
    int status = esp_http_client_get_status_code(cli);

    /* Drain small sample (up to 4KB) */
    char tmp[512];
    int read_total = 0;
    while (!job->cancel && read_total < 4096) {
        int r = esp_http_client_read(cli, tmp, sizeof(tmp));
        if (r <= 0) break;
        read_total += r;
    }
    float total_ms = (float)(esp_timer_get_time() - t_req0) / 1000.0f;

    esp_http_client_close(cli);
    esp_http_client_cleanup(cli);

    log_col_t sc = (status >= 200 && status < 300) ? LC_OK : (status >= 300 && status < 400 ? LC_WARN : LC_ERR);
    job_log_add(job, sc,       "HTTP Status: %d", status);
    job_log_add(job, LC_TEXT,  "Timing     : DNS %.1f ms  |  TTFB %.1f ms  |  Total %.1f ms", dns_ms, ttfb_ms, total_ms);
    if (ctx.server[0]) job_log_add(job, LC_MUTED, "Server     : %s", ctx.server);
    if (ctx.ctype[0])  job_log_add(job, LC_MUTED, "Type       : %s", ctx.ctype);
    if (clen >= 0)     job_log_add(job, LC_MUTED, "Length     : %lld bytes", (long long)clen);
    else               job_log_add(job, LC_MUTED, "Sampled    : %d bytes (chunked)", read_total);
    if (ctx.loc[0])    job_log_add(job, LC_WARN,  "Location   : %s", ctx.loc);
}

/* ==================== TOOL 7: LAN /24 SWEEP ==================== */
static void run_lan_scan(const netdiag_job_t *job)
{
    esp_netif_ip_info_t ip = {0};
    if (!get_wifi_net_info(&ip, NULL, NULL) || ip.ip.addr == 0) {
        job_log_add(job, LC_ERR, "Wi-Fi not connected (no local IPv4).");
        return;
    }

    uint32_t net_be = ntohl(ip.ip.addr) & 0xFFFFFF00U;
    uint32_t my_be  = ntohl(ip.ip.addr);
    uint32_t gw_be  = ntohl(ip.gw.addr);

    struct in_addr base_a = { .s_addr = htonl(net_be) };
    char base_str[20];
    inet_ntop(AF_INET, &base_a, base_str, sizeof(base_str));
    job_log_add(job, LC_TEXT, "LAN ICMP Sweep: %s/24 (.1 - .254)", base_str);

    int sock = socket(AF_INET, SOCK_RAW, IPPROTO_ICMP);
    if (sock < 0) {
        job_log_add(job, LC_ERR, "Raw ICMP socket failed (errno=%d)", errno);
        return;
    }

    uint16_t id = (uint16_t)(esp_timer_get_time() & 0xFFFF);
    int64_t t_all = esp_timer_get_time();
    int found = 0;

    /* Record self immediately */
    char my_s[20];
    struct in_addr my_a = { .s_addr = ip.ip.addr };
    inet_ntop(AF_INET, &my_a, my_s, sizeof(my_s));
    job_log_add(job, LC_MUTED, "  %-16s   0.0 ms  [SELF]", my_s);
    found++;

    bool seen[256] = {0};
    seen[my_be & 0xFF] = true;

    enum { BATCH = 32 };
    for (int start = 1; start <= 254 && !job->cancel; start += BATCH) {
        int end = start + BATCH - 1;
        if (end > 254) end = 254;

        int64_t t_batch = esp_timer_get_time();
        for (int h = start; h <= end; h++) {
            if (seen[h]) continue;
            uint8_t pkt[20];
            memset(pkt, 0, sizeof(pkt));
            pkt[0] = 8;
            pkt[4] = (uint8_t)(id >> 8);
            pkt[5] = (uint8_t)(id & 0xFF);
            pkt[6] = (uint8_t)((h >> 8) & 0xFF);
            pkt[7] = (uint8_t)(h & 0xFF);
            uint16_t ck = rfc1071_chksum(pkt, sizeof(pkt));
            pkt[2] = (uint8_t)(ck >> 8);
            pkt[3] = (uint8_t)(ck & 0xFF);

            struct sockaddr_in to = {0};
            to.sin_family      = AF_INET;
            to.sin_addr.s_addr = htonl(net_be | (uint32_t)h);
            sendto(sock, pkt, sizeof(pkt), 0, (struct sockaddr *)&to, sizeof(to));
        }

        /* Collect replies for 240ms per batch */
        int64_t deadline = t_batch + 240000LL;
        uint8_t rx[128];
        while (!job->cancel) {
            int64_t rem = deadline - esp_timer_get_time();
            if (rem <= 0) break;
            if (rem > 60000LL) rem = 60000LL;
            fd_set rfds;
            FD_ZERO(&rfds);
            FD_SET(sock, &rfds);
            struct timeval tv = { .tv_sec = 0, .tv_usec = (suseconds_t)rem };
            if (select(sock + 1, &rfds, NULL, NULL, &tv) <= 0) continue;

            struct sockaddr_in src = {0};
            socklen_t slen = sizeof(src);
            ssize_t n = recvfrom(sock, rx, sizeof(rx), 0, (struct sockaddr *)&src, &slen);
            if (n < 28) continue;
            int ihl = (rx[0] & 0x0F) * 4;
            if (ihl < 20 || n < ihl + 8) continue;
            if (rx[ihl] != 0) continue; /* Echo Reply only */
            uint16_t rid = ((uint16_t)rx[ihl + 4] << 8) | rx[ihl + 5];
            if (rid != id) continue;

            uint32_t s_be = ntohl(src.sin_addr.s_addr);
            if ((s_be & 0xFFFFFF00U) != net_be) continue;
            uint8_t host_id = (uint8_t)(s_be & 0xFF);
            if (seen[host_id]) continue;
            seen[host_id] = true;

            float rtt = (float)(esp_timer_get_time() - t_batch) / 1000.0f;
            char hip[20];
            inet_ntop(AF_INET, &src.sin_addr, hip, sizeof(hip));
            const char *tag = (s_be == gw_be) ? "  [GW]" : "";
            job_log_add(job, LC_OK, "  %-16s  %5.1f ms  ttl=%u%s", hip, rtt, (unsigned)rx[8], tag);
            found++;
        }
    }

    close(sock);
    float dur = (float)(esp_timer_get_time() - t_all) / 1000000.0f;
    job_log_add(job, LC_DIM, "");
    job_log_add(job, LC_TEXT, "Found %d active host(s) in %.2f s", found, dur);
}

/* ==================== WORKER TASK ==================== */
static void netdiag_worker(void *arg)
{
    netdiag_job_t *job = (netdiag_job_t *)arg;
    job_set_status(job, "RUNNING", LC_WARN);

    switch (job->tool) {
    case TOOL_INFO:       run_net_info(job); break;
    case TOOL_PING:       run_ping(job); break;
    case TOOL_NSLOOKUP:   run_nslookup(job); break;
    case TOOL_TRACEROUTE: run_traceroute(job); break;
    case TOOL_PORTSCAN:   run_portscan(job); break;
    case TOOL_HTTP:       run_http_probe(job); break;
    case TOOL_LANSCAN:    run_lan_scan(job); break;
    default: break;
    }

    if (s_log_mtx) {
        xSemaphoreTake(s_log_mtx, portMAX_DELAY);
        if (s_active_job == job && job->gen == s_active_gen) {
            snprintf(s_status, sizeof(s_status), "%s", job->cancel ? "STOPPED" : "DONE");
            s_status_col = job->cancel ? LC_DIM : LC_OK;
            s_active_job = NULL;
            s_running    = false;
            s_log_gen++;
        }
        if (s_worker_cnt > 0) s_worker_cnt--;
        if (s_worker_cnt == 0 && s_root == NULL && s_lines != NULL) {
            free(s_lines);
            s_lines  = NULL;
            s_line_n = 0;
        }
        xSemaphoreGive(s_log_mtx);
    }

    bool caps = job->used_caps;
    free(job);
    if (caps) vTaskDeleteWithCaps(NULL);
    else      vTaskDelete(NULL);
}

static void stop_worker_async(bool show_stopped)
{
    if (!s_log_mtx) return;
    xSemaphoreTake(s_log_mtx, portMAX_DELAY);
    s_active_gen++;
    if (s_active_job) {
        s_active_job->cancel = true;
        s_active_job = NULL;
    }
    bool was_running = s_running;
    s_running = false;
    if (was_running && show_stopped) {
        snprintf(s_status, sizeof(s_status), "STOPPED");
        s_status_col = LC_DIM;
        s_log_gen++;
    }
    xSemaphoreGive(s_log_mtx);
}

static void start_current_tool(void)
{
    if (s_running) {
        stop_worker_async(true);
        return;
    }
    if (!s_log_mtx) return;

    xSemaphoreTake(s_log_mtx, portMAX_DELAY);
    int cur_workers = s_worker_cnt;
    xSemaphoreGive(s_log_mtx);
    if (cur_workers >= 3) {
        hal_audio_play(HAL_SFX_ERROR);
        return;
    }

    netdiag_job_t *job = heap_caps_calloc(1, sizeof(netdiag_job_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!job) job = calloc(1, sizeof(netdiag_job_t));
    if (!job) return;

    job->tool = s_tool;
    snprintf(job->target, sizeof(job->target), "%s", s_targets[s_tool]);

    xSemaphoreTake(s_log_mtx, portMAX_DELAY);
    s_active_gen++;
    job->gen     = s_active_gen;
    job->cancel  = false;
    s_active_job = job;
    s_running    = true;
    s_worker_cnt++;
    s_line_n      = 0;
    s_scroll      = 0;
    s_auto_follow = true;
    snprintf(s_status, sizeof(s_status), "RUNNING");
    s_status_col = LC_WARN;
    s_log_gen++;
    xSemaphoreGive(s_log_mtx);

    job->used_caps = true;
    if (xTaskCreatePinnedToCoreWithCaps(netdiag_worker, "g3k_netdiag", 8192, job, 3, NULL, 1,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdTRUE) {
        job->used_caps = false;
        if (xTaskCreate(netdiag_worker, "g3k_netdiag", 8192, job, 3, NULL) != pdTRUE) {
            xSemaphoreTake(s_log_mtx, portMAX_DELAY);
            if (s_active_job == job) {
                s_active_job = NULL;
                s_running    = false;
            }
            if (s_worker_cnt > 0) s_worker_cnt--;
            snprintf(s_status, sizeof(s_status), "ERR");
            s_status_col = LC_ERR;
            s_log_gen++;
            xSemaphoreGive(s_log_mtx);
            free(job);
            log_add(LC_ERR, "Task error");
        }
    }
}

/* ==================== UI RENDERING ==================== */
static void init_default_targets(void)
{
    if (s_targets_inited) return;
    s_targets_inited = true;

    char gw_str[20] = "1.1.1.1";
    char lan_str[24] = "Local /24";
    esp_netif_ip_info_t ip = {0};
    if (get_wifi_net_info(&ip, NULL, NULL) && ip.gw.addr != 0) {
        snprintf(gw_str, sizeof(gw_str), IPSTR, IP2STR(&ip.gw));
        uint32_t net_be = ntohl(ip.ip.addr) & 0xFFFFFF00U;
        struct in_addr ba = { .s_addr = htonl(net_be) };
        char bs[20];
        inet_ntop(AF_INET, &ba, bs, sizeof(bs));
        snprintf(lan_str, sizeof(lan_str), "%s/24", bs);
    }

    snprintf(s_targets[TOOL_INFO],       128, "Local Interface");
    snprintf(s_targets[TOOL_PING],       128, "1.1.1.1");
    snprintf(s_targets[TOOL_NSLOOKUP],   128, "google.com");
    snprintf(s_targets[TOOL_TRACEROUTE], 128, "1.1.1.1");
    snprintf(s_targets[TOOL_PORTSCAN],   128, "%s", gw_str);
    snprintf(s_targets[TOOL_HTTP],       128, "https://1.1.1.1");
    snprintf(s_targets[TOOL_LANSCAN],    128, "%s", lan_str);
}

static void refresh_tool_sidebar(void)
{
    for (int i = 0; i < TOOL_COUNT; i++) {
        if (!s_tool_rows[i]) continue;
        bool sel = ((int)s_tool == i);
        lv_obj_set_style_bg_color(s_tool_rows[i], sel ? G3K_COL_FOCUS_BG : G3K_COL_SURFACE, 0);
        lv_obj_set_style_text_color(s_tool_nums[i], sel ? G3K_COL_FOCUS_MUTED : G3K_COL_TEXT_DIM, 0);
        lv_obj_set_style_text_color(s_tool_lbls[i], sel ? G3K_COL_FOCUS_FG : G3K_COL_TEXT, 0);
    }
}

static void refresh_target_bar(void)
{
    if (!s_target_bar || !s_target_lbl || !s_status_lbl) return;

    lv_obj_set_style_border_color(s_target_bar, s_editing ? G3K_COL_ACCENT : G3K_COL_BORDER, 0);
    lv_obj_set_style_text_color(s_target_prompt, s_editing ? G3K_COL_ACCENT : G3K_COL_TEXT_MUTED, 0);
    if (k_tools[s_tool].needs_target) {
        lv_label_set_text(s_target_prompt, "TARGET>");
    } else {
        lv_label_set_text(s_target_prompt, s_tool == TOOL_LANSCAN ? "SUBNET" : "INTERFACE");
    }

    if (s_editing) {
        char buf[140];
        snprintf(buf, sizeof(buf), "%s_", s_edit_buf);
        lv_label_set_text(s_target_lbl, buf);
        lv_obj_set_style_text_color(s_target_lbl, G3K_COL_TEXT, 0);
    } else if (k_tools[s_tool].needs_target) {
        lv_label_set_text(s_target_lbl, s_targets[s_tool][0] ? s_targets[s_tool] : "-");
        lv_obj_set_style_text_color(s_target_lbl, s_targets[s_tool][0] ? G3K_COL_TEXT : G3K_COL_TEXT_DIM, 0);
    } else {
        lv_label_set_text(s_target_lbl, s_targets[s_tool]);
        lv_obj_set_style_text_color(s_target_lbl, G3K_COL_TEXT_MUTED, 0);
    }

    char st[24];
    uint8_t sc = LC_DIM;
    if (s_log_mtx) {
        xSemaphoreTake(s_log_mtx, portMAX_DELAY);
        snprintf(st, sizeof(st), "%s", s_status);
        sc = s_status_col;
        xSemaphoreGive(s_log_mtx);
    } else {
        st[0] = '\0';
    }
    lv_label_set_text(s_status_lbl, st);
    lv_obj_set_style_text_color(s_status_lbl, col_from_kind(sc), 0);
}

static void update_hints(void)
{
    if (s_editing) {
        const g3k_hint_t h[] = {
            { "Enter", "Run" },
            { "Esc",   "Cancel" },
        };
        ui_shell_set_hints(h, sizeof(h) / sizeof(h[0]));
        return;
    }
    g3k_hint_t h[7];
    size_t n = 0;
    h[n++] = (g3k_hint_t){ "Enter", s_running ? "Stop" : "Run" };
    if (k_tools[s_tool].needs_target && !s_running) {
        h[n++] = (g3k_hint_t){ "/", "Target" };
    }
    h[n++] = (g3k_hint_t){ "[/]", "Scroll" };
    h[n++] = (g3k_hint_t){ "S", "Save" };
    if (!s_running) {
        h[n++] = (g3k_hint_t){ "C", "Clear" };
    }
    h[n++] = (g3k_hint_t){ "Esc", "Home" };
    ui_shell_set_hints(h, n);
}

static void save_current_log(void)
{
    if (!hal_sdcard_is_mounted()) {
        hal_audio_play(HAL_SFX_ERROR);
        ui_shell_toast("No SD card");
        return;
    }
    if (!s_log_mtx || !s_lines) return;

    /* Snapshot lines under mutex so SD I/O never blocks workers */
    log_line_t *snap = NULL;
    int n = 0;
    xSemaphoreTake(s_log_mtx, portMAX_DELAY);
    n = s_line_n;
    if (n > 0) {
        size_t bytes = (size_t)n * sizeof(log_line_t);
        snap = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!snap) snap = malloc(bytes);
        if (snap) memcpy(snap, s_lines, bytes);
    }
    xSemaphoreGive(s_log_mtx);

    if (n <= 0) {
        hal_audio_play(HAL_SFX_ERROR);
        ui_shell_toast("No output");
        return;
    }
    if (!snap) {
        hal_audio_play(HAL_SFX_ERROR);
        ui_shell_toast("Out of memory");
        return;
    }

    time_t now = time(NULL);
    struct tm tm_now = {0};
    localtime_r(&now, &tm_now);

    char fname[72] = {0};
    char path[160] = {0};
    bool ok = false;

    if (hal_sdcard_op_lock(2000)) {
        if (hal_sdcard_io_begin()) {
            hal_sdcard_ensure_default_dirs();
            int fd = -1;
            for (int seq = 0; seq < 100 && fd < 0; seq++) {
                if (seq == 0) {
                    snprintf(fname, sizeof(fname), "netdiag_%s_%04d%02d%02d_%02d%02d%02d.txt",
                             k_tools[s_tool].slug,
                             tm_now.tm_year + 1900, tm_now.tm_mon + 1, tm_now.tm_mday,
                             tm_now.tm_hour, tm_now.tm_min, tm_now.tm_sec);
                } else {
                    snprintf(fname, sizeof(fname), "netdiag_%s_%04d%02d%02d_%02d%02d%02d_%d.txt",
                             k_tools[s_tool].slug,
                             tm_now.tm_year + 1900, tm_now.tm_mon + 1, tm_now.tm_mday,
                             tm_now.tm_hour, tm_now.tm_min, tm_now.tm_sec, seq);
                }
                snprintf(path, sizeof(path), "%s/%s", G3K_DIR_LOGS, fname);
                fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0664);
                if (fd < 0 && errno != EEXIST) break;
            }
            if (fd >= 0) {
                FILE *fp = fdopen(fd, "wb");
                if (!fp) {
                    close(fd);
                    unlink(path);
                } else {
                    bool io_err = (fprintf(fp, "# NetDiag - %s | %s | %04d-%02d-%02d %02d:%02d:%02d\n\n",
                                           k_tools[s_tool].name, s_targets[s_tool],
                                           tm_now.tm_year + 1900, tm_now.tm_mon + 1, tm_now.tm_mday,
                                           tm_now.tm_hour, tm_now.tm_min, tm_now.tm_sec) < 0);
                    for (int i = 0; i < n && !io_err; i++) {
                        if (fprintf(fp, "%s\n", snap[i].text) < 0) io_err = true;
                    }
                    if (!io_err && fflush(fp) != 0) io_err = true;
                    if (!io_err && fsync(fileno(fp)) != 0) io_err = true;
                    if (fclose(fp) != 0) io_err = true;
                    if (io_err) {
                        unlink(path);
                    } else {
                        ok = true;
                    }
                }
            }
            hal_sdcard_io_end();
        }
        hal_sdcard_op_unlock();
    }
    free(snap);

    if (ok) {
        g3k_nextcloud_notify_dirty();
        hal_audio_play(HAL_SFX_CONFIRM);
        ui_shell_toast(fname);
    } else {
        hal_audio_play(HAL_SFX_ERROR);
        ui_shell_toast("Save failed");
    }
}

static void on_save_btn_click(lv_event_t *e)
{
    (void)e;
    save_current_log();
}

static void on_log_draw(lv_event_t *e)
{
    lv_obj_t *obj = lv_event_get_target(e);
    lv_layer_t *layer = lv_event_get_layer(e);
    if (!obj || !layer || !s_log_mtx || !s_lines) return;

    const g3k_fonts_t *f = g3k_fonts_get();
    const lv_font_t *font = f->mono_sm;
    int32_t lh = lv_font_get_line_height(font);
    if (lh < 12) lh = 12;
    int32_t step = lh + 4;

    lv_area_t c;
    lv_obj_get_coords(obj, &c);
    int32_t pad_x = 16;
    int32_t pad_y = 10;
    int32_t inner_h = lv_area_get_height(&c) - pad_y * 2;
    int vis = (inner_h >= lh) ? ((inner_h + 4) / step) : 1;
    if (vis < 1) vis = 1;
    s_vis_slots = vis;

    xSemaphoreTake(s_log_mtx, portMAX_DELAY);
    int n = s_line_n;
    int max_scr = (n > vis) ? (n - vis) : 0;
    if (s_auto_follow) s_scroll = max_scr;
    if (s_scroll < 0) s_scroll = 0;
    if (s_scroll > max_scr) s_scroll = max_scr;

    lv_draw_label_dsc_t ldsc;
    lv_draw_label_dsc_init(&ldsc);
    ldsc.font       = font;
    ldsc.opa        = LV_OPA_COVER;
    ldsc.flag       = LV_TEXT_FLAG_EXPAND;
    ldsc.text_local = 1;

    int32_t x1 = c.x1 + pad_x;
    int32_t x2 = c.x2 - pad_x;
    int32_t y  = c.y1 + pad_y;
    for (int i = 0; i < vis; i++) {
        int idx = s_scroll + i;
        if (idx >= n) break;
        const char *txt = s_lines[idx].text;
        if (txt[0]) {
            ldsc.text  = txt;
            ldsc.color = col_from_kind(s_lines[idx].col);
            lv_area_t la = { x1, y, x2, y + lh - 1 };
            lv_draw_label(layer, &ldsc, &la);
        }
        y += step;
    }
    int cur_scroll = s_scroll;
    xSemaphoreGive(s_log_mtx);

    /* Direct-drawn 3px scrollbar thumb (no child widget) */
    int32_t vp_h = lv_area_get_height(&c);
    if (n > vis && vp_h > 40) {
        int32_t th = (vp_h * vis) / n;
        if (th < 24) th = 24;
        int32_t ty = (max_scr > 0) ? ((vp_h - th) * cur_scroll) / max_scr : 0;
        lv_draw_rect_dsc_t rdsc;
        lv_draw_rect_dsc_init(&rdsc);
        rdsc.bg_color     = G3K_COL_BORDER_STRONG;
        rdsc.bg_opa       = LV_OPA_COVER;
        rdsc.border_width = 0;
        rdsc.radius       = 0;
        lv_area_t ta = { c.x2 - 5, c.y1 + ty, c.x2 - 3, c.y1 + ty + th - 1 };
        lv_draw_rect(layer, &rdsc, &ta);
    }
}

static void refresh_log_view(void)
{
    if (!s_log_vp || !s_log_mtx || !s_lines) return;
    lv_obj_invalidate(s_log_vp);
}

static void refresh_link_badge(void)
{
    if (!s_link_lbl) return;
    g3k_state_lock();
    g3k_wifi_state_t w = g3k_state_get()->wifi;
    g3k_state_unlock();
    char buf[48];
    if (w.connected) {
        snprintf(buf, sizeof(buf), "%s\n%d dBm", w.ip_str, (int)w.rssi);
        lv_obj_set_style_text_color(s_link_lbl, G3K_COL_TEXT_MUTED, 0);
    } else {
        snprintf(buf, sizeof(buf), "Wi-Fi Offline");
        lv_obj_set_style_text_color(s_link_lbl, G3K_COL_TEXT_DIM, 0);
    }
    lv_label_set_text(s_link_lbl, buf);
}

static void select_tool(netdiag_tool_t t, bool auto_run_info)
{
    if (t >= TOOL_COUNT) return;
    if (s_tool == t && !auto_run_info) return;
    stop_worker_async(false);
    s_editing = false;
    s_tool    = t;
    refresh_tool_sidebar();
    if (auto_run_info && t == TOOL_INFO) {
        start_current_tool();
        refresh_target_bar();
        update_hints();
        return;
    }
    log_clear();
    set_status("IDLE", LC_DIM);
    if (t == TOOL_PORTSCAN) {
        log_add(LC_DIM, "Format: host | host:port | host:start-end");
    }
    refresh_target_bar();
    update_hints();
    refresh_log_view();
}

/* ==================== INPUT & EVENTS ==================== */
static void on_tool_click(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    hal_audio_play(HAL_SFX_NAV);
    select_tool((netdiag_tool_t)idx, idx == TOOL_INFO);
}

static void on_target_click(lv_event_t *e)
{
    (void)e;
    if (!k_tools[s_tool].needs_target) return;
    s_editing = true;
    snprintf(s_edit_buf, sizeof(s_edit_buf), "%s", s_targets[s_tool]);
    hal_audio_play(HAL_SFX_MENU);
    refresh_target_bar();
    update_hints();
}

static void poll_cb(lv_timer_t *t)
{
    (void)t;
    static int tick = 0;
    uint32_t g = s_log_gen;
    if (g != s_drawn_gen) {
        s_drawn_gen = g;
        refresh_target_bar();
        refresh_log_view();
        update_hints();
    }
    if ((++tick % 12) == 0) {
        refresh_link_badge();
    }
}

static bool netdiag_key_cb(uint32_t lv_key, uint8_t mod, uint8_t hid, void *ctx)
{
    (void)hid; (void)ctx;
    bool ctrl = (mod & (HAL_MOD_LCTRL | HAL_MOD_RCTRL)) != 0;
    bool alt  = (mod & (HAL_MOD_LALT  | HAL_MOD_RALT))  != 0;
    if (alt) return false;

    /* Inline target edit mode */
    if (s_editing) {
        if (lv_key == LV_KEY_ESC) {
            s_editing = false;
            hal_audio_play(HAL_SFX_BACK);
            refresh_target_bar();
            update_hints();
            return true;
        }
        if (lv_key == LV_KEY_ENTER) {
            s_editing = false;
            snprintf(s_targets[s_tool], sizeof(s_targets[0]), "%s", s_edit_buf);
            hal_audio_play(HAL_SFX_CONFIRM);
            refresh_target_bar();
            update_hints();
            start_current_tool();
            return true;
        }
        if (lv_key == LV_KEY_BACKSPACE) {
            size_t len = strlen(s_edit_buf);
            if (len > 0) s_edit_buf[len - 1] = '\0';
            refresh_target_bar();
            return true;
        }
        if (ctrl && (lv_key == 'u' || lv_key == 'U' || lv_key == 0x15)) {
            s_edit_buf[0] = '\0';
            refresh_target_bar();
            return true;
        }
        if (!ctrl && lv_key >= 0x20 && lv_key < 0x7F) {
            size_t len = strlen(s_edit_buf);
            if (len + 1 < sizeof(s_edit_buf)) {
                s_edit_buf[len]     = (char)lv_key;
                s_edit_buf[len + 1] = '\0';
                refresh_target_bar();
            }
            return true;
        }
        return true;
    }

    if (ctrl) {
        if (lv_key == 's' || lv_key == 'S' || lv_key == 0x13) {
            save_current_log();
            return true;
        }
        return false;
    }

    /* Direct tool hotkeys 1..7 */
    if (lv_key >= '1' && lv_key <= '7') {
        int idx = (int)(lv_key - '1');
        hal_audio_play(HAL_SFX_NAV);
        select_tool((netdiag_tool_t)idx, idx == TOOL_INFO);
        return true;
    }
    if (lv_key == LV_KEY_UP) {
        hal_audio_play(HAL_SFX_NAV);
        select_tool((netdiag_tool_t)((s_tool + TOOL_COUNT - 1) % TOOL_COUNT), false);
        return true;
    }
    if (lv_key == LV_KEY_DOWN) {
        hal_audio_play(HAL_SFX_NAV);
        select_tool((netdiag_tool_t)((s_tool + 1) % TOOL_COUNT), false);
        return true;
    }
    if (lv_key == LV_KEY_ENTER || lv_key == 'r' || lv_key == 'R') {
        hal_audio_play(HAL_SFX_CONFIRM);
        start_current_tool();
        return true;
    }
    if (lv_key == 's' || lv_key == 'S') {
        save_current_log();
        return true;
    }
    if (lv_key == '/' && k_tools[s_tool].needs_target) {
        s_editing = true;
        snprintf(s_edit_buf, sizeof(s_edit_buf), "%s", s_targets[s_tool]);
        hal_audio_play(HAL_SFX_MENU);
        refresh_target_bar();
        update_hints();
        return true;
    }
    if (lv_key == 'c' || lv_key == 'C') {
        if (s_running) {
            stop_worker_async(true);
            hal_audio_play(HAL_SFX_BACK);
        } else {
            log_clear();
            set_status("IDLE", LC_DIM);
            hal_audio_play(HAL_SFX_BACK);
        }
        return true;
    }
    if (lv_key == '[' || hid == 0x4B) {
        s_auto_follow = false;
        s_scroll -= 4;
        refresh_log_view();
        return true;
    }
    if (lv_key == ']' || hid == 0x4E) {
        s_scroll += 4;
        int max_scr = (s_line_n > s_vis_slots) ? (s_line_n - s_vis_slots) : 0;
        if (s_scroll >= max_scr) { s_scroll = max_scr; s_auto_follow = true; }
        refresh_log_view();
        return true;
    }
    if (lv_key == '\t' || lv_key == LV_KEY_NEXT || lv_key == LV_KEY_PREV) {
        return true;
    }
    return false;
}

/* ==================== LIFECYCLE ==================== */
void app_netdiag_create(lv_obj_t *parent)
{
    const g3k_fonts_t *f = g3k_fonts_get();

    if (!s_log_mtx) s_log_mtx = xSemaphoreCreateMutex();
    if (s_log_mtx) {
        xSemaphoreTake(s_log_mtx, portMAX_DELAY);
        if (!s_lines) {
            s_lines = heap_caps_calloc(LOG_MAX_LINES, sizeof(log_line_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (!s_lines) s_lines = calloc(LOG_MAX_LINES, sizeof(log_line_t));
        }
        xSemaphoreGive(s_log_mtx);
    }

    init_default_targets();

    s_root = g3k_ui_pane(parent, G3K_COL_BG);
    lv_obj_set_size(s_root, LV_PCT(100), LV_PCT(100));
    lv_obj_set_flex_flow(s_root, LV_FLEX_FLOW_ROW);
    lv_obj_set_scroll_dir(s_root, LV_DIR_NONE);
    lv_obj_set_scrollbar_mode(s_root, LV_SCROLLBAR_MODE_OFF);

    /* Left sidebar: 7 tools (260px) */
    lv_obj_t *left = g3k_ui_pane(s_root, G3K_COL_SURFACE);
    lv_obj_set_size(left, 260, LV_PCT(100));
    lv_obj_set_style_border_side(left, LV_BORDER_SIDE_RIGHT, 0);
    lv_obj_set_style_border_width(left, 1, 0);
    lv_obj_set_style_border_color(left, G3K_COL_BORDER, 0);
    lv_obj_set_flex_flow(left, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scroll_dir(left, LV_DIR_NONE);
    lv_obj_set_scrollbar_mode(left, LV_SCROLLBAR_MODE_OFF);

    for (int i = 0; i < TOOL_COUNT; i++) {
        lv_obj_t *row = lv_obj_create(left);
        lv_obj_set_size(row, LV_PCT(100), 54);
        lv_obj_set_scroll_dir(row, LV_DIR_NONE);
        lv_obj_set_scrollbar_mode(row, LV_SCROLLBAR_MODE_OFF);
        lv_obj_set_style_bg_color(row, G3K_COL_SURFACE, 0);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
        lv_obj_set_style_border_side(row, LV_BORDER_SIDE_BOTTOM, 0);
        lv_obj_set_style_border_color(row, G3K_COL_BORDER, 0);
        lv_obj_set_style_border_width(row, 1, 0);
        lv_obj_set_style_radius(row, 0, 0);
        lv_obj_set_style_pad_hor(row, 14, 0);
        lv_obj_set_style_pad_ver(row, 0, 0);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(row, 10, 0);
        lv_obj_add_event_cb(row, on_tool_click, LV_EVENT_CLICKED, (void *)(intptr_t)i);

        lv_obj_t *num = lv_label_create(row);
        lv_label_set_text(num, k_tools[i].num);
        lv_obj_set_style_text_font(num, f->mono_sm, 0);

        lv_obj_t *lbl = lv_label_create(row);
        lv_label_set_text(lbl, k_tools[i].name);
        lv_obj_set_style_text_font(lbl, f->ui_md, 0);
        lv_label_set_long_mode(lbl, LV_LABEL_LONG_CLIP);
        lv_obj_set_flex_grow(lbl, 1);

        s_tool_rows[i] = row;
        s_tool_nums[i] = num;
        s_tool_lbls[i] = lbl;
    }

    /* Spacer + bottom Wi-Fi link badge */
    lv_obj_t *sp = lv_obj_create(left);
    lv_obj_set_width(sp, LV_PCT(100));
    lv_obj_set_flex_grow(sp, 1);
    lv_obj_set_style_bg_opa(sp, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(sp, 0, 0);

    lv_obj_t *lbox = g3k_ui_pane(left, G3K_COL_PANEL);
    lv_obj_set_size(lbox, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_border_side(lbox, LV_BORDER_SIDE_TOP, 0);
    lv_obj_set_style_border_width(lbox, 1, 0);
    lv_obj_set_style_border_color(lbox, G3K_COL_BORDER, 0);
    lv_obj_set_style_pad_hor(lbox, 14, 0);
    lv_obj_set_style_pad_ver(lbox, 10, 0);
    lv_obj_set_scroll_dir(lbox, LV_DIR_NONE);
    lv_obj_set_scrollbar_mode(lbox, LV_SCROLLBAR_MODE_OFF);

    s_link_lbl = lv_label_create(lbox);
    lv_obj_set_width(s_link_lbl, LV_PCT(100));
    lv_obj_set_style_text_font(s_link_lbl, f->mono_sm, 0);
    lv_label_set_long_mode(s_link_lbl, LV_LABEL_LONG_CLIP);

    /* Right console pane */
    lv_obj_t *right = g3k_ui_pane(s_root, G3K_COL_BG);
    lv_obj_set_flex_grow(right, 1);
    lv_obj_set_height(right, LV_PCT(100));
    lv_obj_set_flex_flow(right, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scroll_dir(right, LV_DIR_NONE);
    lv_obj_set_scrollbar_mode(right, LV_SCROLLBAR_MODE_OFF);

    /* Target input bar */
    s_target_bar = g3k_ui_pane(right, G3K_COL_PANEL);
    lv_obj_set_size(s_target_bar, LV_PCT(100), 48);
    lv_obj_set_style_border_side(s_target_bar, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_width(s_target_bar, 1, 0);
    lv_obj_set_style_border_color(s_target_bar, G3K_COL_BORDER, 0);
    lv_obj_set_style_pad_hor(s_target_bar, 16, 0);
    lv_obj_set_flex_flow(s_target_bar, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(s_target_bar, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(s_target_bar, 10, 0);
    lv_obj_set_scroll_dir(s_target_bar, LV_DIR_NONE);
    lv_obj_set_scrollbar_mode(s_target_bar, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_event_cb(s_target_bar, on_target_click, LV_EVENT_CLICKED, NULL);

    s_target_prompt = lv_label_create(s_target_bar);
    lv_obj_remove_flag(s_target_prompt, LV_OBJ_FLAG_SCROLLABLE);
    lv_label_set_text(s_target_prompt, "TARGET>");
    lv_obj_set_style_text_font(s_target_prompt, f->mono_sm, 0);

    s_target_lbl = lv_label_create(s_target_bar);
    lv_obj_remove_flag(s_target_lbl, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_grow(s_target_lbl, 1);
    lv_obj_set_style_text_font(s_target_lbl, f->mono_md, 0);
    lv_label_set_long_mode(s_target_lbl, LV_LABEL_LONG_CLIP);

    s_status_lbl = lv_label_create(s_target_bar);
    lv_obj_remove_flag(s_status_lbl, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_text_font(s_status_lbl, f->mono_sm, 0);

    lv_obj_t *bsave = g3k_ui_btn_outline(s_target_bar, "Save", on_save_btn_click, NULL);
    lv_obj_set_height(bsave, 32);
    if (hal_input_get_group()) lv_group_remove_obj(bsave);

    /* Direct-drawn monospace output console (zero LVGL label/textbox widgets) */
    s_log_vp = g3k_ui_pane(right, G3K_COL_BG);
    lv_obj_set_width(s_log_vp, LV_PCT(100));
    lv_obj_set_flex_grow(s_log_vp, 1);
    lv_obj_remove_flag(s_log_vp, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_scrollbar_mode(s_log_vp, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_event_cb(s_log_vp, on_log_draw, LV_EVENT_DRAW_MAIN, NULL);

    ui_shell_set_app_key_cb(netdiag_key_cb, NULL);
    refresh_link_badge();
    refresh_tool_sidebar();
    s_poll_tmr = lv_timer_create(poll_cb, 80, NULL);

    /* Open directly with Net Info health check */
    s_tool = TOOL_INFO;
    select_tool(TOOL_INFO, true);
}

void app_netdiag_destroy(void)
{
    ui_shell_set_app_key_cb(NULL, NULL);
    if (s_poll_tmr) {
        lv_timer_delete(s_poll_tmr);
        s_poll_tmr = NULL;
    }

    s_editing = false;
    s_link_lbl = s_target_bar = s_target_prompt = s_target_lbl = s_status_lbl = NULL;
    s_log_vp = NULL;
    for (int i = 0; i < TOOL_COUNT; i++) s_tool_rows[i] = s_tool_nums[i] = s_tool_lbls[i] = NULL;

    /* Non-blocking cancel: invalidate generation immediately so stale workers drop output
     * and the last exiting worker frees s_lines if still running. */
    if (s_log_mtx) {
        xSemaphoreTake(s_log_mtx, portMAX_DELAY);
        s_active_gen++;
        if (s_active_job) {
            s_active_job->cancel = true;
            s_active_job = NULL;
        }
        s_running = false;
        s_root    = NULL;
        if (s_worker_cnt == 0 && s_lines != NULL) {
            free(s_lines);
            s_lines  = NULL;
            s_line_n = 0;
        }
        xSemaphoreGive(s_log_mtx);
    } else {
        s_root = NULL;
    }
}
