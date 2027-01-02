#include "core/iphone_usbmux.h"
#include "core/sys_state.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"

#include "mbedtls/base64.h"
#include "mbedtls/ctr_drbg.h"
#include "mbedtls/entropy.h"
#include "mbedtls/error.h"
#include "mbedtls/pk.h"
#include "mbedtls/rsa.h"
#include "mbedtls/ssl.h"
#include "mbedtls/x509_crt.h"

static const char *TAG = "iphone_usbmux";

#define IPHONE_PAIR_DIR       "/sdcard/Gadget3000/iphone"
#define IPHONE_NVS_NS         "iph_pair"

#define MUX_PROTO_VERSION     0u
#define MUX_PROTO_CONTROL     1u
#define MUX_PROTO_SETUP       2u
#define MUX_PROTO_TCP         6u
#define MUX_MAGIC_V2          0xFEEDFACEu
#define LOCKDOWN_PORT         62078u

#define TCP_FIN               0x01u
#define TCP_SYN               0x02u
#define TCP_RST               0x04u
#define TCP_PSH               0x08u
#define TCP_ACK               0x10u

#define MUX_TCP_RX_CAP        (32 * 1024)
#define MUX_TCP_CHUNK_MAX     3500
#define PEM_BUF_SZ            2400
#define PLIST_BUF_SZ          (16 * 1024)

/* Big-endian helpers */
static inline uint16_t rd_be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static inline uint32_t rd_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}

static inline void wr_be16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)(v & 0xFF);
}

static inline void wr_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)(v & 0xFF);
}

static void *ps_calloc(size_t n, size_t sz)
{
    void *p = heap_caps_calloc(n, sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p) p = calloc(n, sz);
    return p;
}

/* ==================== Persisted PairRecord ==================== */
typedef struct {
    char udid[64];
    char host_id[48];
    char system_buid[48];
    char root_key_pem[PEM_BUF_SZ];
    char root_cert_pem[PEM_BUF_SZ];
    char host_key_pem[PEM_BUF_SZ];
    char host_cert_pem[PEM_BUF_SZ];
    char device_cert_pem[PEM_BUF_SZ];
    char escrow_bag_b64[512];
} iphone_pair_record_t;

static void sanitize_udid(const char *udid, char *out, size_t out_sz)
{
    size_t pos = 0;
    for (size_t i = 0; udid && udid[i] && pos + 1 < out_sz; i++) {
        unsigned char c = (unsigned char)udid[i];
        if (isalnum(c) || c == '-' || c == '_') {
            out[pos++] = (char)toupper(c);
        }
    }
    if (pos == 0 && out_sz > 1) {
        snprintf(out, out_sz, "DEFAULT");
    } else {
        out[pos] = '\0';
    }
}

static void make_pair_path(const char *udid, char *path, size_t path_sz)
{
    char safe[64];
    sanitize_udid(udid, safe, sizeof(safe));
    snprintf(path, path_sz, "%s/%s.pair", IPHONE_PAIR_DIR, safe);
}

static void ensure_pair_dir(void)
{
    mkdir("/sdcard/Gadget3000", 0755);
    mkdir(IPHONE_PAIR_DIR, 0755);
}

static void json_copy_str(const cJSON *obj, const char *key, char *dst, size_t dst_sz)
{
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (cJSON_IsString(it) && it->valuestring) {
        snprintf(dst, dst_sz, "%s", it->valuestring);
    }
}

static bool pair_record_from_json(const char *json_str, iphone_pair_record_t *rec)
{
    if (!json_str || !rec) return false;
    cJSON *root = cJSON_Parse(json_str);
    if (!root || !cJSON_IsObject(root)) {
        if (root) cJSON_Delete(root);
        return false;
    }
    memset(rec, 0, sizeof(*rec));
    json_copy_str(root, "udid",           rec->udid,            sizeof(rec->udid));
    json_copy_str(root, "host_id",        rec->host_id,         sizeof(rec->host_id));
    json_copy_str(root, "system_buid",    rec->system_buid,     sizeof(rec->system_buid));
    json_copy_str(root, "root_key_pem",   rec->root_key_pem,    sizeof(rec->root_key_pem));
    json_copy_str(root, "root_cert_pem",  rec->root_cert_pem,   sizeof(rec->root_cert_pem));
    json_copy_str(root, "host_key_pem",   rec->host_key_pem,    sizeof(rec->host_key_pem));
    json_copy_str(root, "host_cert_pem",  rec->host_cert_pem,   sizeof(rec->host_cert_pem));
    json_copy_str(root, "device_cert_pem",rec->device_cert_pem, sizeof(rec->device_cert_pem));
    json_copy_str(root, "escrow_bag_b64", rec->escrow_bag_b64,  sizeof(rec->escrow_bag_b64));
    cJSON_Delete(root);

    return rec->host_id[0] != '\0' && rec->system_buid[0] != '\0' &&
           rec->host_key_pem[0] != '\0' && rec->host_cert_pem[0] != '\0';
}

static char *pair_record_to_json(const iphone_pair_record_t *rec)
{
    cJSON *root = cJSON_CreateObject();
    if (!root) return NULL;
    cJSON_AddStringToObject(root, "udid",            rec->udid);
    cJSON_AddStringToObject(root, "host_id",         rec->host_id);
    cJSON_AddStringToObject(root, "system_buid",     rec->system_buid);
    cJSON_AddStringToObject(root, "root_key_pem",    rec->root_key_pem);
    cJSON_AddStringToObject(root, "root_cert_pem",   rec->root_cert_pem);
    cJSON_AddStringToObject(root, "host_key_pem",    rec->host_key_pem);
    cJSON_AddStringToObject(root, "host_cert_pem",   rec->host_cert_pem);
    cJSON_AddStringToObject(root, "device_cert_pem", rec->device_cert_pem);
    cJSON_AddStringToObject(root, "escrow_bag_b64",  rec->escrow_bag_b64);
    char *str = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return str;
}

