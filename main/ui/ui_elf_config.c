#include "ui/ui_elf_config.h"
#include "ui/ui_shell.h"
#include "core/httpd_cfg.h"
#include "core/theme.h"
#include "core/fonts.h"
#include "hal/hal_audio.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* Only host objects and indices survive a key press. Provider strings, callbacks
 * and ctx belong to the ELF and may disappear as soon as it unregisters. */
static struct {
    lv_obj_t *root, *list, *help, *hint, *minus, *plus, *apply, *back;
    lv_obj_t *input;
    bool embedded;
    bool confirming;
    size_t index;
    uint32_t generation;
    void (*on_back)(void);
    void (*on_exit)(void);
} menu;

static inline size_t row_prefix(void)
{
    return menu.embedded ? 2 : 0;
}

static inline bool is_resume_row(size_t idx)
{
    return menu.embedded && idx == 0;
}

static inline bool is_exit_row(size_t idx)
{
    return menu.embedded && idx == 1;
}

static inline bool is_cfg_row(size_t idx)
{
    return idx >= row_prefix();
}

static inline size_t cfg_index(size_t idx)
{
    return idx - row_prefix();
}

static lv_obj_t *row_obj(size_t idx)
{
    /* In embedded mode, child 2 is the non-focusable APP CONFIG section header. */
    size_t child_idx = (menu.embedded && idx >= 2) ? (idx + 1) : idx;
    return lv_obj_get_child(menu.list, (int32_t)child_idx);
}

static bool number(const char *text, int32_t *out)
{
    char *end;
    errno = 0;
    long n = strtol(text, &end, 10);
    if (errno || end == text || *end || n < INT32_MIN || n > INT32_MAX) return false;
    *out = (int32_t)n;
    return true;
}

static bool is_on(const char *value)
{
    return !strcasecmp(value, "true") || !strcmp(value, "1") || !strcasecmp(value, "on");
}

static bool is_password(const g3k_cfg_item_t *item)
{
    return item->type == G3K_CFG_STRING && strstr(item->key, "password") != NULL;
}

static int option_count(const char *options)
{
    if (!options || !*options) return 0;
    int count = 1;
    for (const char *p = options; *p; p++) if (*p == '|') count++;
    return count;
}

static bool read_value(const g3k_cfg_provider_t *p, const g3k_cfg_item_t *item,
                       char *value, size_t size)
{
    if (!item->key || !p->get_value) return false;
    value[0] = '\0';
    bool ok = p->get_value(item->key, value, size, p->ctx);
    value[size - 1] = '\0';
    return ok;
}

static void show_value(const g3k_cfg_provider_t *p, size_t index)
{
    const g3k_cfg_item_t *item = &p->items[index];
    lv_obj_t *row = row_obj(row_prefix() + index);
    lv_obj_t *right = lv_obj_get_child(row, 1);
    char value[128];
    if (item->type == G3K_CFG_ACTION) {
        lv_label_set_text(right, "");
    } else if (!item->key || !read_value(p, item, value, sizeof(value))) {
        lv_label_set_text(right, "--");
    } else if (is_password(item)) {
        lv_label_set_text(right, "••••");
    } else if (item->type == G3K_CFG_BOOL) {
        lv_label_set_text(right, is_on(value) ? "On" : "Off");
    } else if (item->type == G3K_CFG_SELECT) {
        int32_t n;
        if (!number(value, &n) || n < 0 || n >= option_count(item->options)) {
            lv_label_set_text(right, "--");
            return;
        }
        const char *start = item->options;
        while (n-- > 0) start = strchr(start, '|') + 1;
        snprintf(value, sizeof(value), "%.*s", (int)strcspn(start, "|"), start);
        lv_label_set_text(right, value);
    } else if (item->type == G3K_CFG_INT && item->unit) {
        lv_label_set_text_fmt(right, "%s%s", value, item->unit);
    } else {
        lv_label_set_text(right, value[0] ? value : "--");
    }
}

