"""Reproduce open findings on 880d4e5 using temporary host files and mocked I/O."""
import runpy
from unittest.mock import patch
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
tests = runpy.run_path(str(ROOT / "tests/test_audit_fixes.py"))
extract, harness, run = (tests[k] for k in ("extract", "harness", "run_c"))


def fixture(name):
    """Reuse the firmware sections and mocks assembled by a regression test."""
    test = tests[name]
    programs = []
    with patch.dict(test.__globals__, run_c=programs.append):
        test()
    return programs[0].split("int main(void)")[0]


def sync():
    run(harness("test_sync.py") + r"""
int main(void) {
    scenario(7);  // cached "local"
    char baseline[] = BASE;
    *strstr(baseline, "6</d:getcontentlength>") = '5';
    listing = baseline;
    struct stat st;
    assert(!stat("note.md", &st));
    struct utimbuf times = {st.st_atime, st.st_mtime};
    write_local("note.md", "draft");
    assert(!utime("note.md", &times));
    assert(!run() && !puts_count && !gets_count);
    check_local("note.md", "draft");
    listing = START SELF END;
    assert(!run() && !puts_count && access("note.md", F_OK) && errno == ENOENT);
    puts("A1  Equal-length edit skipped and then removed after remote deletion");
}
""")


def calculator():
    run(r"""
#include <assert.h>
#include <stdint.h>
#include <stdbool.h>
typedef char lv_obj_t;
static void lv_label_set_text(char *dest, const char *text);
""" + extract("apps/app_calc.c", "#include <ctype.h>", "static void on_hist_click(") + r"""
static void render_history(void) {}
static void lv_label_set_text(char *dest, const char *text) { strcpy(dest, text); }
int main(void) {
    char hex[64];
    s_lbl_hex = hex;
    append_token("5"); eval_current(true);
    append_token("+"); append_token("1"); eval_current(true);
    assert(!strcmp(s_res_str, "6") && !strcmp(hex, "HEX: 0x7"));
    puts("A12 Chained 5 = + 1 = displayed decimal 6 but hexadecimal 0x7");
}
""")


def editor_paths():
    ui = "ui/ui_shell.c"
    md = "apps/app_markdown.c"
    program = harness("test_markdown.py")
    # Use real firmware field sizes, including the capacity of the basename.
    program = program.replace("static char s_cur_path[520],s_cur_dir[384],s_cur_fname[128],s_confirm_overwrite[520];",
                              extract(md, "static char   s_cur_dir", "static bool  s_is_new_file") +
                              "static char s_confirm_overwrite[sizeof(s_cur_path)];")
    run('#define G3K_DIR_NOTES "."\n' + program + r"""
typedef int g3k_app_id_t;
enum { G3K_APP_LAUNCHER = 99 };
#define lv_async_call(...)
""" + extract(ui, "static bool s_nav_pending", "static bool s_elf_defer_pending") +
          extract(ui, "void ui_shell_open_markdown_file(", "bool ui_shell_open_elf_app(") + r"""
static void put(const char *path, const char *text) {
    FILE *f = fopen(path, "wb");
    assert(f && fputs(text, f) >= 0 && !fclose(f));
}
int main(void) {
    char sibling[256] = "./", target[512];
    memset(sibling+2, 'a', 124);
    strcpy(sibling+126, ".md");
    snprintf(target, sizeof target, "%s.txt", sibling);
    put(sibling, "keep");
    put(target, "selected");
    ui_shell_open_markdown_file(target);
    assert(!strcmp(target, s_pending_md_path));
    commit_opened_path(s_pending_md_path);
    assert(!strcmp(target, s_cur_path));
    s_mode = MD_MODE_TEXT;
    assert(write_document(NULL));
    check(target, "selected");
    check(sibling, "text edits");
    puts("A13 Save overwrote a 127-byte sibling and left the selected file unchanged");

    char dir[141];
    memset(dir, 'd', 140);
    dir[140] = 0;
    assert(!mkdir(dir, 0700));
    snprintf(sibling, sizeof sibling, "%s/%0111d.md", dir, 0);
    assert(strlen(sibling) == 255);
    snprintf(target, sizeof target, "%s.txt", sibling);
    put(sibling, "other");
    put(target, "selected");
    ui_shell_open_markdown_file(target);
    assert(!strcmp(s_pending_md_path, sibling));
    check(s_pending_md_path, "other");
    puts("A13 A separate 259-byte path queued the existing 255-byte sibling for opening");
}
""")


