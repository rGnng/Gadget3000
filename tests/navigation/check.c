/* Real LVGL rows, calendar and SD directory. Run the worker explicitly to
 * exercise input and launcher teardown while a scan is outstanding. */
#include <assert.h>
#include <dirent.h>
#include <sys/stat.h>
#include <utime.h>
#include "core/theme.c"
#define heap_caps_calloc(n, size, caps) calloc(n, size)
#include "apps/app_calendar.c"

void g3k_state_lock(void) {}
void g3k_state_unlock(void) {}
g3k_state_t *g3k_state_get(void) { static g3k_state_t st; return &st; }
void hal_audio_play(hal_sfx_t sfx) {}
lv_group_t *hal_input_get_group(void) { return NULL; }
void ui_shell_open_ctx(const char *title, const g3k_ctx_item_t *items, size_t count) {}
void ui_shell_set_hints(const g3k_hint_t *hints, size_t count) {}
void ui_shell_set_app_key_cb(hal_key_intercept_cb_t cb, void *ctx) {}
void ui_shell_toast(const char *text) {}
void g3k_caldav_load_cache(void) {}
bool g3k_caldav_is_busy(void) { return false; }
uint32_t g3k_caldav_generation(void) { return 0; }
esp_err_t g3k_caldav_sync_events_async(int y, int m) { return 0; }
esp_err_t g3k_caldav_sync_events_if_stale_async(int y, int m) { return 0; }
size_t g3k_caldav_get_events(g3k_caldav_event_t *out, size_t n, int *y, int *m)
{
    *y = 2024;
    *m = 2;
    out[0] = (g3k_caldav_event_t){ .day = 29, .month = 2, .summary = "Leap day" };
    return 1;
}

const g3k_fonts_t *g3k_fonts_get(void)
{
    static g3k_fonts_t f;
    f.ui_xs = f.ui_sm = f.ui_md = f.ui_bold_sm = f.ui_bold_md =
        f.mono_md = f.mono_sm = (lv_font_t *)LV_FONT_DEFAULT;
    return &f;
}

#undef G3K_DIR_NOTES
#define G3K_DIR_NOTES "notes"
#define hal_sdcard_is_mounted() true
#define pdPASS 1
#define xTaskCreatePinnedToCoreWithCaps(fn, name, stack, arg, ...) (starts++, argument = arg, !fail)
#define vTaskDeleteWithCaps(task)
static bool fail, locked;
static int starts;
static void *argument;
static void bsp_display_lock(int ms) { assert(!locked); locked = true; }
static void bsp_display_unlock(void) { assert(locked); locked = false; }
static void on_sub_click(lv_event_t *e) {}
static void on_left_click(lv_event_t *e) {}
static void update_launcher_hints(void) {}
#include "launcher.inc"

static size_t pixels;
static void flush(lv_display_t *display, const lv_area_t *area, uint8_t *buf)
{
    pixels += lv_area_get_size(area);
    lv_display_flush_ready(display);
}

