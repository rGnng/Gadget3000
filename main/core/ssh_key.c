#include "core/ssh_key.h"
#include "hal/hal_sdcard.h"
#include "app_config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <sys/stat.h>
#include "esp_random.h"
#include "esp_log.h"
#include "mbedtls/pk.h"
#include "mbedtls/ecp.h"
#include "mbedtls/ecdsa.h"
#include "mbedtls/base64.h"

static const char *TAG = "ssh_key";

static int hw_rng_cb(void *ctx, unsigned char *buf, size_t len)
{
    (void)ctx;
    esp_fill_random(buf, len);
    return 0;
}

static bool file_nonempty(const char *path)
{
    struct stat st;
    return path && stat(path, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 16;
}

static esp_err_t write_text_file(const char *path, const char *text)
{
    FILE *fp = fopen(path, "wb");
    if (!fp) return ESP_FAIL;
    size_t n = strlen(text);
    size_t w = fwrite(text, 1, n, fp);
    fflush(fp);
    fclose(fp);
    return (w == n) ? ESP_OK : ESP_FAIL;
}

static void put_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)(v & 0xFF);
}

/* Generate a unique per-device ECDSA P-256 keypair using ESP32-P4 hardware TRNG.
 * Writes PEM private key + OpenSSH public key to /sdcard/Gadget3000/ssh/. */
static esp_err_t generate_ecdsa_p256_on_sd(void)
{
    esp_err_t res = ESP_FAIL;
    mbedtls_pk_context pk;
    mbedtls_pk_init(&pk);

    if (mbedtls_pk_setup(&pk, mbedtls_pk_info_from_type(MBEDTLS_PK_ECKEY)) != 0) {
        goto done;
    }
    mbedtls_ecp_keypair *ec = mbedtls_pk_ec(pk);
    if (mbedtls_ecp_gen_key(MBEDTLS_ECP_DP_SECP256R1, ec, hw_rng_cb, NULL) != 0) {
        goto done;
    }

    unsigned char pem[1024];
    memset(pem, 0, sizeof(pem));
    if (mbedtls_pk_write_key_pem(&pk, pem, sizeof(pem)) != 0) {
        goto done;
    }

    /* Export uncompressed SEC1 EC point (0x04 || X(32) || Y(32) = 65 bytes) */
    uint8_t qbuf[65];
    size_t qlen = 0;
    if (mbedtls_ecp_point_write_binary(&ec->private_grp, &ec->private_Q,
                                       MBEDTLS_ECP_PF_UNCOMPRESSED,
                                       &qlen, qbuf, sizeof(qbuf)) != 0 || qlen != 65) {
        goto done;
    }

    /* OpenSSH wire format: string("ecdsa-sha2-nistp256") + string("nistp256") + string(Q[65]) */
    static const char ktype[] = "ecdsa-sha2-nistp256";
    static const char cname[] = "nistp256";
    uint8_t blob[4 + 19 + 4 + 8 + 4 + 65];
    size_t off = 0;
    put_be32(blob + off, 19); off += 4;
    memcpy(blob + off, ktype, 19); off += 19;
    put_be32(blob + off, 8);  off += 4;
    memcpy(blob + off, cname, 8);  off += 8;
    put_be32(blob + off, 65); off += 4;
    memcpy(blob + off, qbuf, 65);  off += 65;

    unsigned char b64[256];
    size_t b64_len = 0;
    if (mbedtls_base64_encode(b64, sizeof(b64), &b64_len, blob, off) != 0) {
        goto done;
    }
    b64[b64_len] = '\0';

    char pub_line[320];
    snprintf(pub_line, sizeof(pub_line), "%s %s gadget3000@tab5\n", ktype, (const char *)b64);

    if (write_text_file(G3K_SSH_PRIVKEY_PATH, (const char *)pem) == ESP_OK &&
        write_text_file(G3K_SSH_PUBKEY_PATH, pub_line) == ESP_OK) {
        ESP_LOGI(TAG, "Generated ECDSA-256 SSH keypair at %s", G3K_DIR_SSH);
        res = ESP_OK;
    } else {
        ESP_LOGW(TAG, "Failed to write SSH keypair to %s", G3K_DIR_SSH);
    }

done:
    mbedtls_pk_free(&pk);
    return res;
}

static bool is_broken_ec_pem(const char *path)
{
    FILE *fp = fopen(path, "rb");
    if (!fp) return false;
    char hdr[40] = {0};
    fread(hdr, 1, sizeof(hdr) - 1, fp);
    fclose(fp);
    /* Only heal legacy SEC1 EC PEM files rejected by mbedTLS (e.g. explicit curve params);
     * never touch valid keys, encrypted keys, RSA/Ed25519 keys, or OpenSSH-format keys. */
    if (strncmp(hdr, "-----BEGIN EC PRIVATE KEY-----", 30) != 0) return false;

    mbedtls_pk_context pk;
    mbedtls_pk_init(&pk);
    int rc = mbedtls_pk_parse_keyfile(&pk, path, NULL, hw_rng_cb, NULL);
    mbedtls_pk_free(&pk);
    return (rc == MBEDTLS_ERR_PK_KEY_INVALID_FORMAT);
}