def legacy_tasks():
    cal = "core/caldav.c"
    program = fixture("test_a5_a6_caldav")
    assert "mock_delete(tag)" in program
    program = program.replace("mock_delete(tag)", 'mock_delete((assert(strstr(url, "/first/id0.ics")), tag))')
    run(program + r"""
int main(void) {
    ensure_init();
    strcpy(nc.url, "https://cloud.example");
    strcpy(state.nextcloud.url, nc.url);
    strcpy(state.settings.todo_cal_href, "/second/");
    strcpy(state.settings.todo_cal_name, "Second");
    /* A pre-upgrade task cache contains rows and ETags but no snap_* fields. */
""" + extract(cal, "                    if (!s_tasks_snap_href[0])", "                    const cJSON *jl") + r"""
    s_task_n = 1;
    strcpy(s_tasks[0].uid, "id0");
    strcpy(s_tasks[0].href, "/first/id0.ics");
    strcpy(s_tasks[0].etag, "\"v1\"");
    g3k_caldav_task_t row;
    g3k_caldav_task_snap_info_t info;
    assert(g3k_caldav_get_tasks_snapshot(&row, 1, &info) == 1);
    assert(info.matches_requested && !strcmp(info.list_name, "Second"));
    assert(!strcmp(row.href, "/first/id0.ics"));
    make_report(0, "VTODO");
    assert(delete_first() && deletes == 1);
    puts("A14 A legacy First task appeared under Second and the mock DELETE targeted First");
}
""")


def cell_change():
    md = "apps/app_markdown.c"
    run(fixture("test_a8_a9_table") + r"""
typedef int lv_event_t, lv_event_code_t;
enum { LV_EVENT_READY, LV_EVENT_DEFOCUSED };
static int s_cell_ref = 1, errors;
#define lv_event_get_code(e) (*(e))
#define hal_audio_play(...)
#define ui_shell_toast(...) errors++
#define ui_shell_blur_input()
#define ui_shell_set_status_right(...)
#define lv_label_set_text(...)
#define lv_textarea_set_text(t,s) strcpy(t,s)
#define lv_obj_invalidate(...)
#define lv_table_get_selected_cell(t,r,c) (*(r)=0, *(c)=1)
#define mark_dirty() (s_doc_dirty=true)
""" + extract(md, "static void update_cell_bar(void)\n{", "static void refresh_table_widget(") +
          extract(md, "static void on_cell_selected(", "static void update_top_header(void)\n{") + r"""
int main(void) {
    s_table = 1;
    s_cells = calloc(MAX_TBL_ROWS, sizeof(*s_cells));
    strcpy(s_cells[0][0], "before");
    strcpy(s_cells[0][1], "next");
    memset(input, 'a', 64);
    input[64] = 0;
    on_cell_changed(NULL);
    lv_event_t event = LV_EVENT_DEFOCUSED;
    on_cell_commit(&event);
    assert(errors == 1 && strlen(input) == 64);
    on_cell_selected(NULL);
    assert(!strcmp(input, "next") && !strcmp(s_cells[0][0], "before"));
    assert(sync_doc_from_active_view() && !strstr(s_doc_buf, "aaaa"));
    puts("A15 Selecting the next cell discarded a rejected edit and allowed saving the old value");
}
""")


def escaped_size():
    run(fixture("test_a8_a9_table") + r"""
int main(void) {
    s_rows = MAX_TBL_ROWS;
    s_cols = MAX_TBL_COLS;
    s_cells = calloc(s_rows, sizeof(*s_cells));
    for (int r = 0; r < s_rows; r++)
        for (int c = 0; c < s_cols; c++)
            memset(s_cells[r][c], '|', MAX_CELL_LEN-1);
    assert(serialize_table_to_markdown());
    assert(is_pure_markdown_table(s_doc_buf));
    size_t bytes = strlen(s_doc_buf);
    assert(bytes > MAX_TBL_PROBE_SZ);
    printf("A16 A valid %zu-byte sheet exceeded the %d-byte table detection limit\n",
           bytes, MAX_TBL_PROBE_SZ);
}
""")


