#pragma once

#include <stddef.h>
#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Ensure /sdcard/Gadget3000/ssh exists and provision a test ECDSA-256 keypair
 * ONLY if no keypair (id_ecdsa / id_rsa) already exists on the SD card.
 * Never overwrites user-replaced keys. */
esp_err_t g3k_ssh_key_ensure_test_key(void);

/* Read active SSH public key from SD card (checks id_ecdsa.pub, id_rsa.pub, id_ed25519.pub).
 * Returns true if found and writes trimmed public key line to pub_out and file path to path_out. */
bool g3k_ssh_key_read_pub(char *pub_out, size_t pub_sz, char *path_out, size_t path_sz);

/* Find active SSH private+public key pair paths supported by libssh2 (ECDSA or RSA PEM).
 * Returns true if a usable private key exists on SD card. */
bool g3k_ssh_key_find_pair(char *priv_out, size_t priv_sz, char *pub_out, size_t pub_sz);

/* Short label for UI menus (e.g. "ECDSA", "RSA", "Ed25519", or "None"). */
const char *g3k_ssh_key_type_label(void);

#ifdef __cplusplus
}
#endif
