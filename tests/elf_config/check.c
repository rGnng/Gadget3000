#include <assert.h>
#include "ui/ui_elf_config.c"
#include "core/theme.c"

/* Check lock ownership in every provider callback. */
static bool locked;
typedef int StaticSemaphore_t;
typedef int *SemaphoreHandle_t;
#define xSemaphoreCreateMutexStatic(a) (a)
#define xSemaphoreTake(a, b)                                                                            \
    do {                                                                                                \
        assert(!locked && a);                                                                           \
        locked = true;                                                                                  \
    } while (0)
#define xSemaphoreGive(a)                                                                               \
    do {                                                                                                \
        assert(locked);                                                                                 \
        locked = false;                                                                                 \
    } while (0)
#define ESP_LOGI(...)
#include "core/httpd_cfg.c"

static int backs, exits, actions, writes;
static hal_key_intercept_cb_t key_handler;
void ui_shell_focus_input(lv_obj_t *input) { lv_group_focus_obj(input); }
void ui_shell_set_custom_input(hal_key_intercept_cb_t key, g3k_text_commit_cb_t commit, void *ctx)
{
    key_handler = key;
}
void ui_shell_blur_input(void) { key_handler = NULL; }
void hal_audio_play(hal_sfx_t sfx) {}
lv_group_t *hal_input_get_group(void) { return NULL; }
const g3k_fonts_t *g3k_fonts_get(void)
{
    static g3k_fonts_t fonts;
    fonts.ui_sm = fonts.ui_bold_sm = fonts.mono_sm = fonts.ui_md = (lv_font_t *)LV_FONT_DEFAULT;
    return &fonts;
}
void g3k_state_lock(void) {}
void g3k_state_unlock(void) {}
g3k_state_t *g3k_state_get(void)
{
    static g3k_state_t s;
    return &s;
}
static void back(void)
{
    assert(!locked);
    backs++;
}
static void on_config_exit(void)
{
    assert(!locked);
    exits++;
}
static char values[5][128] = {"50", "0", "false", "myhost", ""};
static bool get(const char *key, char *buf, size_t sz, void *ctx)
{
    assert(locked);
    snprintf(buf, sz, "%s", values[atoi(key)]);
    return true;
}
static bool set(const char *key, const char *val, void *ctx)
{
    assert(locked);
    if (!strcmp(val, "refuse"))
        return false;
    writes++;
    strcpy(values[atoi(key)], val);
    return true;
}
static bool action(const char *key, char *msg, size_t size, void *ctx)
{
    assert(locked);
    actions++;
    strcpy(msg, "Done");
    strcpy(values[0], "75");
    return true;
}
static const g3k_cfg_item_t items[] = {
    {"0", "Volume", "Audio", "Master volume", G3K_CFG_INT, 0, 100, 5, NULL, "%"},
    {"1", "Color", "Display", NULL, G3K_CFG_SELECT, 0, 2, 1, "Gray|Aqua|Classic", NULL},
    {"2", "Enabled", "Playback", NULL, G3K_CFG_BOOL},
    {"3", "Server", NULL, NULL, G3K_CFG_STRING},
    {"4_password", "Password", NULL, NULL, G3K_CFG_STRING},
    {"reset", "Reset", NULL, NULL, G3K_CFG_ACTION},
    {"reset2", "Reset2", NULL, NULL, G3K_CFG_ACTION},
    {"reset3", "Reset3", NULL, NULL, G3K_CFG_ACTION},
    {"reset4", "Reset4", NULL, NULL, G3K_CFG_ACTION},
    {"reset5", "Reset5", NULL, NULL, G3K_CFG_ACTION},
    {"reset6", "Reset6", NULL, NULL, G3K_CFG_ACTION},
};
static const g3k_cfg_provider_t provider = {"demo", "Demo", NULL,   items, sizeof items / sizeof *items,
                                            get,    set,    action, NULL};