def screenshots():
    usb = "hal/hal_usb.c"
    run(r"""
#include <assert.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
""" + extract("app_config.h", "#define G3K_SCREEN_W", "#define G3K_STATUS_BAR_H") + r"""
static bool scalar;
#define heap_caps_malloc(n,c) (scalar ? NULL : malloc(n))
#define heap_caps_free free
""" + extract("core/screenshot.c", "static void rotate_rgb565_to_rgb888", "static void screenshot_worker_task") +
          extract("hal/hal_input.h", "#define HAL_MOD_LCTRL", "/* Active UI input") +
          extract(usb, "#define MAX_HID_SLOTS", "typedef struct {") + r"""
enum { HID_KIND_KEYBOARD, HAL_INPUT_MODE_KEYBOARD,
       LV_KEY_ENTER, LV_KEY_ESC, LV_KEY_BACKSPACE, LV_KEY_PREV, LV_KEY_NEXT, LV_KEY_HOME,
       LV_KEY_DEL, LV_KEY_END, LV_KEY_RIGHT, LV_KEY_LEFT, LV_KEY_DOWN, LV_KEY_UP };
typedef struct {
    int in_use, kind;
    uint8_t rep_mod, rep_code, prev_keys[6];
    int64_t rep_next_us;
} hid_slot_t;
static hid_slot_t s_hid_slots[MAX_HID_SLOTS];
static int requests;
static int64_t now;
#define esp_timer_get_time() now
#define g3k_screenshot_take_async() requests++
static bool intercept(uint32_t lv_key, uint8_t mod, uint8_t hid) {
""" + extract("ui/ui_shell.c", "    if (HAL_IS_SCREENSHOT_KEY", "    /* 0. Global IME") + r"""
    return false;
}
typedef int hal_input_mode_t;
static int s_key_q = 1, s_mouse_active_until_us;
#define hal_power_wake_if_asleep() false
#define uxQueueMessagesWaiting(q) 0
#define xQueueSend(q,e,t) assert(intercept((e)->lv_key, (e)->mod, (e)->hid))
""" + extract("hal/hal_input.c", "typedef struct {", "static QueueHandle_t s_key_q") +
          extract("hal/hal_input.c", "static const char s_hid_lower", "void hal_input_push_gamepad_key(") + r"""
static void press(uint8_t mod, uint8_t code) {
    uint8_t rep[8] = {mod, 0, code};
    hid_slot_t *slot = &s_hid_slots[0];
    *slot = (hid_slot_t){ .kind = HID_KIND_KEYBOARD, .in_use = 1 };
""" + extract(usb, "        uint8_t newest_code = 0;", "    } else if (slot->kind == HID_KIND_MOUSE") + r"""
}
static void tick(void) {
""" + extract(usb, "        /* 1. Keyboard auto-repeat", "        /* 2. Gamepad UI navigation") + r"""
}
int main(void) {
    size_t pixels = G3K_SCREEN_W * G3K_SCREEN_H;
    uint16_t *src = calloc(pixels, sizeof(*src));
    uint8_t *a = malloc(3*pixels), *b = malloc(3*pixels);
    assert(src && a && b);
    for (size_t i=0; i<pixels; i++) src[i] = (uint16_t)i;
    src[pixels-G3K_SCREEN_H] = 0xf800;
    src[G3K_SCREEN_H-1] = 0x001f;
    rotate_rgb565_to_rgb888(src, a);
    scalar = true;
    rotate_rgb565_to_rgb888(src, b);
    assert(!memcmp(a,b,3*pixels));
    assert(a[0] == 255 && !a[1] && !a[2] && a[3*pixels-1] == 255);
    puts("Screenshot tiled and scalar RGB conversion matched across the full frame");
    for (int alt=0; alt<=1; alt++) {
        requests = now = 0;
        press(alt ? HAL_MOD_LALT : 0, alt ? 0x13 : 0x46);
        assert(requests == 1);
        now = HID_REPEAT_DELAY_US;
        tick();
        assert(requests == 2);
    }
    puts("A17 A held USB PrintScreen or Alt+P triggered a second capture request");
}
""")


if __name__ == "__main__":
    sync()
    calculator()
    editor_paths()
    legacy_tasks()
    cell_change()
    escaped_size()
    screenshots()