esp_err_t g3k_ssh_key_ensure_test_key(void)
{
    if (!hal_sdcard_is_mounted()) return ESP_ERR_INVALID_STATE;

    mkdir(G3K_DIR_CONFIG, 0775);
    mkdir(G3K_DIR_SSH, 0775);

    if (file_nonempty(G3K_SSH_PRIVKEY_PATH) && is_broken_ec_pem(G3K_SSH_PRIVKEY_PATH)) {
        ESP_LOGW(TAG, "Legacy explicit-param EC key at %s rejected by mbedTLS; regenerating named_curve ECDSA-256 keypair",
                 G3K_SSH_PRIVKEY_PATH);
        return generate_ecdsa_p256_on_sd();
    }

    /* Never overwrite if the user already has any SSH key on SD card */
    if (file_nonempty(G3K_SSH_PRIVKEY_PATH) ||
        file_nonempty(G3K_SSH_PUBKEY_PATH) ||
        file_nonempty(G3K_DIR_SSH "/id_rsa") ||
        file_nonempty(G3K_DIR_SSH "/id_rsa.pub") ||
        file_nonempty(G3K_DIR_SSH "/id_ed25519") ||
        file_nonempty(G3K_DIR_SSH "/id_ed25519.pub")) {
        return ESP_OK;
    }

    return generate_ecdsa_p256_on_sd();
}

static const char *const s_pub_candidates[] = {
    G3K_SSH_PUBKEY_PATH,
    G3K_DIR_SSH "/id_rsa.pub",
    G3K_DIR_SSH "/id_ed25519.pub",
};

bool g3k_ssh_key_read_pub(char *pub_out, size_t pub_sz, char *path_out, size_t path_sz)
{
    if (pub_out && pub_sz) pub_out[0] = '\0';
    if (path_out && path_sz) path_out[0] = '\0';
    if (!hal_sdcard_is_mounted()) return false;

    g3k_ssh_key_ensure_test_key();

    for (size_t i = 0; i < sizeof(s_pub_candidates) / sizeof(s_pub_candidates[0]); i++) {
        const char *p = s_pub_candidates[i];
        if (!file_nonempty(p)) continue;
        FILE *fp = fopen(p, "rb");
        if (!fp) continue;
        if (pub_out && pub_sz > 1) {
            size_t rd = fread(pub_out, 1, pub_sz - 1, fp);
            pub_out[rd] = '\0';
            while (rd > 0 && (pub_out[rd - 1] == '\n' || pub_out[rd - 1] == '\r' || pub_out[rd - 1] == ' ')) {
                pub_out[--rd] = '\0';
            }
        }
        fclose(fp);
        if (path_out && path_sz > 0) snprintf(path_out, path_sz, "%s", p);
        return true;
    }
    return false;
}

bool g3k_ssh_key_find_pair(char *priv_out, size_t priv_sz, char *pub_out, size_t pub_sz)
{
    if (priv_out && priv_sz) priv_out[0] = '\0';
    if (pub_out && pub_sz) pub_out[0] = '\0';
    if (!hal_sdcard_is_mounted()) return false;

    g3k_ssh_key_ensure_test_key();

    /* libssh2 mbedTLS backend supports Ed25519, ECDSA, and RSA private keys */
    static const struct { const char *priv; const char *pub; } pairs[] = {
        { G3K_SSH_PRIVKEY_PATH,        G3K_SSH_PUBKEY_PATH },
        { G3K_DIR_SSH "/id_ed25519",   G3K_DIR_SSH "/id_ed25519.pub" },
        { G3K_DIR_SSH "/id_rsa",       G3K_DIR_SSH "/id_rsa.pub" },
    };
    for (size_t i = 0; i < sizeof(pairs) / sizeof(pairs[0]); i++) {
        if (file_nonempty(pairs[i].priv)) {
            if (priv_out && priv_sz) snprintf(priv_out, priv_sz, "%s", pairs[i].priv);
            if (pub_out && pub_sz) {
                if (file_nonempty(pairs[i].pub)) snprintf(pub_out, pub_sz, "%s", pairs[i].pub);
                else pub_out[0] = '\0';
            }
            return true;
        }
    }
    return false;
}

const char *g3k_ssh_key_type_label(void)
{
    if (!hal_sdcard_is_mounted()) return "No SD";
    if (file_nonempty(G3K_SSH_PUBKEY_PATH)) return "ECDSA";
    if (file_nonempty(G3K_DIR_SSH "/id_rsa.pub")) return "RSA";
    if (file_nonempty(G3K_DIR_SSH "/id_ed25519.pub")) return "Ed25519";
    return "ECDSA";
}