static bool adjust(const g3k_cfg_provider_t *p, const g3k_cfg_item_t *item, int delta)
{
    char value[128];
    if (!p->set_value || !read_value(p, item, value, sizeof(value))) return false;
    if (item->type == G3K_CFG_BOOL) {
        return p->set_value(item->key, is_on(value) ? "false" : "true", p->ctx);
    }
    int32_t n;
    if (!number(value, &n)) return false;
    if (item->type == G3K_CFG_SELECT) {
        int count = option_count(item->options);
        if (n < 0 || n >= count) return false;
        n = (int32_t)(((int64_t)n + delta + count) % count);
    } else if (item->type == G3K_CFG_INT) {
        if (item->min_val > item->max_val) return false;
        int32_t step = item->step > 0 ? item->step : 1;
        int64_t next = n + (int64_t)delta * step;
        if (next < item->min_val) next = item->min_val;
        if (next > item->max_val) next = item->max_val;
        if (next == n) return true;
        n = (int32_t)next;
    } else {
        return false;
    }
    snprintf(value, sizeof(value), "%ld", (long)n);
    return p->set_value(item->key, value, p->ctx);
}

static void highlight(size_t index, bool active)
{
    const g3k_fonts_t *fonts = g3k_fonts_get();
    lv_obj_t *row = row_obj(index);
    lv_obj_set_style_bg_color(row, active ? G3K_COL_FOCUS_BG : G3K_COL_SURFACE, 0);
    lv_obj_t *left = lv_obj_get_child(row, 0);
    lv_obj_set_style_text_font(left, active ? fonts->ui_bold_sm : fonts->ui_sm, 0);
    lv_obj_set_style_text_color(left, active ? G3K_COL_FOCUS_FG : G3K_COL_TEXT, 0);
    lv_obj_set_style_text_color(lv_obj_get_child(row, 1), active ? G3K_COL_FOCUS_MUTED : G3K_COL_TEXT_MUTED, 0);
    if (active) {
        if (index == 0) lv_obj_scroll_to_y(menu.list, 0, LV_ANIM_OFF);
        else            lv_obj_scroll_to_view(row, LV_ANIM_OFF);
    }
}

static void update_controls(const g3k_cfg_item_t *item)
{
    const char *close_lbl = menu.embedded ? "Close" : "Back";
    lv_obj_set_style_text_color(menu.help, G3K_COL_TEXT_MUTED, 0);
    if (!item) {
        lv_obj_set_hidden(menu.minus, true);
        lv_obj_set_hidden(menu.plus, true);
        lv_obj_set_hidden(menu.hint, false);
        lv_obj_set_hidden(menu.back, menu.embedded);
        lv_obj_set_hidden(menu.help, true);
        lv_label_set_text(lv_obj_get_child(menu.back, 0), close_lbl);
        lv_label_set_text(menu.hint, "");
        lv_label_set_text(lv_obj_get_child(menu.apply, 0), is_resume_row(menu.index) ? "Resume" : "Exit");
        return;
    }

    bool modal = menu.input || menu.confirming;
    bool arrows = !modal && (item->type == G3K_CFG_INT || item->type == G3K_CFG_SELECT);
    lv_obj_set_hidden(menu.minus, !arrows);
    lv_obj_set_hidden(menu.plus, !arrows);
    lv_obj_set_hidden(menu.hint, menu.input != NULL);
    lv_obj_set_hidden(menu.back, menu.embedded && !modal);
    lv_label_set_text(lv_obj_get_child(menu.back, 0), modal ? "Cancel" : close_lbl);
    const char *verb = menu.confirming ? "Confirm" : menu.input ? "Save" :
                       item->type == G3K_CFG_ACTION ? "Run" :
                       item->type == G3K_CFG_BOOL ? "Toggle" :
                       item->type == G3K_CFG_SELECT ? "Next" : "Edit";
    lv_label_set_text(lv_obj_get_child(menu.apply, 0), verb);
    if (menu.confirming) {
        lv_label_set_text_fmt(menu.hint, "%s?", item->label ? item->label : item->key);
    } else {
        lv_label_set_text(menu.hint, "");
    }
    if (item->type == G3K_CFG_INT && menu.input) {
        int32_t step = item->step > 0 ? item->step : 1;
        if (step > 1) {
            lv_label_set_text_fmt(menu.help, "%ld..%ld, step %ld",
                                  (long)item->min_val, (long)item->max_val, (long)step);
        } else {
            lv_label_set_text_fmt(menu.help, "%ld..%ld",
                                  (long)item->min_val, (long)item->max_val);
        }
        lv_obj_set_hidden(menu.help, false);
    } else if (item->description && item->description[0]) {
        if (item->group && item->group[0]) {
            lv_label_set_text_fmt(menu.help, "%s: %s", item->group, item->description);
        } else {
            lv_label_set_text(menu.help, item->description);
        }
        lv_obj_set_hidden(menu.help, false);
    } else {
        lv_label_set_text(menu.help, "");
        lv_obj_set_hidden(menu.help, true);
    }
}

