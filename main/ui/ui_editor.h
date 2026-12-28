#pragma once

#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ui_editor ui_editor_t;

typedef void (*ui_editor_status_cb_t)(size_t line_1based, size_t col_1based, bool dirty, void *ctx);

/* Create a zero-smooth-scroll, fixed-viewport monospace UTF-8 text editor */
ui_editor_t *ui_editor_create(lv_obj_t *parent, ui_editor_status_cb_t status_cb, void *status_ctx);
void         ui_editor_destroy(ui_editor_t *ed);

/* Load / serialize UTF-8 document text (streaming chunked I/O, no hard line/size cap) */
bool   ui_editor_set_text(ui_editor_t *ed, const char *utf8);
bool   ui_editor_load_file(ui_editor_t *ed, const char *path);
bool   ui_editor_write_file(const ui_editor_t *ed, FILE *fp, size_t *out_bytes);
void   ui_editor_move_to_end(ui_editor_t *ed);
size_t ui_editor_get_text_len(const ui_editor_t *ed);
size_t ui_editor_get_text(const ui_editor_t *ed, char *out_buf, size_t out_size);

/* Dirty flag (cleared after save) */
bool ui_editor_is_dirty(const ui_editor_t *ed);
void ui_editor_clear_dirty(ui_editor_t *ed);

/* Focus state (editor renders bright cursor when active) */
void ui_editor_set_focused(ui_editor_t *ed, bool focused);
bool ui_editor_is_focused(const ui_editor_t *ed);

/* Text & key input (called by ui_shell / IME) */
void ui_editor_insert_utf8(ui_editor_t *ed, const char *utf8);
bool ui_editor_handle_key(ui_editor_t *ed, uint32_t lv_key, uint8_t mod, uint8_t hid);

/* Toggle GitHub-style live Markdown rendering (headings/quotes/lists/rules/code; tables raw) */
void ui_editor_set_md_render(ui_editor_t *ed, bool enabled);
bool ui_editor_get_md_render(const ui_editor_t *ed);

/* Zoom editor font size (delta in px, clamped -8..+16; 0 = match system font size) */
void ui_editor_set_zoom(ui_editor_t *ed, int zoom_delta);
int  ui_editor_get_zoom(const ui_editor_t *ed);

/* Refresh colors/fonts if needed */
void ui_editor_refresh_all(ui_editor_t *ed);

#ifdef __cplusplus
}
#endif