static void check_launcher(lv_obj_t *parent)
{
    assert(mkdir("notes", 0700) == 0);
    ui_launcher_create(parent);
    assert(starts == 1 && s_sub_count == 3 && s_recent_loading);
    assert(!strcmp(lv_label_get_text(lv_obj_get_child(s_empty_hint, 0)), "Loading recent files..."));
    lv_obj_t *first = s_sub_rows[0];
    for (int i = 10; i >= 0; i--) {
        char path[48];
        snprintf(path, sizeof(path), "notes/%02d.md", i);
        FILE *fp = fopen(path, "w");
        assert(fp && fclose(fp) == 0);
        struct utimbuf timestamp = { .modtime = 1000 - i };
        assert(utime(path, &timestamp) == 0);
    }
    s_right_focused = true;
    s_sub_idx = 1;
    update_left_selection();
    update_right_selection();
    recent_worker(argument);
    launcher_poll_cb(NULL);
    assert(!locked && s_sub_count == 12 && s_sub_idx == 10);
    assert(s_sub_items[10].act == SUB_ACT_MD_NEW_DOC && s_sub_rows[0] == first);
    assert(lv_obj_is_hidden(s_empty_hint) && lv_obj_get_index(s_sec_hdrs[1].obj) == 10);
    assert(!strcmp(s_sub_items[0].path, "notes/00.md") && !strcmp(s_sub_items[8].path, "notes/08.md"));
    s_sub_idx = 0;
    update_right_selection();
    lv_refr_now(NULL);
    pixels = 0;
    s_sub_idx = 1;
    update_right_selection();
    lv_refr_now(NULL);
    assert(pixels && pixels < 3 * RIGHT_ROW_H * 840);
    assert(lv_color_eq(lv_obj_get_style_bg_color(first, 0), G3K_COL_SURFACE));
    assert(lv_color_eq(lv_obj_get_style_bg_color(s_sub_rows[1], 0), G3K_COL_FOCUS_BG));

    s_sel = 2;
    s_sub_count = 0;
    add_sub("FILE", 'N', "New", "ssh", SUB_ACT_MD_NEW_DOC, 0, NULL);
    render_right_pane();
    assert(first == s_sub_rows[0] && lv_obj_is_hidden(s_sub_rows[1]));
    assert(!lv_obj_is_hidden(s_sub_rights[0]) && !lv_obj_is_hidden(s_empty_hint));
    s_sel = s_sub_idx = 0;
    build_sub_items(current_app_id());
    render_right_pane();
    assert(starts == 1 && lv_obj_is_hidden(s_sub_rights[0]) && !lv_obj_is_hidden(s_sub_rows[11]));
    ui_launcher_destroy();
    lv_obj_clean(parent);

    ui_launcher_create(parent);
    void *stale = argument;
    ui_launcher_destroy();
    lv_obj_clean(parent);
    ui_launcher_create(parent);
    recent_worker(stale);
    assert(!s_recent && s_recent_loading);
    recent_worker(argument);
    launcher_poll_cb(NULL);
    assert(s_sub_count == 12 && s_sub_idx == 0);
    ui_launcher_destroy();
    lv_obj_clean(parent);
    fail = true;
    ui_launcher_create(parent);
    assert(!s_recent_loading && s_sub_count == 3);
    ui_launcher_destroy();
    lv_obj_clean(parent);
}

static void check_calendar(lv_obj_t *parent)
{
    app_calendar_create(parent);
    s_year = 2024;
    s_month = 2;
    s_day = 28;
    render_calendar();
    lv_obj_t *cell = s_cells[s_first + 28];
    lv_obj_t *event = lv_obj_get_child(s_month_list, 1);
    assert(event && !lv_obj_is_hidden(s_month_list));
    assert(!strcmp(lv_label_get_text(lv_obj_get_child(cell, 0)), "29\n*"));
    move_day(1);
    assert(s_day == 29 && lv_obj_is_hidden(s_month_list));
    assert(lv_obj_get_child(s_month_list, 1) == event);
    move_day(1);
    assert(s_month == 3 && s_day == 1 && !lv_obj_is_clickable(s_cells[0]));
    lv_obj_send_event(cell, LV_EVENT_CLICKED, NULL);
    assert(s_day == 28 && s_cells[s_first + 27] == cell);
    lv_refr_now(NULL);
    app_calendar_destroy();
    lv_obj_clean(parent);
}

int main(void)
{
    lv_init();
    static uint16_t fb[1280 * 720];
    lv_display_t *display = lv_display_create(1280, 720);
    lv_display_set_color_format(display, LV_COLOR_FORMAT_RGB565);
    lv_display_set_buffers(display, fb, NULL, sizeof(fb), LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(display, flush);
    g3k_theme_init(display);
    lv_obj_t *parent = g3k_ui_pane(lv_screen_active(), G3K_COL_BG);
    lv_obj_set_size(parent, 1280, 640);
    check_launcher(parent);
    check_calendar(parent);
    puts("Launcher redraw, row reuse, asynchronous notes and calendar navigation passed");
}
