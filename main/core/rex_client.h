#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "libssh2.h"

#ifdef __cplusplus
extern "C" {
#endif

#define REX_ID_MAX       64
#define REX_LABEL_MAX    48
#define REX_MAX_SESSIONS 16
#define REX_MAX_WINDOWS  16
#define REX_MAX_BLOCKS   32

typedef struct {
    char id[REX_ID_MAX];
    char label[REX_LABEL_MAX];
} rex_session_info_t;

typedef struct {
    char id[REX_ID_MAX];
    char label[REX_LABEL_MAX];
    char focused_block_id[REX_ID_MAX];
} rex_window_info_t;

typedef struct {
    char id[REX_ID_MAX];
    char window_id[REX_ID_MAX];
    char window_label[REX_LABEL_MAX];
    char label[REX_LABEL_MAX];
    char creator[40];
    char owner[REX_ID_MAX];
    char prog_state[16]; /* idle / working / blocked / done / error */
    char prog_title[48];
} rex_block_info_t;

typedef struct {
    bool connected;
    bool is_owner;
    char client_id[REX_ID_MAX];
    char session_id[REX_ID_MAX];
    char session_label[REX_LABEL_MAX];
    char window_id[REX_ID_MAX];
    char window_label[REX_LABEL_MAX];
    char block_id[REX_ID_MAX];
    char block_label[REX_LABEL_MAX];
    char prog_state[16];
    char prog_title[48];
    int  session_count;
    rex_session_info_t sessions[REX_MAX_SESSIONS];
    int  window_count;
    rex_window_info_t  windows[REX_MAX_WINDOWS];
    int  block_count;
    rex_block_info_t   blocks[REX_MAX_BLOCKS];
} rex_snapshot_t;

typedef enum {
    REX_CMD_NONE = 0,
    REX_CMD_SWITCH_SESSION, /* id1 = session_id */
    REX_CMD_SWITCH_BLOCK,   /* id1 = block_id */
    REX_CMD_NEXT_BLOCK,
    REX_CMD_PREV_BLOCK,
    REX_CMD_NEW_WINDOW,
    REX_CMD_NEW_SPLIT,
    REX_CMD_CLOSE_BLOCK,
    REX_CMD_CLAIM_OWNER,
} rex_cmd_type_t;

typedef struct {
    void (*on_rx)(const uint8_t *data, size_t len, void *ctx);
    void (*on_toast)(const char *msg, void *ctx);
    void (*on_state_changed)(void *ctx);
    void *ctx;
} rex_callbacks_t;

typedef struct rex_client rex_client_t;

rex_client_t *rex_client_create(LIBSSH2_SESSION *ssh, const rex_callbacks_t *cbs, int cols, int rows);
void          rex_client_destroy(rex_client_t *c);

/* Blocking startup handshake over the authenticated LIBSSH2_SESSION.
 * Switches session to non-blocking mode on success. */
bool          rex_client_start(rex_client_t *c, volatile bool *running_flag);

/* Non-blocking single tick called repeatedly from the SSH worker task.
 * Returns false if the control connection closed or failed. */
bool          rex_client_poll(rex_client_t *c, volatile bool *running_flag);

/* Thread-safe calls from UI / LVGL task */
void          rex_client_get_snapshot(rex_client_t *c, rex_snapshot_t *out);
bool          rex_client_queue_input(rex_client_t *c, const uint8_t *data, size_t len);
void          rex_client_queue_resize(rex_client_t *c, int cols, int rows);
void          rex_client_queue_cmd(rex_client_t *c, rex_cmd_type_t type,
                                   const char *id1, const char *id2);

#ifdef __cplusplus
}
#endif