static void cancel_edit(void)
{
    if (menu.input) {
        ui_shell_blur_input();
        lv_obj_delete(menu.input);
        menu.input = NULL;
    }
    menu.confirming = false;
}

void ui_elf_config_close(void)
{
    if (!menu.root) return;
    cancel_edit();
    lv_obj_delete(menu.root);
    memset(&menu, 0, sizeof(menu));
}

static void go_back(void)
{
    void (*back)(void) = menu.on_back;
    ui_elf_config_close();
    if (back) back();
}

static void go_exit(void)
{
    void (*exit_fn)(void) = menu.on_exit;
    ui_elf_config_close();
    if (exit_fn) exit_fn();
}

bool ui_elf_config_has_modal(void)
{
    return menu.root && (menu.input != NULL || menu.confirming);
}

static bool edit_key(uint32_t key, uint8_t mod, uint8_t hid, void *ctx)
{
    (void)ctx;
    if (key == LV_KEY_ENTER || key == LV_KEY_ESC) return ui_elf_config_key(key, mod, hid);
    if (key == LV_KEY_BACKSPACE) lv_textarea_delete_char(menu.input);
    else if (key == LV_KEY_DEL) lv_textarea_delete_char_forward(menu.input);
    else if (key == LV_KEY_LEFT) lv_textarea_cursor_left(menu.input);
    else if (key == LV_KEY_RIGHT) lv_textarea_cursor_right(menu.input);
    else if (key == LV_KEY_HOME) lv_textarea_set_cursor_pos(menu.input, 0);
    else if (key == LV_KEY_END) lv_textarea_set_cursor_pos(menu.input, LV_TEXTAREA_CURSOR_LAST);
    else if (key >= 0x20 && key < 0x7f) lv_textarea_add_char(menu.input, key);
    return true;
}

static void edit_commit(const char *text, void *ctx)
{
    (void)ctx;
    if (menu.input) lv_textarea_add_text(menu.input, text);
}

static bool begin_edit(const g3k_cfg_provider_t *p, const g3k_cfg_item_t *item)
{
    char value[128];
    if (!p->set_value || !read_value(p, item, value, sizeof(value))) return false;
    bool password = is_password(item);
    const char *ph = password ? "Password" : (item->label ? item->label : "");
    menu.input = g3k_ui_input(lv_obj_get_parent(menu.hint), ph, password);
    lv_obj_move_to_index(menu.input, 1);
    lv_obj_set_flex_grow(menu.input, 1);
    lv_obj_set_height(menu.input, 42);
    if (password) lv_textarea_set_password_show_time(menu.input, 0);
    if (item->type == G3K_CFG_INT) lv_textarea_set_accepted_chars(menu.input, "-0123456789");
    lv_textarea_set_text(menu.input, password ? "" : value);
    ui_shell_focus_input(menu.input);
    ui_shell_set_custom_input(edit_key, password || item->type == G3K_CFG_INT ? NULL : edit_commit, menu.root);
    return true;
}

static bool save_edit(const g3k_cfg_provider_t *p, const g3k_cfg_item_t *item)
{
    const char *text = lv_textarea_get_text(menu.input);
    if (strlen(text) >= 128) return false;
    if (item->type == G3K_CFG_INT) {
        int32_t n;
        int step = item->step > 0 ? item->step : 1;
        if (!number(text, &n) || n < item->min_val || n > item->max_val ||
            ((int64_t)n - item->min_val) % step) return false;
    }
    return p->set_value && p->set_value(item->key, text, p->ctx);
}

