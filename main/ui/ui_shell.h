#pragma once

#include <stddef.h>
#include <stdbool.h>
#include "lvgl.h"
#include "app_config.h"
#include "hal/hal_input.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const char *key;
    const char *label;
} g3k_hint_t;

typedef void (*g3k_ctx_cb_t)(void *user_data);
typedef void (*g3k_ctx_adj_cb_t)(int delta, char *val_out, size_t val_sz, void *user_data);

typedef struct {
    const char      *label;
    const char      *right;
    g3k_ctx_cb_t     cb;
    void            *user_data;
    g3k_ctx_adj_cb_t adj_cb; /* Optional: called with -1 ('[') or +1 (']') for live value adjustment */
} g3k_ctx_item_t;

void         ui_shell_init(void);
void         ui_shell_open_app(g3k_app_id_t app_id);
void         ui_shell_open_markdown_file(const char *filepath);
bool         ui_shell_open_elf_app(const char *elf_path);
void         ui_shell_on_elf_exited(uint32_t id);
void         ui_shell_refresh_fonts(void);
void         ui_shell_refresh_theme(void);
void         ui_shell_invalidate_display(void);
bool         ui_shell_is_refreshing(void);
g3k_app_id_t ui_shell_current_app(void);

/* Active app keyboard handler (invoked when not typing in a textarea & modal closed) */
void         ui_shell_set_app_key_cb(hal_key_intercept_cb_t cb, void *ctx);

/* Optional exit guard called on Alt+Q or top-left back click; return true to block exit */
typedef bool (*g3k_exit_guard_cb_t)(void *ctx);
void         ui_shell_set_exit_guard(g3k_exit_guard_cb_t cb, void *ctx);

/* Focus / unfocus a textarea for keyboard text entry */
void         ui_shell_focus_input(lv_obj_t *ta);
void         ui_shell_blur_input(void);
bool         ui_shell_is_typing(void);

/* Custom non-textarea editor focus (e.g. ui_editor) with IME commit callback */
typedef void (*g3k_text_commit_cb_t)(const char *utf8, void *ctx);
void         ui_shell_set_custom_input(hal_key_intercept_cb_t key_cb,
                                       g3k_text_commit_cb_t commit_cb,
                                       void *ctx);
void         ui_shell_clear_custom_input(void *ctx);

/* Refresh top-right IME badge (A / 拼 / 五) and bottom tooltip/candidate bar */
void         ui_shell_refresh_ime_ui(void);

/* Bottom keybar shortcut hints & right-side status (e.g. Ln/Col) */
void         ui_shell_set_hints(const g3k_hint_t *hints, size_t count);
void         ui_shell_set_status_right(const char *text);

/* Override top-left title (e.g. "Markdown" / "note.md"); pass NULL to restore default */
void         ui_shell_set_top_title(const char *primary, const char *secondary);
void         ui_shell_refresh_hostname(void);

/* Hide/show top status bar & bottom keybar for true 1280x720 fullscreen (auto-reset on app exit) */
void         ui_shell_set_fullscreen(bool fullscreen);
bool         ui_shell_is_fullscreen(void);

/* Exclusive DPI framebuffer ownership for ELF apps: hard-blocks LVGL flushes and pauses status bar updates */
void         ui_shell_set_elf_exclusive(bool active);

/* Enable or disable the onboard capacitive touchscreen without affecting USB/BLE mouse pointer */
void         ui_shell_apply_touch_enabled(bool enabled);

/* Centered square Alt+Z modal (Dual-Tab App/Settings, Settings-only, or Picker) */
typedef struct {
    bool (*create)(lv_obj_t *parent, void *ctx);
    void (*destroy)(void *ctx);
    bool (*handle_key)(uint32_t lv_key, uint8_t mod, uint8_t hid, void *ctx);
    bool (*has_modal)(void *ctx);
    void *ctx;
} g3k_ctx_custom_t;

void         ui_shell_open_ctx(const char *title, const g3k_ctx_item_t *items, size_t count);
void         ui_shell_open_ctx_custom(const char *title, const g3k_ctx_custom_t *custom);
void         ui_shell_open_settings(void);
void         ui_shell_open_picker(const char *title, const g3k_ctx_item_t *items, size_t count);
void         ui_shell_close_ctx(void);
bool         ui_shell_is_ctx_open(void);
void         ui_shell_set_ctx_close_cb(void (*cb)(void *), void *ctx);

/* Direct MIPI-DSI DPI framebuffer access for zero-copy hardware PPA video playback */
void        *g3k_display_get_dpi_fb(size_t *out_sz);

/* Transient centered title-bar notice (replaces clock briefly; no floating pop-up) */
void         ui_shell_toast(const char *text);

/* Brief perimeter edge flash (e.g. screenshot / frame capture confirmation, no text) */
void         ui_shell_flash_edge(void);

#ifdef __cplusplus
}
#endif