static bool pair_record_load(const char *udid, iphone_pair_record_t *rec)
{
    if (!udid || !udid[0] || !rec) return false;

    /* 1. Try SD card primary storage: /sdcard/Gadget3000/iphone/<UDID>.pair */
    char path[160];
    make_pair_path(udid, path, sizeof(path));
    FILE *f = fopen(path, "rb");
    if (f) {
        fseek(f, 0, SEEK_END);
        long sz = ftell(f);
        fseek(f, 0, SEEK_SET);
        if (sz > 0 && sz < 32768) {
            char *buf = ps_calloc(1, (size_t)sz + 1);
            if (buf) {
                size_t rd = fread(buf, 1, (size_t)sz, f);
                buf[rd] = '\0';
                bool ok = pair_record_from_json(buf, rec);
                free(buf);
                fclose(f);
                if (ok) {
                    ESP_LOGI(TAG, "Loaded PairRecord from SD: %s (HostID=%s)", path, rec->host_id);
                    return true;
                }
            }
        }
        fclose(f);
    }

    /* 2. Fallback to NVS (most recent paired iPhone) */
    nvs_handle_t h;
    if (nvs_open(IPHONE_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        char saved_udid[64] = {0};
        size_t ulen = sizeof(saved_udid);
        char safe[64];
        sanitize_udid(udid, safe, sizeof(safe));
        if (nvs_get_str(h, "udid", saved_udid, &ulen) == ESP_OK && strcmp(saved_udid, safe) == 0) {
            size_t blen = 0;
            if (nvs_get_blob(h, "rec", NULL, &blen) == ESP_OK && blen > 0 && blen < 32768) {
                char *buf = ps_calloc(1, blen + 1);
                if (buf) {
                    if (nvs_get_blob(h, "rec", buf, &blen) == ESP_OK) {
                        buf[blen] = '\0';
                        bool ok = pair_record_from_json(buf, rec);
                        free(buf);
                        nvs_close(h);
                        if (ok) {
                            ESP_LOGI(TAG, "Loaded PairRecord from NVS (HostID=%s)", rec->host_id);
                            return true;
                        }
                    } else {
                        free(buf);
                    }
                }
            }
        }
        nvs_close(h);
    }
    return false;
}

static esp_err_t pair_record_save(const iphone_pair_record_t *rec)
{
    if (!rec || !rec->udid[0]) return ESP_ERR_INVALID_ARG;
    char *json = pair_record_to_json(rec);
    if (!json) return ESP_ERR_NO_MEM;
    size_t jlen = strlen(json);

    esp_err_t res = ESP_FAIL;

    /* 1. Persist to SD card (atomic write + fsync) */
    g3k_state_lock();
    bool sd_ok = g3k_state_get()->sdcard.mounted;
    g3k_state_unlock();

    if (sd_ok) {
        ensure_pair_dir();
        char path[160], tmp[176];
        make_pair_path(rec->udid, path, sizeof(path));
        snprintf(tmp, sizeof(tmp), "%s.tmp", path);
        FILE *f = fopen(tmp, "wb");
        if (f) {
            size_t wr = fwrite(json, 1, jlen, f);
            fflush(f);
            fsync(fileno(f));
            fclose(f);
            if (wr == jlen) {
                remove(path);
                if (rename(tmp, path) == 0) {
                    ESP_LOGI(TAG, "Saved PairRecord to SD: %s (%u bytes)", path, (unsigned)jlen);
                    res = ESP_OK;
                } else {
                    remove(tmp);
                }
            } else {
                remove(tmp);
            }
        }
    }

    /* 2. Mirror to NVS so pairing survives even without SD card */
    nvs_handle_t h;
    if (nvs_open(IPHONE_NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        char safe[64];
        sanitize_udid(rec->udid, safe, sizeof(safe));
        if (nvs_set_str(h, "udid", safe) == ESP_OK &&
            nvs_set_blob(h, "rec", json, jlen) == ESP_OK &&
            nvs_commit(h) == ESP_OK) {
            ESP_LOGI(TAG, "Mirrored PairRecord to NVS (%u bytes)", (unsigned)jlen);
            if (res != ESP_OK) res = ESP_OK;
        }
        nvs_close(h);
    }

    free(json);
    return res;
}

bool iphone_usbmux_has_pair_record(const char *udid)
{
    if (!udid || !udid[0]) return false;
    char path[160];
    make_pair_path(udid, path, sizeof(path));
    struct stat st;
    if (stat(path, &st) == 0 && st.st_size > 100) return true;

    nvs_handle_t h;
    if (nvs_open(IPHONE_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        char saved_udid[64] = {0};
        size_t ulen = sizeof(saved_udid);
        char safe[64];
        sanitize_udid(udid, safe, sizeof(safe));
        bool match = (nvs_get_str(h, "udid", saved_udid, &ulen) == ESP_OK && strcmp(saved_udid, safe) == 0);
        nvs_close(h);
        if (match) return true;
    }
    return false;
}

esp_err_t iphone_usbmux_forget_pair(const char *udid)
{
    if (!udid || !udid[0]) return ESP_ERR_INVALID_ARG;
    char path[160];
    make_pair_path(udid, path, sizeof(path));
    remove(path);

    nvs_handle_t h;
    if (nvs_open(IPHONE_NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        char saved_udid[64] = {0};
        size_t ulen = sizeof(saved_udid);
        char safe[64];
        sanitize_udid(udid, safe, sizeof(safe));
        if (nvs_get_str(h, "udid", saved_udid, &ulen) == ESP_OK && strcmp(saved_udid, safe) == 0) {
            nvs_erase_all(h);
            nvs_commit(h);
        }
        nvs_close(h);
    }
    ESP_LOGI(TAG, "Cleared PairRecord for UDID=%s", udid);
    return ESP_OK;
}

/* ==================== Minimal usbmux v2 + Pseudo-TCP Transport ==================== */
typedef struct {
    uint32_t                gen;
    const iphone_usbmux_io_t *io;

    int      mux_ver;     /* 0=init, 1=v1, 2=v2 */
    uint16_t mux_tx_seq;
    uint16_t mux_rx_seq;

    /* Single TCP stream to lockdownd:62078 */
    bool     tcp_open;
    uint16_t sport;
    uint16_t dport;
    uint32_t tx_seq;
    uint32_t rx_seq;
    uint32_t rx_win;

    /* Linear stream RX buffer (PSRAM) */
    uint8_t *rx_buf;
    size_t   rx_len;
    size_t   rx_cap;

    /* Scratch USB packet buffers */
    uint8_t *pkt_tx;
    uint8_t *pkt_rx;

    /* Optional TLS overlay */
    bool                     tls_active;
    mbedtls_ssl_context      ssl;
    mbedtls_ssl_config       ssl_conf;
    mbedtls_x509_crt         host_crt;
    mbedtls_pk_context       host_key;
    mbedtls_entropy_context  entropy;
    mbedtls_ctr_drbg_context ctr_drbg;
} mux_ctx_t;

static int mux_send_raw(mux_ctx_t *m, uint32_t proto, const void *hdr, size_t hdr_len,
                        const void *payload, size_t pay_len)
{
    size_t mhdr_sz = (m->mux_ver < 2) ? 8 : 16;
    size_t total   = mhdr_sz + hdr_len + pay_len;
    if (total > 4096) return -1;

    uint8_t *buf = m->pkt_tx;
    wr_be32(buf + 0, proto);
    wr_be32(buf + 4, (uint32_t)total);
    if (m->mux_ver >= 2) {
        wr_be32(buf + 8, MUX_MAGIC_V2);
        if (proto == MUX_PROTO_SETUP) {
            m->mux_tx_seq = 0;
            m->mux_rx_seq = 0xFFFF;
        }
        wr_be16(buf + 12, m->mux_tx_seq);
        wr_be16(buf + 14, m->mux_rx_seq);
        m->mux_tx_seq++;
    }
    if (hdr && hdr_len > 0) memcpy(buf + mhdr_sz, hdr, hdr_len);
    if (payload && pay_len > 0) memcpy(buf + mhdr_sz + hdr_len, payload, pay_len);

    return m->io->usb_send(m->gen, buf, total, 2000);
}

static int mux_send_tcp_seg(mux_ctx_t *m, uint8_t flags, const uint8_t *data, size_t len)
{
    uint8_t th[20];
    memset(th, 0, sizeof(th));
    wr_be16(th + 0,  m->sport);
    wr_be16(th + 2,  m->dport);
    wr_be32(th + 4,  m->tx_seq);
    wr_be32(th + 8,  m->rx_seq);
    th[12] = (uint8_t)((sizeof(th) / 4) << 4); /* data offset = 5 (20 bytes) */
    th[13] = flags;
    wr_be16(th + 14, (uint16_t)(m->rx_win >> 8)); /* usbmux shifts th_win by 8 */

    int r = mux_send_raw(m, MUX_PROTO_TCP, th, sizeof(th), data, len);
    if (r < 0) return -1;
    if (flags & (TCP_SYN | TCP_FIN)) m->tx_seq += 1;
    m->tx_seq += (uint32_t)len;
    return (int)len;
}

/* Reads and dispatches one USB packet from usbmux Bulk IN.
 * Returns: >0 bytes received, 0 timeout, -1 fatal/closed. */
static int mux_pump_one(mux_ctx_t *m, uint32_t timeout_ms, uint8_t *out_tcp_flags)
{
    if (out_tcp_flags) *out_tcp_flags = 0;
    int n = m->io->usb_recv(m->gen, m->pkt_rx, 4096, timeout_ms);
    if (n <= 0) return n;

    const uint8_t *p = m->pkt_rx;
    size_t rem = (size_t)n;

    while (rem >= 8) {
        uint32_t proto = rd_be32(p + 0);
        uint32_t plen  = rd_be32(p + 4);
        if (plen < 8 || plen > rem) {
            ESP_LOGW(TAG, "usbmux malformed pkt proto=%lu len=%lu rem=%u",
                     (unsigned long)proto, (unsigned long)plen, (unsigned)rem);
            break;
        }

        size_t hdr_off = 8;
        if (proto != MUX_PROTO_VERSION && m->mux_ver >= 2 && plen >= 16) {
            m->mux_rx_seq = rd_be16(p + 12);
            hdr_off = 16;
        }

        const uint8_t *body = p + hdr_off;
        size_t body_len = plen - hdr_off;

        if (proto == MUX_PROTO_VERSION && body_len >= 8) {
            uint32_t major = rd_be32(body + 0);
            uint32_t minor = rd_be32(body + 4);
            ESP_LOGI(TAG, "usbmux version reply: v%lu.%lu", (unsigned long)major, (unsigned long)minor);
            m->mux_ver = (int)major;
            if (m->mux_ver >= 2) {
                uint8_t setup_val = 0x07;
                mux_send_raw(m, MUX_PROTO_SETUP, NULL, 0, &setup_val, 1);
            }
        } else if (proto == MUX_PROTO_CONTROL && body_len > 1) {
            ESP_LOGI(TAG, "usbmux ctrl[%u]: %.*s", (unsigned)body[0], (int)(body_len - 1), (const char *)(body + 1));
        } else if (proto == MUX_PROTO_TCP && body_len >= 20) {
            uint16_t rx_sport = rd_be16(body + 0);
            uint16_t rx_dport = rd_be16(body + 2);
            uint32_t seq      = rd_be32(body + 4);
            uint8_t  doff     = (uint8_t)((body[12] >> 4) * 4);
            uint8_t  flags    = body[13];

            if (rx_dport == m->sport && rx_sport == m->dport && doff >= 20 && doff <= body_len) {
                if (out_tcp_flags) *out_tcp_flags |= flags;
                const uint8_t *pay = body + doff;
                size_t pay_len     = body_len - doff;

                if (flags & TCP_RST) {
                    ESP_LOGW(TAG, "usbmux TCP RST from iPhone (reason='%.*s')",
                             (int)(pay_len > 96 ? 96 : pay_len), (const char *)pay);
                    m->tcp_open = false;
                    return -1;
                }
                if ((flags & (TCP_SYN | TCP_ACK)) == (TCP_SYN | TCP_ACK)) {
                    m->rx_seq = seq + 1;
                }
                if (pay_len > 0) {
                    size_t avail = m->rx_cap - m->rx_len;
                    size_t take  = pay_len < avail ? pay_len : avail;
                    if (take > 0) {
                        memcpy(m->rx_buf + m->rx_len, pay, take);
                        m->rx_len += take;
                    }
                    m->rx_seq = seq + (uint32_t)pay_len;
                    mux_send_tcp_seg(m, TCP_ACK, NULL, 0);
                }
                if (flags & TCP_FIN) {
                    m->rx_seq += 1;
                    mux_send_tcp_seg(m, TCP_ACK, NULL, 0);
                    m->tcp_open = false;
                }
            }
        }

        p   += plen;
        rem -= plen;
    }
    return n;
}

static bool mux_handshake_version(mux_ctx_t *m)
{
    uint8_t vh[12];
    wr_be32(vh + 0, 2); /* major = 2 */
    wr_be32(vh + 4, 0); /* minor = 0 */
    wr_be32(vh + 8, 0); /* padding = 0 */

    m->mux_ver = 0;
    if (mux_send_raw(m, MUX_PROTO_VERSION, vh, sizeof(vh), NULL, 0) < 0) {
        ESP_LOGE(TAG, "usbmux failed to send version packet");
        return false;
    }

    int64_t deadline = esp_timer_get_time() + 3000000LL;
    while (m->mux_ver == 0 && m->io->is_alive(m->gen) && esp_timer_get_time() < deadline) {
        int r = mux_pump_one(m, 500, NULL);
        if (r < 0) return false;
    }
    if (m->mux_ver == 0) {
        ESP_LOGW(TAG, "usbmux version handshake timed out");
        return false;
    }
    /* Small settle pause after MUX_PROTO_SETUP */
    vTaskDelay(pdMS_TO_TICKS(50));
    return true;
}

static bool mux_tcp_connect(mux_ctx_t *m, uint16_t dport)
{
    static uint16_t s_port_counter = 2000;
    s_port_counter = (uint16_t)(2000 + ((s_port_counter - 1999) % 30000));

    m->sport    = s_port_counter;
    m->dport    = dport;
    m->tx_seq   = 0;
    m->rx_seq   = 0;
    m->rx_win   = 131072;
    m->rx_len   = 0;
    m->tcp_open = false;

    if (mux_send_tcp_seg(m, TCP_SYN, NULL, 0) < 0) return false;

    int64_t deadline = esp_timer_get_time() + 4000000LL;
    while (m->io->is_alive(m->gen) && esp_timer_get_time() < deadline) {
        uint8_t flags = 0;
        int r = mux_pump_one(m, 400, &flags);
        if (r < 0) return false;
        if ((flags & (TCP_SYN | TCP_ACK)) == (TCP_SYN | TCP_ACK)) {
            if (mux_send_tcp_seg(m, TCP_ACK, NULL, 0) < 0) return false;
            m->tcp_open = true;
            ESP_LOGI(TAG, "usbmux TCP connected %u -> %u", (unsigned)m->sport, (unsigned)m->dport);
            return true;
        }
    }
    ESP_LOGW(TAG, "usbmux TCP connect timeout to port %u", (unsigned)dport);
    return false;
}

static void mux_tcp_close(mux_ctx_t *m)
{
    if (m->tls_active) {
        mbedtls_ssl_close_notify(&m->ssl);
        mbedtls_ssl_free(&m->ssl);
        mbedtls_ssl_config_free(&m->ssl_conf);
        mbedtls_x509_crt_free(&m->host_crt);
        mbedtls_pk_free(&m->host_key);
        m->tls_active = false;
    }
    if (m->tcp_open && m->io->is_alive(m->gen)) {
        mux_send_tcp_seg(m, TCP_FIN | TCP_ACK, NULL, 0);
        m->tcp_open = false;
    }
    m->rx_len = 0;
}

static int mux_tcp_write_raw(mux_ctx_t *m, const uint8_t *data, size_t len)
{
    size_t sent = 0;
    while (sent < len) {
        if (!m->tcp_open || !m->io->is_alive(m->gen)) return -1;
        size_t chunk = len - sent;
        if (chunk > MUX_TCP_CHUNK_MAX) chunk = MUX_TCP_CHUNK_MAX;
        if (mux_send_tcp_seg(m, TCP_ACK, data + sent, chunk) < 0) return -1;
        sent += chunk;
    }
    return (int)sent;
}

static int mux_tcp_read_some(mux_ctx_t *m, uint8_t *out, size_t max_len, uint32_t timeout_ms)
{
    int64_t deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000LL;
    while (m->rx_len == 0) {
        if (!m->tcp_open || !m->io->is_alive(m->gen)) return -1;
        int64_t rem_us = deadline - esp_timer_get_time();
        if (rem_us <= 0) return 0; /* timeout */
        uint32_t wait_ms = (uint32_t)(rem_us / 1000LL);
        if (wait_ms > 250) wait_ms = 250;
        if (wait_ms == 0) wait_ms = 1;
        int r = mux_pump_one(m, wait_ms, NULL);
        if (r < 0) return -1;
    }

    size_t take = m->rx_len < max_len ? m->rx_len : max_len;
    memcpy(out, m->rx_buf, take);
    if (take < m->rx_len) {
        memmove(m->rx_buf, m->rx_buf + take, m->rx_len - take);
    }
    m->rx_len -= take;
    return (int)take;
}

/* ==================== mbedTLS BIO Callbacks over usbmux TCP ==================== */
static int tls_bio_send(void *ctx, const unsigned char *buf, size_t len)
{
    mux_ctx_t *m = (mux_ctx_t *)ctx;
    int r = mux_tcp_write_raw(m, buf, len);
    return (r < 0) ? MBEDTLS_ERR_SSL_INTERNAL_ERROR : r;
}

static int tls_bio_recv_timeout(void *ctx, unsigned char *buf, size_t len, uint32_t timeout)
{
    mux_ctx_t *m = (mux_ctx_t *)ctx;
    uint32_t tmo = (timeout == 0) ? 5000 : timeout;
    int r = mux_tcp_read_some(m, buf, len, tmo);
    if (r == 0) return MBEDTLS_ERR_SSL_TIMEOUT;
    if (r < 0)  return MBEDTLS_ERR_SSL_CONN_EOF;
    return r;
}

static bool mux_start_tls(mux_ctx_t *m, const iphone_pair_record_t *rec)
{
    mbedtls_ssl_init(&m->ssl);
    mbedtls_ssl_config_init(&m->ssl_conf);
    mbedtls_x509_crt_init(&m->host_crt);
    mbedtls_pk_init(&m->host_key);

    int ret = mbedtls_x509_crt_parse(&m->host_crt,
                                     (const unsigned char *)rec->host_cert_pem,
                                     strlen(rec->host_cert_pem) + 1);
    if (ret != 0) {
        ESP_LOGE(TAG, "TLS parse host_cert failed: -0x%04X", (unsigned)(-ret));
        goto fail;
    }

    ret = mbedtls_pk_parse_key(&m->host_key,
                               (const unsigned char *)rec->host_key_pem,
                               strlen(rec->host_key_pem) + 1,
                               NULL, 0,
                               mbedtls_ctr_drbg_random, &m->ctr_drbg);
    if (ret != 0) {
        ESP_LOGE(TAG, "TLS parse host_key failed: -0x%04X", (unsigned)(-ret));
        goto fail;
    }

    ret = mbedtls_ssl_config_defaults(&m->ssl_conf,
                                      MBEDTLS_SSL_IS_CLIENT,
                                      MBEDTLS_SSL_TRANSPORT_STREAM,
                                      MBEDTLS_SSL_PRESET_DEFAULT);
    if (ret != 0) goto fail;

    /* Skip peer time/CA validation so Tab5 works before NTP clock sync */
    mbedtls_ssl_conf_authmode(&m->ssl_conf, MBEDTLS_SSL_VERIFY_NONE);
    mbedtls_ssl_conf_rng(&m->ssl_conf, mbedtls_ctr_drbg_random, &m->ctr_drbg);
    mbedtls_ssl_conf_read_timeout(&m->ssl_conf, 6000);
    mbedtls_ssl_conf_min_tls_version(&m->ssl_conf, MBEDTLS_SSL_VERSION_TLS1_2);

    ret = mbedtls_ssl_conf_own_cert(&m->ssl_conf, &m->host_crt, &m->host_key);
    if (ret != 0) {
        ESP_LOGE(TAG, "TLS conf_own_cert failed: -0x%04X", (unsigned)(-ret));
        goto fail;
    }

    ret = mbedtls_ssl_setup(&m->ssl, &m->ssl_conf);
    if (ret != 0) goto fail;

    mbedtls_ssl_set_bio(&m->ssl, m, tls_bio_send, NULL, tls_bio_recv_timeout);

    while ((ret = mbedtls_ssl_handshake(&m->ssl)) != 0) {
        if (ret != MBEDTLS_ERR_SSL_WANT_READ && ret != MBEDTLS_ERR_SSL_WANT_WRITE) {
            ESP_LOGE(TAG, "lockdownd TLS handshake failed: -0x%04X", (unsigned)(-ret));
            goto fail;
        }
        if (!m->io->is_alive(m->gen)) goto fail;
    }

    m->tls_active = true;
    ESP_LOGI(TAG, "lockdownd TLS 1.2 handshake succeeded (cipher=%s)", mbedtls_ssl_get_ciphersuite(&m->ssl));
    return true;

fail:
    mbedtls_ssl_free(&m->ssl);
    mbedtls_ssl_config_free(&m->ssl_conf);
    mbedtls_x509_crt_free(&m->host_crt);
    mbedtls_pk_free(&m->host_key);
    return false;
}

/* ==================== Stream I/O (Plain TCP or TLS) + lockdownd Plist Framing ==================== */
static bool stream_write_all(mux_ctx_t *m, const uint8_t *buf, size_t len)
{
    if (!m->tls_active) {
        return mux_tcp_write_raw(m, buf, len) == (int)len;
    }
    size_t sent = 0;
    while (sent < len) {
        int r = mbedtls_ssl_write(&m->ssl, buf + sent, len - sent);
        if (r > 0) {
            sent += (size_t)r;
        } else if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) {
            if (!m->io->is_alive(m->gen)) return false;
        } else {
            return false;
        }
    }
    return true;
}

static bool stream_read_exact(mux_ctx_t *m, uint8_t *buf, size_t len, uint32_t timeout_ms)
{
    size_t got = 0;
    int64_t deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000LL;
    while (got < len) {
        if (!m->io->is_alive(m->gen)) return false;
        int64_t rem_us = deadline - esp_timer_get_time();
        if (rem_us <= 0) return false;
        uint32_t wait_ms = (uint32_t)(rem_us / 1000LL);
        if (wait_ms == 0) wait_ms = 1;

        int r;
        if (!m->tls_active) {
            r = mux_tcp_read_some(m, buf + got, len - got, wait_ms);
            if (r < 0) return false;
            if (r > 0) got += (size_t)r;
        } else {
            r = mbedtls_ssl_read(&m->ssl, buf + got, len - got);
            if (r > 0) {
                got += (size_t)r;
            } else if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) {
                continue;
            } else {
                return false;
            }
        }
    }
    return true;
}

static bool lockdown_send_plist(mux_ctx_t *m, const char *xml)
{
    size_t xlen = strlen(xml);
    uint8_t *frame = ps_calloc(1, 4 + xlen);
    if (!frame) return false;
    wr_be32(frame, (uint32_t)xlen);
    memcpy(frame + 4, xml, xlen);
    bool ok = stream_write_all(m, frame, 4 + xlen);
    free(frame);
    return ok;
}

static int lockdown_recv_plist(mux_ctx_t *m, char *out, size_t max_sz, uint32_t timeout_ms)
{
    uint8_t hdr[4];
    if (!stream_read_exact(m, hdr, 4, timeout_ms)) return -1;
    uint32_t plen = rd_be32(hdr);
    if (plen == 0 || plen + 1 > max_sz) {
        ESP_LOGE(TAG, "lockdownd invalid plist len=%lu", (unsigned long)plen);
        return -1;
    }
    if (!stream_read_exact(m, (uint8_t *)out, plen, timeout_ms)) return -1;
    out[plen] = '\0';
    return (int)plen;
}

/* ==================== Minimal XML Plist Extractors ==================== */
static const char *plist_find_key_val(const char *xml, const char *key)
{
    char pat[80];
    snprintf(pat, sizeof(pat), "<key>%s</key>", key);
    const char *p = strstr(xml, pat);
    if (!p) return NULL;
    p += strlen(pat);
    while (*p && isspace((unsigned char)*p)) p++;
    return p;
}

static bool plist_get_string(const char *xml, const char *key, char *out, size_t out_sz)
{
    const char *p = plist_find_key_val(xml, key);
    if (!p || strncmp(p, "<string>", 8) != 0) return false;
    p += 8;
    const char *e = strstr(p, "</string>");
    if (!e) return false;
    size_t n = (size_t)(e - p);
    if (n >= out_sz) n = out_sz - 1;
    memcpy(out, p, n);
    out[n] = '\0';
    return true;
}

static bool plist_get_data_b64(const char *xml, const char *key, char *out, size_t out_sz)
{
    const char *p = plist_find_key_val(xml, key);
    if (!p || strncmp(p, "<data>", 6) != 0) return false;
    p += 6;
    const char *e = strstr(p, "</data>");
    if (!e) return false;
    size_t pos = 0;
    while (p < e && pos + 1 < out_sz) {
        if (!isspace((unsigned char)*p)) out[pos++] = *p;
        p++;
    }
    out[pos] = '\0';
    return pos > 0;
}

static bool plist_get_bool(const char *xml, const char *key)
{
    const char *p = plist_find_key_val(xml, key);
    return p && strncmp(p, "<true/>", 7) == 0;
}

/* ==================== UUID & X.509 PairRecord Generator (mbedTLS) ==================== */
static void generate_uuid_v4(char out[40])
{
    uint8_t b[16];
    esp_fill_random(b, sizeof(b));
    b[6] = (uint8_t)((b[6] & 0x0Fu) | 0x40u);
    b[8] = (uint8_t)((b[8] & 0x3Fu) | 0x80u);
    snprintf(out, 40,
             "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X",
             b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7],
             b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
}

static bool gen_rsa2048_key(mbedtls_pk_context *pk, mbedtls_ctr_drbg_context *drbg,
                            char *pem_out, size_t pem_sz)
{
    mbedtls_pk_init(pk);
    if (mbedtls_pk_setup(pk, mbedtls_pk_info_from_type(MBEDTLS_PK_RSA)) != 0) return false;
    if (mbedtls_rsa_gen_key(mbedtls_pk_rsa(*pk), mbedtls_ctr_drbg_random, drbg, 2048, 65537) != 0) {
        mbedtls_pk_free(pk);
        return false;
    }
    if (mbedtls_pk_write_key_pem(pk, (unsigned char *)pem_out, pem_sz) != 0) {
        mbedtls_pk_free(pk);
        return false;
    }
    return true;
}

static bool sign_x509_cert(mbedtls_pk_context *subject_key, mbedtls_pk_context *issuer_key,
                           const char *subject_dn, const char *issuer_dn,
                           uint8_t serial_byte, bool is_ca,
                           mbedtls_ctr_drbg_context *drbg,
                           char *pem_out, size_t pem_sz)
{
    mbedtls_x509write_cert crt;
    mbedtls_x509write_crt_init(&crt);
    mbedtls_x509write_crt_set_version(&crt, MBEDTLS_X509_CRT_VERSION_3);
    mbedtls_x509write_crt_set_md_alg(&crt, MBEDTLS_MD_SHA256);
    mbedtls_x509write_crt_set_subject_key(&crt, subject_key);
    mbedtls_x509write_crt_set_issuer_key(&crt, issuer_key);

    bool ok = false;
    uint8_t serial[4] = { 0x01, 0x23, 0x45, serial_byte };
    if (mbedtls_x509write_crt_set_subject_name(&crt, subject_dn) != 0) goto out;
    if (mbedtls_x509write_crt_set_issuer_name(&crt, issuer_dn) != 0) goto out;
    if (mbedtls_x509write_crt_set_serial_raw(&crt, serial, sizeof(serial)) != 0) goto out;
    if (mbedtls_x509write_crt_set_validity(&crt, "20200101000000", "20360101000000") != 0) goto out;
    if (mbedtls_x509write_crt_set_basic_constraints(&crt, is_ca ? 1 : 0, is_ca ? 0 : -1) != 0) goto out;
    if (mbedtls_x509write_crt_set_subject_key_identifier(&crt) != 0) goto out;
    if (!is_ca) {
        if (mbedtls_x509write_crt_set_authority_key_identifier(&crt) != 0) goto out;
        if (mbedtls_x509write_crt_set_key_usage(&crt, MBEDTLS_X509_KU_DIGITAL_SIGNATURE |
                                                      MBEDTLS_X509_KU_KEY_ENCIPHERMENT) != 0) goto out;
    } else {
        if (mbedtls_x509write_crt_set_key_usage(&crt, MBEDTLS_X509_KU_KEY_CERT_SIGN |
                                                      MBEDTLS_X509_KU_CRL_SIGN) != 0) goto out;
    }

    if (mbedtls_x509write_crt_pem(&crt, (unsigned char *)pem_out, pem_sz,
                                  mbedtls_ctr_drbg_random, drbg) != 0) goto out;
    ok = true;

out:
    mbedtls_x509write_crt_free(&crt);
    return ok;
}

static bool generate_pair_certs(const char *udid, const char *dev_pub_pem,
                                mbedtls_ctr_drbg_context *drbg,
                                iphone_pair_record_t *rec)
{
    memset(rec, 0, sizeof(*rec));
    snprintf(rec->udid, sizeof(rec->udid), "%s", udid);
    generate_uuid_v4(rec->host_id);
    generate_uuid_v4(rec->system_buid);

    mbedtls_pk_context root_pk, host_pk, dev_pk;
    mbedtls_pk_init(&root_pk);
    mbedtls_pk_init(&host_pk);
    mbedtls_pk_init(&dev_pk);

    bool ok = false;
    ESP_LOGI(TAG, "Generating RSA-2048 pairing keys for iPhone %s...", udid);
    if (!gen_rsa2048_key(&root_pk, drbg, rec->root_key_pem, sizeof(rec->root_key_pem))) {
        ESP_LOGE(TAG, "Failed to generate Root RSA key");
        goto cleanup;
    }
    if (!gen_rsa2048_key(&host_pk, drbg, rec->host_key_pem, sizeof(rec->host_key_pem))) {
        ESP_LOGE(TAG, "Failed to generate Host RSA key");
        goto cleanup;
    }

    int pr = mbedtls_pk_parse_public_key(&dev_pk,
                                         (const unsigned char *)dev_pub_pem,
                                         strlen(dev_pub_pem) + 1);
    if (pr != 0) {
        ESP_LOGE(TAG, "Failed to parse DevicePublicKey: -0x%04X", (unsigned)(-pr));
        goto cleanup;
    }

    if (!sign_x509_cert(&root_pk, &root_pk, "CN=Gadget3000 Root", "CN=Gadget3000 Root",
                        0x01, true, drbg, rec->root_cert_pem, sizeof(rec->root_cert_pem))) {
        ESP_LOGE(TAG, "Failed to sign RootCertificate");
        goto cleanup;
    }
    if (!sign_x509_cert(&host_pk, &root_pk, "CN=Gadget3000 Host", "CN=Gadget3000 Root",
                        0x02, false, drbg, rec->host_cert_pem, sizeof(rec->host_cert_pem))) {
        ESP_LOGE(TAG, "Failed to sign HostCertificate");
        goto cleanup;
    }
    if (!sign_x509_cert(&dev_pk, &root_pk, "CN=iPhone Device", "CN=Gadget3000 Root",
                        0x03, false, drbg, rec->device_cert_pem, sizeof(rec->device_cert_pem))) {
        ESP_LOGE(TAG, "Failed to sign DeviceCertificate");
        goto cleanup;
    }

    ESP_LOGI(TAG, "Generated X.509 PairRecord certs (HostID=%s)", rec->host_id);
    ok = true;

cleanup:
    mbedtls_pk_free(&root_pk);
    mbedtls_pk_free(&host_pk);
    mbedtls_pk_free(&dev_pk);
    return ok;
}

static bool b64_encode_str(const char *src, char *out, size_t out_sz)
{
    size_t olen = 0;
    int r = mbedtls_base64_encode((unsigned char *)out, out_sz, &olen,
                                  (const unsigned char *)src, strlen(src));
    if (r != 0 || olen >= out_sz) return false;
    out[olen] = '\0';
    return true;
}

/* ==================== lockdownd High-Level Protocol Steps ==================== */
static bool lockdown_get_device_pubkey(mux_ctx_t *m, char *resp_buf, char *pub_pem_out, size_t pub_pem_sz)
{
    static const char k_req[] =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
        "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">"
        "<plist version=\"1.0\"><dict>"
        "<key>Key</key><string>DevicePublicKey</string>"
        "<key>Label</key><string>Gadget3000</string>"
        "<key>Request</key><string>GetValue</string>"
        "</dict></plist>";

    if (!lockdown_send_plist(m, k_req)) return false;
    if (lockdown_recv_plist(m, resp_buf, PLIST_BUF_SZ, 4000) <= 0) return false;

    char err_str[48] = {0};
    if (plist_get_string(resp_buf, "Error", err_str, sizeof(err_str))) {
        ESP_LOGW(TAG, "GetValue(DevicePublicKey) error: %s", err_str);
        return false;
    }

    char *b64 = ps_calloc(1, 2048);
    if (!b64) return false;
    bool ok = false;
    if (plist_get_data_b64(resp_buf, "Value", b64, 2048)) {
        size_t olen = 0;
        if (mbedtls_base64_decode((unsigned char *)pub_pem_out, pub_pem_sz - 1, &olen,
                                  (const unsigned char *)b64, strlen(b64)) == 0 && olen > 32) {
            pub_pem_out[olen] = '\0';
            ok = true;
        }
    }
    free(b64);
    return ok;
}

static bool lockdown_do_pair(mux_ctx_t *m, char *req_buf, char *resp_buf,
                             iphone_pair_record_t *rec)
{
    char *root_b64 = ps_calloc(1, 3200);
    char *host_b64 = ps_calloc(1, 3200);
    char *dev_b64  = ps_calloc(1, 3200);
    if (!root_b64 || !host_b64 || !dev_b64) {
        free(root_b64); free(host_b64); free(dev_b64);
        return false;
    }

    bool b64_ok = b64_encode_str(rec->root_cert_pem,   root_b64, 3200) &&
                  b64_encode_str(rec->host_cert_pem,   host_b64, 3200) &&
                  b64_encode_str(rec->device_cert_pem, dev_b64,  3200);
    if (!b64_ok) {
        free(root_b64); free(host_b64); free(dev_b64);
        return false;
    }

    snprintf(req_buf, PLIST_BUF_SZ,
             "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
             "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">"
             "<plist version=\"1.0\"><dict>"
             "<key>Label</key><string>Gadget3000</string>"
             "<key>PairRecord</key><dict>"
             "<key>DeviceCertificate</key><data>%s</data>"
             "<key>HostCertificate</key><data>%s</data>"
             "<key>HostID</key><string>%s</string>"
             "<key>RootCertificate</key><data>%s</data>"
             "<key>SystemBUID</key><string>%s</string>"
             "</dict>"
             "<key>PairingOptions</key><dict>"
             "<key>ExtendedPairingErrors</key><true/>"
             "</dict>"
             "<key>Request</key><string>Pair</string>"
             "</dict></plist>",
             dev_b64, host_b64, rec->host_id, root_b64, rec->system_buid);

    free(root_b64);
    free(host_b64);
    free(dev_b64);

    /* Retry Pair loop while waiting for user to unlock iPhone and tap "Trust" */
    for (int attempt = 0; attempt < 60 && m->io->is_alive(m->gen); attempt++) {
        if (!lockdown_send_plist(m, req_buf)) return false;
        if (lockdown_recv_plist(m, resp_buf, PLIST_BUF_SZ, 6000) <= 0) return false;

        char err_str[64] = {0};
        if (!plist_get_string(resp_buf, "Error", err_str, sizeof(err_str))) {
            /* Success! Save EscrowBag if returned */
            plist_get_data_b64(resp_buf, "EscrowBag", rec->escrow_bag_b64, sizeof(rec->escrow_bag_b64));
            ESP_LOGI(TAG, "iPhone Pair SUCCEEDED!");
            return true;
        }

        ESP_LOGI(TAG, "iPhone Pair status: %s (attempt %d)", err_str, attempt + 1);
        if (strcmp(err_str, "PairingDialogResponsePending") == 0) {
            if (m->io->on_status) {
                m->io->on_status(m->gen, G3K_USB_NET_ST_TRUST_WAIT, false, "Tap Trust on iPhone");
            }
            vTaskDelay(pdMS_TO_TICKS(1500));
        } else if (strcmp(err_str, "PasswordProtected") == 0) {
            if (m->io->on_status) {
                m->io->on_status(m->gen, G3K_USB_NET_ST_TRUST_WAIT, false, "Unlock iPhone");
            }
            vTaskDelay(pdMS_TO_TICKS(1500));
        } else if (strcmp(err_str, "UserDeniedPairing") == 0) {
            if (m->io->on_status) {
                m->io->on_status(m->gen, G3K_USB_NET_ST_ERROR, false, "Trust Denied");
            }
            return false;
        } else {
            vTaskDelay(pdMS_TO_TICKS(1500));
        }
    }
    return false;
}

/* Returns: 0=OK, 1=InvalidHostID (need fresh pair), 2=PasswordProtected (retry), -1=IO error */
static int lockdown_start_session(mux_ctx_t *m, char *req_buf, char *resp_buf,
                                  const iphone_pair_record_t *rec)
{
    snprintf(req_buf, PLIST_BUF_SZ,
             "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
             "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">"
             "<plist version=\"1.0\"><dict>"
             "<key>HostID</key><string>%s</string>"
             "<key>Label</key><string>Gadget3000</string>"
             "<key>Request</key><string>StartSession</string>"
             "<key>SystemBUID</key><string>%s</string>"
             "</dict></plist>",
             rec->host_id, rec->system_buid);

    if (!lockdown_send_plist(m, req_buf)) return -1;
    if (lockdown_recv_plist(m, resp_buf, PLIST_BUF_SZ, 5000) <= 0) return -1;

    char err_str[64] = {0};
    if (plist_get_string(resp_buf, "Error", err_str, sizeof(err_str))) {
        ESP_LOGW(TAG, "StartSession error: %s", err_str);
        if (strcmp(err_str, "InvalidHostID") == 0 || strcmp(err_str, "PairProhibited") == 0) {
            return 1;
        }
        if (strcmp(err_str, "PasswordProtected") == 0) {
            return 2;
        }
        return -1;
    }

    char sess_id[64] = {0};
    plist_get_string(resp_buf, "SessionID", sess_id, sizeof(sess_id));
    bool want_ssl = plist_get_bool(resp_buf, "EnableSessionSSL");
    ESP_LOGI(TAG, "StartSession OK: SessionID=%s SSL=%d", sess_id, (int)want_ssl);

    if (want_ssl) {
        if (!mux_start_tls(m, rec)) {
            return 1; /* Cert mismatch or TLS failure -> force re-pair */
        }
    }

    /* Confirm session with a lightweight GetValue(ProductVersion) over TLS */
    static const char k_ver_req[] =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
        "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">"
        "<plist version=\"1.0\"><dict>"
        "<key>Key</key><string>ProductVersion</string>"
        "<key>Label</key><string>Gadget3000</string>"
        "<key>Request</key><string>GetValue</string>"
        "</dict></plist>";
    if (lockdown_send_plist(m, k_ver_req) && lockdown_recv_plist(m, resp_buf, PLIST_BUF_SZ, 4000) > 0) {
        char ios_ver[32] = {0};
        if (plist_get_string(resp_buf, "Value", ios_ver, sizeof(ios_ver))) {
            ESP_LOGI(TAG, "Authenticated with iPhone (iOS %s)", ios_ver);
        }
    }

    /* Clean StopSession */
    if (sess_id[0]) {
        snprintf(req_buf, PLIST_BUF_SZ,
                 "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
                 "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">"
                 "<plist version=\"1.0\"><dict>"
                 "<key>Label</key><string>Gadget3000</string>"
                 "<key>Request</key><string>StopSession</string>"
                 "<key>SessionID</key><string>%s</string>"
                 "</dict></plist>",
                 sess_id);
        lockdown_send_plist(m, req_buf);
        lockdown_recv_plist(m, resp_buf, PLIST_BUF_SZ, 1500);
    }
    return 0;
}

/* ==================== Public Session Entry Point ==================== */
esp_err_t iphone_usbmux_run_session(uint32_t gen, const char *udid, const iphone_usbmux_io_t *io)
{
    if (!udid || !udid[0] || !io || !io->is_alive || !io->usb_send || !io->usb_recv) {
        return ESP_ERR_INVALID_ARG;
    }

    mux_ctx_t *m = ps_calloc(1, sizeof(mux_ctx_t));
    iphone_pair_record_t *rec = ps_calloc(1, sizeof(iphone_pair_record_t));
    char *req_buf  = ps_calloc(1, PLIST_BUF_SZ);
    char *resp_buf = ps_calloc(1, PLIST_BUF_SZ);
    if (!m || !rec || !req_buf || !resp_buf) {
        free(m); free(rec); free(req_buf); free(resp_buf);
        return ESP_ERR_NO_MEM;
    }

    m->gen    = gen;
    m->io     = io;
    m->rx_cap = MUX_TCP_RX_CAP;
    m->rx_buf = ps_calloc(1, m->rx_cap);
    m->pkt_tx = ps_calloc(1, 4096);
    m->pkt_rx = ps_calloc(1, 4096);
    if (!m->rx_buf || !m->pkt_tx || !m->pkt_rx) {
        free(m->rx_buf); free(m->pkt_tx); free(m->pkt_rx);
        free(m); free(rec); free(req_buf); free(resp_buf);
        return ESP_ERR_NO_MEM;
    }

    mbedtls_entropy_init(&m->entropy);
    mbedtls_ctr_drbg_init(&m->ctr_drbg);
    const char *pers = "g3k_usbmux";
    mbedtls_ctr_drbg_seed(&m->ctr_drbg, mbedtls_entropy_func, &m->entropy,
                          (const unsigned char *)pers, strlen(pers));

    /* Persist usbmux v2 link sequence across retries for the same USB device generation */
    static uint32_t s_mux_gen = 0;
    static int      s_mux_ver = 0;
    static uint16_t s_mux_tx_seq = 0;
    static uint16_t s_mux_rx_seq = 0xFFFF;

    esp_err_t result = ESP_FAIL;

    if (s_mux_gen == gen && s_mux_ver > 0) {
        m->mux_ver    = s_mux_ver;
        m->mux_tx_seq = s_mux_tx_seq;
        m->mux_rx_seq = s_mux_rx_seq;
    } else {
        if (!mux_handshake_version(m)) {
            if (io->on_status) io->on_status(gen, G3K_USB_NET_ST_ERROR, false, "usbmux init failed");
            goto cleanup;
        }
        s_mux_gen = gen;
        s_mux_ver = m->mux_ver;
    }

    bool have_record = pair_record_load(udid, rec);

    /* Phase 1: If we already have a persisted PairRecord, validate & StartSession directly */
    if (have_record) {
        if (io->on_status) io->on_status(gen, G3K_USB_NET_ST_PAIRING, true, "Authenticating...");
        if (mux_tcp_connect(m, LOCKDOWN_PORT)) {
            int sr = lockdown_start_session(m, req_buf, resp_buf, rec);
            mux_tcp_close(m);
            if (sr == 0) {
                result = ESP_OK;
                goto cleanup;
            }
            if (sr == 1) {
                ESP_LOGW(TAG, "Persisted PairRecord rejected by iPhone — erasing & re-pairing");
                iphone_usbmux_forget_pair(udid);
                have_record = false;
            } else if (sr == 2) {
                if (io->on_status) io->on_status(gen, G3K_USB_NET_ST_TRUST_WAIT, true, "Unlock iPhone");
                goto cleanup;
            }
        }
    }

    /* Phase 2: Fresh pairing (generates RSA-2048 X.509 certs, waits for "Trust", persists to SD+NVS) */
    if (!have_record && io->is_alive(gen)) {
        if (io->on_status) io->on_status(gen, G3K_USB_NET_ST_PAIRING, false, "Generating keys...");
        if (!mux_tcp_connect(m, LOCKDOWN_PORT)) goto cleanup;

        char *dev_pub = ps_calloc(1, 2048);
        if (!dev_pub) {
            mux_tcp_close(m);
            goto cleanup;
        }
        bool got_pub = lockdown_get_device_pubkey(m, resp_buf, dev_pub, 2048);
        if (!got_pub) {
            free(dev_pub);
            mux_tcp_close(m);
            if (io->on_status) io->on_status(gen, G3K_USB_NET_ST_TRUST_WAIT, false, "Unlock iPhone");
            goto cleanup;
        }

        bool gen_ok = generate_pair_certs(udid, dev_pub, &m->ctr_drbg, rec);
        free(dev_pub);
        if (!gen_ok) {
            mux_tcp_close(m);
            if (io->on_status) io->on_status(gen, G3K_USB_NET_ST_ERROR, false, "Cert gen failed");
            goto cleanup;
        }

        if (io->on_status) io->on_status(gen, G3K_USB_NET_ST_TRUST_WAIT, false, "Tap Trust on iPhone");
        bool paired = lockdown_do_pair(m, req_buf, resp_buf, rec);
        if (!paired) {
            mux_tcp_close(m);
            goto cleanup;
        }

        /* Persist PairRecord immediately to SD card + NVS */
        pair_record_save(rec);

        /* Run StartSession + TLS to immediately unlock ipheth on this connection */
        int sr = lockdown_start_session(m, req_buf, resp_buf, rec);
        mux_tcp_close(m);
        if (sr == 0) {
            result = ESP_OK;
        }
    }

cleanup:
    mux_tcp_close(m);
    if (s_mux_gen == gen && m->mux_ver > 0) {
        s_mux_ver    = m->mux_ver;
        s_mux_tx_seq = m->mux_tx_seq;
        s_mux_rx_seq = m->mux_rx_seq;
    }
    mbedtls_ctr_drbg_free(&m->ctr_drbg);
    mbedtls_entropy_free(&m->entropy);
    free(m->rx_buf);
    free(m->pkt_tx);
    free(m->pkt_rx);
    free(m);
    free(rec);
    free(req_buf);
    free(resp_buf);
    return result;
}