static void handle_key(const g3k_cfg_provider_t *p, uint32_t key, size_t index)
{
    bool modal = menu.input || menu.confirming;
    if (!modal && index != menu.index) {
        highlight(menu.index, false);
        menu.index = index;
        highlight(index, true);
    }
    if (!is_cfg_row(menu.index)) {
        if (key == LV_KEY_UP || key == LV_KEY_DOWN) {
            update_controls(NULL);
            hal_audio_play(HAL_SFX_NAV);
        }
        return;
    }
    size_t ci = cfg_index(menu.index);
    const g3k_cfg_item_t *item = &p->items[ci];
    char message[128] = "";
    bool ok = true;
    if (key == LV_KEY_ESC) {
        cancel_edit();
    } else if (key == LV_KEY_ENTER) {
        if (!item->key) {
            ok = false;
        } else if (menu.input) {
            ok = save_edit(p, item);
            if (ok) cancel_edit();
        } else if (menu.confirming) {
            menu.confirming = false;
            ok = p->on_action && p->on_action(item->key, message, sizeof(message), p->ctx);
            message[sizeof(message) - 1] = '\0';
            for (size_t i = 0; i < p->item_count; i++) show_value(p, i);
        } else if (item->type == G3K_CFG_ACTION) {
            menu.confirming = p->on_action != NULL;
            ok = menu.confirming;
        } else if (item->type == G3K_CFG_STRING || item->type == G3K_CFG_INT) {
            ok = begin_edit(p, item);
        } else {
            ok = adjust(p, item, 1);
        }
    } else if (!modal && (key == LV_KEY_LEFT || key == LV_KEY_RIGHT || key == '[' || key == ']')) {
        if (item->type == G3K_CFG_STRING || item->type == G3K_CFG_ACTION) return;
        ok = adjust(p, item, (key == LV_KEY_LEFT || key == '[') ? -1 : 1);
    } else if (modal || (key != LV_KEY_UP && key != LV_KEY_DOWN)) {
        return;
    }
    show_value(p, ci);
    update_controls(item);
    if (message[0]) {
        lv_label_set_text(menu.help, message);
        lv_obj_set_style_text_color(menu.help, ok ? G3K_COL_TEXT_MUTED : G3K_COL_DANGER, 0);
        lv_obj_set_hidden(menu.help, false);
    } else if (!ok) {
        lv_label_set_text(menu.help, item->type == G3K_CFG_ACTION ? "Action failed" : "Invalid value");
        lv_obj_set_style_text_color(menu.help, G3K_COL_DANGER, 0);
        lv_obj_set_hidden(menu.help, false);
    }
    hal_audio_play(!ok ? HAL_SFX_ERROR : key == LV_KEY_ENTER ? HAL_SFX_CONFIRM : HAL_SFX_NAV);
}

static void dispatch(uint32_t key, size_t index)
{
    if (!menu.root) return;
    if (key == LV_KEY_ESC && !menu.input && !menu.confirming) {
        hal_audio_play(HAL_SFX_BACK);
        go_back();
        return;
    }
    if (key == LV_KEY_ENTER && !menu.input && !menu.confirming) {
        if (is_resume_row(index)) {
            hal_audio_play(HAL_SFX_CONFIRM);
            go_back();
            return;
        }
        if (is_exit_row(index)) {
            hal_audio_play(HAL_SFX_CONFIRM);
            go_exit();
            return;
        }
    }
    uint32_t generation;
    const g3k_cfg_provider_t *p = g3k_cfg_acquire(&generation);
    if (!p || generation != menu.generation) {
        if (p) g3k_cfg_release();
        go_back();
        return;
    }
    size_t total = row_prefix() + p->item_count;
    if (!menu.input && !menu.confirming) {
        if (key == LV_KEY_UP) index = index ? index - 1 : total - 1;
        if (key == LV_KEY_DOWN) index = (index + 1) % total;
    }
    if (index < total) handle_key(p, key, index);
    g3k_cfg_release();
}

bool ui_elf_config_key(uint32_t key, uint8_t mod, uint8_t hid)
{
    if (!menu.root) return false;
    if (HAL_IS_MENU_KEY(key, mod, hid)) key = LV_KEY_ESC;
    if ((mod & (HAL_MOD_LCTRL | HAL_MOD_RCTRL | HAL_MOD_LGUI | HAL_MOD_RGUI)) &&
        hid == 0x16 && menu.input) key = LV_KEY_ENTER;
    dispatch(key, menu.index);
    return true;
}