static void key(uint32_t k)
{
    assert(key_handler ? key_handler(k, 0, 0, NULL) : ui_elf_config_key(k, 0, 0));
    lv_obj_update_layout(lv_layer_top());
}
static const char *right(int index)
{
    return lv_label_get_text(lv_obj_get_child(lv_obj_get_child(menu.list, index), 1));
}
static void click(lv_obj_t *obj)
{
    lv_obj_send_event(obj, LV_EVENT_CLICKED, NULL);
    lv_obj_update_layout(lv_layer_top());
}
int main(void)
{
    lv_init();
    lv_display_t *d = lv_display_create(1280, 720);
    lv_group_set_default(lv_group_create());
    g3k_theme_init(d);
    g3k_cfg_init();
    assert(!g3k_cfg_has_active());
    assert(!ui_elf_config_open(back) && !locked);
    g3k_cfg_register(&provider);
    assert(ui_elf_config_open(back) && !locked);
    lv_obj_update_layout(lv_layer_top());
    assert(!strcmp(right(0), "50%"));

    key(LV_KEY_RIGHT);
    assert(!strcmp(values[0], "55"));
    key(LV_KEY_ENTER);
    lv_textarea_set_text(menu.input, "102");
    key(LV_KEY_ENTER);
    assert(menu.input && !strcmp(values[0], "55"));
    lv_textarea_set_text(menu.input, "100");
    key(LV_KEY_ENTER);
    key(LV_KEY_RIGHT);
    assert(!menu.input && !strcmp(values[0], "100"));

    key(LV_KEY_DOWN);
    key(LV_KEY_LEFT);
    assert(!strcmp(right(1), "Classic"));
    click(menu.plus);
    assert(!strcmp(right(1), "Gray"));
    click(lv_obj_get_child(menu.list, 2));
    assert(!strcmp(right(2), "On"));

    key(LV_KEY_DOWN);
    key(LV_KEY_ENTER);
    key('x');
    key(LV_KEY_ESC);
    assert(!strcmp(values[3], "myhost"));
    key(LV_KEY_ENTER);
    lv_textarea_set_text(menu.input, "refuse");
    key(LV_KEY_ENTER);
    assert(menu.input);
    lv_textarea_set_text(menu.input, "host");
    click(menu.apply);
    assert(!strcmp(values[3], "host"));

    key(LV_KEY_DOWN);
    key(LV_KEY_ENTER);
    key('a');
    assert(lv_textarea_get_password_mode(menu.input));
    key(LV_KEY_ENTER);
    assert(!strcmp(values[4], "a") && !strcmp(right(4), "••••"));

    key(LV_KEY_DOWN);
    key(LV_KEY_ENTER);
    assert(menu.confirming && !actions);
    key(LV_KEY_ESC);
    assert(!actions && !menu.confirming);
    key(LV_KEY_ENTER);
    click(menu.apply);
    assert(actions == 1 && !strcmp(right(0), "75%") && !strcmp(lv_label_get_text(menu.help), "Done"));
    for (int i = 0; i < 5; i++)
        key(LV_KEY_DOWN);
    assert(lv_obj_get_scroll_y(menu.list) > 0);
    key(LV_KEY_ESC);
    assert(backs == 1 && !menu.root);
    assert(ui_elf_config_open(back));
    key(LV_KEY_ENTER);

    /* A pending edit must never be sent to a replacement provider. */
    int old = writes;
    g3k_cfg_unregister();
    g3k_cfg_register(&provider);
    key(LV_KEY_ENTER);
    assert(backs == 2 && !menu.root && writes == old && !locked && !key_handler);
    assert(ui_elf_config_open(back));
    key(LV_KEY_ENTER);
    ui_elf_config_close();
    assert(!menu.root && !key_handler && !locked);

    /* Embedded inline ELF APP menu: Resume + Exit App + divider + App Config items */
    lv_obj_t *pane = lv_obj_create(lv_layer_top());
    lv_obj_set_size(pane, 900, 480);
    lv_obj_set_flex_flow(pane, LV_FLEX_FLOW_COLUMN);
    assert(ui_elf_config_embed_open(pane, back, on_config_exit) && !locked);
    lv_obj_update_layout(lv_layer_top());
    assert(menu.index == 0 && !ui_elf_config_has_modal());
    /* Row 0 = Resume, Row 1 = Exit App, child 2 = section header, child 3 = Volume */
    assert(!strcmp(lv_label_get_text(lv_obj_get_child(row_obj(2), 1)), "75%"));

    /* Down to Exit App, then Down to first config item (Volume), adjust right */
    key(LV_KEY_DOWN);
    assert(menu.index == 1);
    key(LV_KEY_DOWN);
    assert(menu.index == 2);
    key(LV_KEY_RIGHT);
    assert(!strcmp(values[0], "80"));
    /* Edit string sets has_modal(), Esc cancels without closing embedded pane */
    key(LV_KEY_DOWN); /* Color */
    key(LV_KEY_DOWN); /* Enabled */
    key(LV_KEY_DOWN); /* Server */
    key(LV_KEY_ENTER);
    assert(ui_elf_config_has_modal() && menu.input != NULL);
    key(LV_KEY_ESC);
    assert(!ui_elf_config_has_modal() && menu.root != NULL);

    /* Click Resume row -> triggers back() */
    click(row_obj(0));
    assert(backs == 3 && !menu.root);

    /* Reopen embedded and trigger Exit App via Up/Down + Enter */
    assert(ui_elf_config_embed_open(pane, back, on_config_exit));
    lv_obj_update_layout(lv_layer_top());
    key(LV_KEY_DOWN);
    key(LV_KEY_ENTER);
    assert(exits == 1 && !menu.root);
    lv_obj_delete(pane);

    puts("LVGL configuration test passed");
}