static void button_click(lv_event_t *e)
{
    dispatch((uint32_t)(uintptr_t)lv_event_get_user_data(e), menu.index);
}

static void row_click(lv_event_t *e)
{
    if (!menu.input && !menu.confirming) {
        dispatch(LV_KEY_ENTER, (size_t)(uintptr_t)lv_event_get_user_data(e));
    }
}

static void scrim_click(lv_event_t *e)
{
    if (lv_event_get_target(e) == menu.root && !menu.input && !menu.confirming) {
        hal_audio_play(HAL_SFX_BACK);
        go_back();
    }
}

static bool open_impl(lv_obj_t *parent, void (*back)(void), void (*on_exit)(void))
{
    if (menu.root) return false;
    const g3k_cfg_provider_t *p = g3k_cfg_acquire(&menu.generation);
    if (!p) return false;
    menu.embedded = (parent != NULL);
    if (!menu.embedded && p->item_count == 0) {
        g3k_cfg_release();
        return false;
    }
    menu.on_back  = back;
    menu.on_exit  = on_exit;
    const g3k_fonts_t *fonts = g3k_fonts_get();
    lv_group_t *grp = hal_input_get_group();

    lv_obj_t *box;
    if (menu.embedded) {
        menu.root = g3k_ui_pane(parent, G3K_COL_CTX_BG);
        lv_obj_set_size(menu.root, LV_PCT(100), LV_PCT(100));
        lv_obj_set_flex_grow(menu.root, 1);
        lv_obj_set_scrollable(menu.root, false);
        lv_obj_set_flex_flow(menu.root, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_pad_row(menu.root, 0, 0);
        box = menu.root;
    } else {
        menu.root = g3k_ui_pane(lv_layer_top(), lv_color_hex(0x000000));
        lv_obj_set_size(menu.root, G3K_SCREEN_W, G3K_SCREEN_H);
        lv_obj_set_scrollable(menu.root, false);
        lv_obj_set_style_bg_opa(menu.root, LV_OPA_60, 0);
        lv_obj_add_event_cb(menu.root, scrim_click, LV_EVENT_CLICKED, NULL);

        box = g3k_ui_pane(menu.root, G3K_COL_CTX_BG);
        lv_obj_set_size(box, 820, 550);
        lv_obj_center(box);
        lv_obj_set_scrollable(box, false);
        lv_obj_set_style_border_width(box, 1, 0);
        lv_obj_set_style_border_color(box, G3K_COL_CTX_BORDER, 0);
        lv_obj_set_flex_flow(box, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_pad_row(box, 0, 0);
        g3k_ui_pane_hdr(box, "APP CONFIG", p->app_name ? p->app_name : p->app_id, NULL);
    }

    menu.list = g3k_ui_pane(box, G3K_COL_SURFACE);
    lv_obj_set_width(menu.list, LV_PCT(100));
    lv_obj_set_flex_grow(menu.list, 1);
    lv_obj_set_flex_flow(menu.list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(menu.list, 0, 0);
    lv_obj_set_scroll_dir(menu.list, LV_DIR_VER);

    if (menu.embedded) {
        lv_obj_t *r0 = g3k_ui_menu_row(menu.list, "Resume", "Esc", false, false, 45, row_click, (void *)(uintptr_t)0);
        lv_obj_t *r1 = g3k_ui_menu_row(menu.list, "Exit App", "Alt+Q", false, false, 45, row_click, (void *)(uintptr_t)1);
        if (grp) { lv_group_remove_obj(r0); lv_group_remove_obj(r1); }

        if (p->item_count > 0) {
            lv_obj_t *sec = g3k_ui_pane(menu.list, G3K_COL_SURFACE_ALT);
            lv_obj_set_size(sec, LV_PCT(100), 28);
            lv_obj_set_scrollable(sec, false);
            lv_obj_set_style_border_side(sec, LV_BORDER_SIDE_BOTTOM, 0);
            lv_obj_set_style_border_color(sec, G3K_COL_BORDER_STRONG, 0);
            lv_obj_set_style_border_width(sec, 1, 0);
            lv_obj_set_style_pad_hor(sec, 16, 0);
            lv_obj_set_flex_flow(sec, LV_FLEX_FLOW_ROW);
            lv_obj_set_flex_align(sec, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

            lv_obj_t *sl = lv_label_create(sec);
            lv_label_set_text(sl, "APP CONFIG");
            lv_obj_set_style_text_font(sl, fonts->mono_sm, 0);
            lv_obj_set_style_text_color(sl, G3K_COL_TEXT_DIM, 0);

            const char *aname = p->app_name ? p->app_name : p->app_id;
            if (aname && aname[0]) {
                lv_obj_t *sr = lv_label_create(sec);
                lv_label_set_text(sr, aname);
                lv_obj_set_style_text_font(sr, fonts->mono_sm, 0);
                lv_obj_set_style_text_color(sr, G3K_COL_TEXT_MUTED, 0);
            }
        }
    }

    size_t prefix = row_prefix();
    for (size_t i = 0; i < p->item_count; i++) {
        const g3k_cfg_item_t *item = &p->items[i];
        lv_obj_t *row = g3k_ui_menu_row(menu.list, item->label ? item->label : item->key,
                                        " ", false, false, 45, row_click, (void *)(uintptr_t)(prefix + i));
        if (grp) lv_group_remove_obj(row);
        lv_obj_t *right = lv_obj_get_child(row, 1);
        lv_obj_set_style_max_width(right, 420, 0);
        lv_label_set_long_mode(right, LV_LABEL_LONG_MODE_DOTS);
        show_value(p, i);
    }

    menu.help = lv_label_create(box);
    lv_obj_set_width(menu.help, LV_PCT(100));
    lv_obj_set_style_text_font(menu.help, fonts->ui_sm, 0);
    lv_obj_set_style_text_color(menu.help, G3K_COL_TEXT_MUTED, 0);
    lv_obj_set_style_border_side(menu.help, LV_BORDER_SIDE_TOP, 0);
    lv_obj_set_style_border_color(menu.help, G3K_COL_BORDER, 0);
    lv_obj_set_style_border_width(menu.help, 1, 0);
    lv_obj_set_style_pad_all(menu.help, 10, 0);
    lv_label_set_long_mode(menu.help, LV_LABEL_LONG_MODE_DOTS);

    lv_obj_t *bar = g3k_ui_subbar(box);
    lv_obj_set_height(bar, 58);
    menu.back = g3k_ui_btn_outline(bar, menu.embedded ? "Close" : "Back", button_click, (void *)(uintptr_t)LV_KEY_ESC);
    menu.hint = lv_label_create(bar);
    lv_obj_set_flex_grow(menu.hint, 1);
    lv_obj_set_style_text_font(menu.hint, fonts->mono_sm, 0);
    lv_obj_set_style_text_color(menu.hint, G3K_COL_TEXT_MUTED, 0);
    menu.minus = g3k_ui_btn_outline(bar, "-", button_click, (void *)(uintptr_t)LV_KEY_LEFT);
    menu.plus = g3k_ui_btn_outline(bar, "+", button_click, (void *)(uintptr_t)LV_KEY_RIGHT);
    menu.apply = g3k_ui_btn(bar, "Edit", G3K_COL_FOCUS_BG, button_click, (void *)(uintptr_t)LV_KEY_ENTER);
    if (grp) {
        lv_group_remove_obj(menu.back);
        lv_group_remove_obj(menu.minus);
        lv_group_remove_obj(menu.plus);
        lv_group_remove_obj(menu.apply);
    }
    lv_obj_set_size(menu.minus, 50, 42);
    lv_obj_set_size(menu.plus, 50, 42);
    lv_obj_set_size(menu.apply, 120, 42);
    lv_obj_set_size(menu.back, 110, 42);
    update_controls(menu.embedded ? NULL : &p->items[0]);
    highlight(0, true);
    g3k_cfg_release();
    return true;
}

bool ui_elf_config_open(void (*back)(void))
{
    return open_impl(NULL, back, NULL);
}

bool ui_elf_config_embed_open(lv_obj_t *parent, void (*on_resume)(void), void (*on_exit)(void))
{
    if (!parent) return false;
    return open_impl(parent, on_resume, on_exit);
}
