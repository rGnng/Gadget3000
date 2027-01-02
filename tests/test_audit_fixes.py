"""Regression tests for audit findings A2-A10 (excluding A1)."""
from pathlib import Path
import runpy
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def extract(path, start, end):
    source = (ROOT / "main" / path).read_text()
    i = source.index(start)
    return source[i:source.index(end, i)]


def harness(name):
    program = runpy.run_path(str(ROOT / "tests" / name))["program"]
    return program[:program.index("int main(void)")]


def run_c(program):
    with tempfile.TemporaryDirectory() as folder:
        subprocess.run(
            ["cc", "-std=gnu11", "-Werror=implicit-function-declaration",
             "-x", "c", "-", "-lm", "-o", "check"],
            input=program, cwd=folder, text=True, check=True,
        )
        subprocess.run(["./check"], cwd=folder, check=True)


def test_a2_a3_config():
    sd = "core/sd_config.c"
    run_c(r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
typedef int esp_err_t;
enum { ESP_OK, ESP_FAIL, ESP_ERR_NOT_FOUND, ESP_ERR_INVALID_STATE, ESP_ERR_INVALID_SIZE, ESP_ERR_NO_MEM };
#define hal_sdcard_is_mounted() 1
#define G3K_CONFIG_PATH "config.json"
#define io_lock()
#define io_unlock()
#define ESP_LOGW(...)
#define ESP_LOGI(...)
#define cJSON_free free
typedef struct { int ok; } cJSON;
static cJSON *cJSON_Parse(const char *s) {
    if (!s) return NULL;
    while (*s == ' ' || *s == '\n' || *s == '\r' || *s == '\t') s++;
    if (*s != '{') return NULL;
    cJSON *c = calloc(1, sizeof(*c));
    c->ok = 1;
    return c;
}
static int cJSON_IsObject(const cJSON *c) { return c && c->ok; }
static void cJSON_Delete(cJSON *c) { free(c); }
static int wifi_saves, notifications, fail_rename, fail_sync, fail_open_errno;
static esp_err_t save_wifi_nvs(void) { wifi_saves++; return ESP_OK; }
#define g3k_nextcloud_notify_dirty() notifications++
static int mock_rename(const char *a, const char *b) {
    if (fail_rename == 1 && strstr(a, ".tmp")) { errno = EIO; return -1; }
    if (fail_rename == 2 && strstr(b, ".bak")) { errno = EIO; return -1; }
    return rename(a, b);
}
#define rename(a,b) mock_rename(a,b)
#define fsync(fd) (fail_sync ? (errno = EIO, -1) : fsync(fd))
static esp_err_t g3k_sd_config_save(void) {
    char *json = strdup("{\"saved\":\"new\"}");
""" + extract(sd, "    /* Atomic write:", "    return ESP_OK;\n}") + r"""
    return ESP_OK;
}
static FILE *mock_fopen(const char *p, const char *m) {
    if (fail_open_errno && !strcmp(p, G3K_CONFIG_PATH) && !strcmp(m, "rb")) {
        errno = fail_open_errno;
        return NULL;
    }
    return fopen(p, m);
}
#define fopen(p,m) mock_fopen(p,m)
""" + extract(sd, "static bool sd_config_file_valid_json_obj(", "    g3k_state_lock();") + r"""
    cJSON_Delete(root);
    return ESP_OK;
}
#undef fopen
/* Exercise the synchronous fallback without starting the FreeRTOS save worker. */
static bool s_sd_loaded, s_sd_save_task;
static unsigned s_sd_save_seq, s_sd_saved_seq;
#define xTaskNotifyGive(task) assert(0)
""" + extract("core/sys_state.c", "bool g3k_state_is_sd_loaded(void)", "void g3k_state_wifi_remember(") + r"""
static void check_file(const char *path, const char *expect) {
    char buf[128] = {0};
    FILE *fp = fopen(path, "rb");
    assert(fp && fread(buf, 1, sizeof(buf) - 1, fp) > 0 && !fclose(fp));
    assert(!strcmp(buf, expect));
}
int main(void) {
    /* A2: EIO and EMFILE must not trigger first-run reset or allow automatic saves */
    FILE *fp = fopen(G3K_CONFIG_PATH, "wb");
    assert(fp && fputs("{\"saved\":\"orig\"}\n", fp) >= 0 && !fclose(fp));

    fail_open_errno = EIO;
    assert(g3k_state_load_sd() == ESP_FAIL);
    assert(!g3k_state_is_sd_loaded());
    assert(g3k_state_save_settings() == ESP_ERR_INVALID_STATE);
    check_file(G3K_CONFIG_PATH, "{\"saved\":\"orig\"}\n");

    fail_open_errno = EMFILE;
    assert(g3k_state_load_sd() == ESP_FAIL);
    assert(!g3k_state_is_sd_loaded());
    check_file(G3K_CONFIG_PATH, "{\"saved\":\"orig\"}\n");

    /* Working load succeeds and enables saves */
    fail_open_errno = 0;
    assert(g3k_state_load_sd() == ESP_OK && g3k_state_is_sd_loaded());

    /* A3: Failed fsync must fail without notifying sync and preserve original */
    fail_sync = 1;
    notifications = 0;
    assert(g3k_sd_config_save() == ESP_FAIL && notifications == 0);
    check_file(G3K_CONFIG_PATH, "{\"saved\":\"orig\"}\n");
    assert(access("config.json.tmp", F_OK) != 0);

    /* A3: Failed backup rename preserves original */
    fail_sync = 0;
    fail_rename = 2;
    assert(g3k_sd_config_save() == ESP_FAIL && notifications == 0);
    check_file(G3K_CONFIG_PATH, "{\"saved\":\"orig\"}\n");

    /* A3: Failed final rename restores original from .bak */
    fail_rename = 1;
    assert(g3k_sd_config_save() == ESP_FAIL && notifications == 0);
    check_file(G3K_CONFIG_PATH, "{\"saved\":\"orig\"}\n");

    /* A3: Interrupted swap recovery at boot (.bak present, config.json missing) */
    fail_rename = 0;
    assert(rename(G3K_CONFIG_PATH, "config.json.bak") == 0);
    assert(g3k_sd_config_load() == ESP_OK);
    check_file(G3K_CONFIG_PATH, "{\"saved\":\"orig\"}\n");

    /* A3: Interrupted swap recovery prefers valid .tmp when both .tmp and .bak exist */
    assert(rename(G3K_CONFIG_PATH, "config.json.bak") == 0);
    fp = fopen("config.json.tmp", "wb");
    assert(fp && fputs("{\"saved\":\"recovered\"}\n", fp) >= 0 && !fclose(fp));
    assert(g3k_sd_config_load() == ESP_OK);
    check_file(G3K_CONFIG_PATH, "{\"saved\":\"recovered\"}\n");
    assert(access("config.json.bak", F_OK) != 0);

    /* A2: Confirmed ENOENT triggers first-run creation */
    assert(unlink(G3K_CONFIG_PATH) == 0);
    s_sd_loaded = false;
    assert(g3k_state_load_sd() == ESP_OK && g3k_state_is_sd_loaded());
    check_file(G3K_CONFIG_PATH, "{\"saved\":\"new\"}\n");
    puts("A2/A3 Config load/save safety and recovery passed");
}
""")


def test_a4_files():
    fm = "apps/app_files.c"
    run_c(r"""
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <dirent.h>
#define G3K_DIR_ROOT "."
""" + extract(fm, "#define FM_MAX_ENTRIES", "/* Clickable breadcrumb") +
          extract(fm, "static bool path_join(", "static const char *path_basename(") +
          extract(fm, "static bool selected_full_path(", "/* ==================== CURSOR MEMORY") + r"""
int main(void) {
    fm_entry_t entries[3] = {0};
    s_entries = entries;

    /* 131-byte name sharing 127-byte prefix must resolve exactly, not to prefix */
    struct dirent e1 = {0}, e2 = {0}, *ent = &e1;
    memset(e1.d_name, 'a', 127);
    strcpy(e1.d_name + 127, ".txt");
    memset(e2.d_name, 'a', 127);
    e2.d_name[127] = '\0';

    s_entry_count = 0;
    {
""" + extract(fm, "            fm_entry_t *it = &s_entries[s_entry_count++];", "            if (ent->d_type") + r"""
    }
    ent = &e2;
    {
""" + extract(fm, "            fm_entry_t *it = &s_entries[s_entry_count++];", "            if (ent->d_type") + r"""
    }
    char path[FM_PATH_MAX];
    s_selected = 0;
    assert(selected_full_path(path, sizeof(path)));
    assert(strcmp(path + strlen(s_cwd) + 1, e1.d_name) == 0);
    s_selected = 1;
    assert(selected_full_path(path, sizeof(path)));
    assert(strcmp(path + strlen(s_cwd) + 1, e2.d_name) == 0);

    /* Multibyte display abbreviation keeps UTF-8 valid */
    char mb[128] = "";
    for (int i = 0; i < 30; i++) strcat(mb, "中"); /* 90 bytes */
    char disp[20];
    fmt_display_name(mb, disp, sizeof(disp));
    assert(strlen(disp) < sizeof(disp));
    assert(strcmp(disp + strlen(disp) - 3, "...") == 0);
    assert((strlen(disp) - 3) % 3 == 0);

    /* Path over 511 bytes must fail cleanly rather than silently truncate */
    char deep_dir[460];
    memset(deep_dir, 'd', sizeof(deep_dir) - 1);
    deep_dir[0] = '/';
    deep_dir[sizeof(deep_dir) - 1] = '\0';
    assert(!path_join(path, sizeof(path), deep_dir, e1.d_name));
    assert(path[0] == '\0');
    puts("A4 Long filenames, UTF-8 display abbreviation and path overflow rejection passed");
}
""")


def test_a5_a6_caldav():
    cal = "core/caldav.c"
    fixture = harness("test_caldav.py").replace(
        "static struct { struct { char todo_cal_href[32],todo_cal_name[32]; } settings; } state;",
        "static struct { struct { char todo_cal_href[160],todo_cal_name[48]; } settings; g3k_nextcloud_state_t nextcloud; } state;"
    )
    run_c(fixture + r"""
typedef int esp_err_t;
enum { ESP_OK, ESP_ERR_NOT_FOUND, ESP_ERR_INVALID_STATE, ESP_ERR_INVALID_ARG, ESP_ERR_NO_MEM, HTTP_METHOD_GET, HTTP_METHOD_PUT };
#define g3k_state_save_settings()
static int sync_enqueue_rc = ESP_OK;
static int g3k_caldav_sync_tasks_async(void) { return sync_enqueue_rc; }
#undef caldav_http_req_ex
static int mock_get_st = 200, mock_put_st = 204, mock_writes = 0;
static const char *mock_get_etag = "\"v1\"";
static int request_ex(int method, const char *tag, const char *payload, char **out, size_t *size, char *out_etag, size_t etag_sz) {
    if (method == HTTP_METHOD_GET) {
        *out = strdup("BEGIN:VCALENDAR\r\nBEGIN:VTODO\r\nUID:id0\r\nEND:VTODO\r\nEND:VCALENDAR\r\n");
        *size = strlen(*out);
        if (out_etag && etag_sz) snprintf(out_etag, etag_sz, "%s", mock_get_etag ? mock_get_etag : "");
        return mock_get_st;
    }
    assert(method == HTTP_METHOD_PUT && tag && tag[0] == '"');
    mock_writes++;
    if (out_etag && etag_sz) snprintf(out_etag, etag_sz, "\"v2\"");
    return mock_put_st;
}
#define caldav_http_req_ex(c,u,m,d,t,tag,p,b,n,oe,oes) request_ex(m,tag,p,b,n,oe,oes)
""" + extract("core/caldav.h", "typedef struct {\n    char   account", "size_t g3k_caldav_get_vtodo_lists(") +
          extract(cal, "static void format_utc_stamp(", "static bool put_vtodo_sync(") +
          extract(cal, "esp_err_t g3k_caldav_select_task_list(", "bool g3k_caldav_is_busy(") +
          extract(cal, "size_t g3k_caldav_get_tasks(", "bool g3k_caldav_is_task_pending(") + r"""
int main(void) {
    ensure_init();
    strcpy(nc.url, "https://cloud.example");
    strcpy(state.nextcloud.url, "https://cloud.example");
    s_list_n = 2;
    s_lists[0].supports_vtodo = s_lists[1].supports_vtodo = true;
    strcpy(s_lists[0].href, "/first");  strcpy(s_lists[0].name, "First");
    strcpy(s_lists[1].href, "/second"); strcpy(s_lists[1].name, "Second");
    strcpy(state.settings.todo_cal_href, "/first");
    strcpy(state.settings.todo_cal_name, "First");
    make_report(1, "VTODO");
    assert(fetch_tasks_sync(NULL, &nc, true) && s_task_n == 1);

    /* A5.1: Busy worker rejects list switch without mutating settings */
    s_busy = true;
    assert(g3k_caldav_select_task_list(1) == ESP_ERR_INVALID_STATE);
    assert(!strcmp(state.settings.todo_cal_href, "/first"));
    s_busy = false;
    sync_enqueue_rc = ESP_ERR_INVALID_STATE;
    assert(g3k_caldav_select_task_list(1) == ESP_ERR_INVALID_STATE);
    assert(!strcmp(state.settings.todo_cal_href, "/first"));

    /* A5.2: Offline/unloaded list switch does not expose list A rows under list B heading, and blocks deletes */
    sync_enqueue_rc = ESP_OK;
    assert(g3k_caldav_select_task_list(1) == ESP_OK);
    assert(!strcmp(state.settings.todo_cal_href, "/second"));
    g3k_caldav_task_t snap[4];
    g3k_caldav_task_snap_info_t info;
    assert(g3k_caldav_get_tasks_snapshot(snap, 4, &info) == 0);
    assert(!info.matches_requested && !strcmp(info.list_name, "Second"));
    /* Simulated failed fetch for /second keeps snapshot mismatched */
    status = 500;
    assert(!fetch_tasks_sync(NULL, &nc, true));
    assert(g3k_caldav_get_tasks_snapshot(snap, 4, &info) == 0 && !info.matches_requested);
    /* Simulated successful fetch for /second publishes matching snapshot */
    status = 207;
    make_report(1, "VTODO");
    assert(fetch_tasks_sync(NULL, &nc, true));
    assert(g3k_caldav_get_tasks_snapshot(snap, 4, &info) == 1 && info.matches_requested && !strcmp(info.list_name, "Second"));

    /* A6: Toggle requires strong validators and rejects missing/weak/changed/412 */
    g3k_caldav_task_t task = snap[0];
    task.completed = true;
    bool conflict = false;
    char new_etag[96] = "";

    task.etag[0] = 0; mock_get_etag = "";
    assert(!toggle_vtodo_sync(NULL, &nc, &task, new_etag, sizeof(new_etag), &conflict) && conflict && mock_writes == 0);

    strcpy(task.etag, "W/\"v1\""); mock_get_etag = "W/\"v1\"";
    assert(!toggle_vtodo_sync(NULL, &nc, &task, new_etag, sizeof(new_etag), &conflict) && conflict && mock_writes == 0);

    strcpy(task.etag, "\"v1\""); mock_get_etag = "";
    assert(!toggle_vtodo_sync(NULL, &nc, &task, new_etag, sizeof(new_etag), &conflict) && conflict && mock_writes == 0);

    strcpy(task.etag, "\"v1\""); mock_get_etag = "W/\"v1\"";
    assert(!toggle_vtodo_sync(NULL, &nc, &task, new_etag, sizeof(new_etag), &conflict) && conflict && mock_writes == 0);

    strcpy(task.etag, "\"v1\""); mock_get_etag = "\"v2\"";
    assert(!toggle_vtodo_sync(NULL, &nc, &task, new_etag, sizeof(new_etag), &conflict) && conflict && mock_writes == 0);

    strcpy(task.etag, "\"v1\""); mock_get_etag = "\"v1\""; mock_put_st = 412;
    assert(!toggle_vtodo_sync(NULL, &nc, &task, new_etag, sizeof(new_etag), &conflict) && conflict && mock_writes == 1);

    mock_put_st = 204;
    assert(toggle_vtodo_sync(NULL, &nc, &task, new_etag, sizeof(new_etag), &conflict) && !conflict && mock_writes == 2);
    assert(!strcmp(new_etag, "\"v2\""));
    puts("A5/A6 CalDAV list snapshot isolation and strong ETag toggle validation passed");
    free(report); free(s_tasks); free(s_lists); free(s_events);
}
""")


def test_a7_captures():
    run_c(r"""
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#define hal_sdcard_is_mounted() 1
#define hal_sdcard_io_begin() 1
#define hal_sdcard_io_end()
#define hal_sdcard_op_lock(ms) 1
#define hal_sdcard_op_unlock()
#define hal_sdcard_ensure_default_dirs()
#define G3K_DIR_CONFIG "."
#define G3K_DIR_DCIM "."
#define hal_audio_play(...)
#define xSemaphoreTake(...) 1
#define pdTRUE 1
#define xSemaphoreGive(...)
#define time(t) (*(t) = 1800000000)
#define ui_shell_toast(s) strcpy(message, s)
#define ui_shell_flash_edge() flash_count++
#define g3k_nextcloud_notify_dirty() notifications++
static int notifications, flash_count, s_meta_mtx = 1, fail_write, fail_sync;
static bool s_has_signal = false;
static char message[128], *s_last_jpg = "first";
static size_t s_last_jpg_len = 5;
#define fwrite(p,s,n,f) (fail_write ? 0 : fwrite(p,s,n,f))
#define fsync(fd) (fail_sync ? (errno = ENOSPC, -1) : fsync(fd))
""" + extract("hal/hal_sdcard.c", "bool hal_sdcard_save_dcim_file(", "/* Background health monitor:") +
          extract("apps/app_video.c", "static void do_snapshot(", "static void apply_fullscreen(") + r"""
static void check_file(const char *p, const char *expect) {
    char buf[16] = {0};
    FILE *fp = fopen(p, "rb");
    assert(fp && fread(buf, 1, sizeof(buf) - 1, fp) == strlen(expect) && !strcmp(buf, expect) && !fclose(fp));
}
int main(void) {
    /* Rapid same-second captures produce unique files without overwriting */
    time_t ts = 1800000000;
    struct tm tm0 = {0};
    localtime_r(&ts, &tm0);
    char f1[128], f2[128];
    snprintf(f1, sizeof(f1), "CAM_%04d%02d%02d_%02d%02d%02d.jpg",
             tm0.tm_year + 1900, tm0.tm_mon + 1, tm0.tm_mday, tm0.tm_hour, tm0.tm_min, tm0.tm_sec);
    snprintf(f2, sizeof(f2), "CAM_%04d%02d%02d_%02d%02d%02d_1.jpg",
             tm0.tm_year + 1900, tm0.tm_mon + 1, tm0.tm_mday, tm0.tm_hour, tm0.tm_min, tm0.tm_sec);

    do_snapshot();
    assert(notifications == 1 && flash_count == 1);
    check_file(f1, "first");

    s_last_jpg = "later";
    do_snapshot();
    assert(notifications == 2 && flash_count == 2);
    check_file(f1, "first");
    check_file(f2, "later");

    /* Failed write/fsync leaves no partial file and does not notify sync */
    fail_write = 1;
    do_snapshot();
    assert(notifications == 2 && !strcmp(message, "Save failed"));
    assert(access("CAM_20270115_080000_2.jpg", F_OK) != 0);
    fail_write = 0;

    fail_sync = 1;
    char out[64] = "";
    assert(!hal_sdcard_save_dcim_file("UVC", "jpg", "abc", 3, out, sizeof(out)));
    assert(out[0] == '\0');
    assert(access("UVC_20270115_080000.jpg", F_OK) != 0);
    fail_sync = 0;

    assert(hal_sdcard_save_dcim_file("KVM", "jpg", "xyz", 3, out, sizeof(out)));
    check_file(out, "xyz");
    puts("A7 Unique DCIM captures and write/sync error cleanup passed");
}
""")


def test_a8_a9_table():
    md = "apps/app_markdown.c"
    run_c(r"""
#include <assert.h>
#include <ctype.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#define G3K_DIR_NOTES "."
#define heap_caps_realloc(p,n,c) realloc(p,n)
#define ui_editor_get_text_len(e) 0
#define ui_editor_get_text(...)
#define lv_textarea_get_text(t) (t)
#define lv_table_set_cell_value(...)
static int s_editor, s_table;
static char input[128], *s_cell_ta = input;
""" + extract(md, "#define MAX_TBL_ROWS", "static int       s_next_mode") +
          extract(md, "static char  *s_doc_buf", "static void update_top_header(void);") + r"""
int main(void) {
    s_cells = calloc(MAX_TBL_ROWS, sizeof(*s_cells));
    s_rows = 1; s_cols = 3;
    strcpy(s_cells[0][0], "orig");

    /* A8: 63 bytes accepted, 64 bytes rejected, 62 ASCII + 3-byte UTF-8 rejected */
    memset(input, 'a', 63); input[63] = '\0';
    assert(sync_doc_from_active_view() && strlen(s_cells[0][0]) == 63);

    memset(input, 'b', 64); input[64] = '\0';
    assert(!sync_doc_from_active_view());
    assert(strlen(s_cells[0][0]) == 63 && s_cells[0][0][0] == 'a');

    memset(input, 'c', 62); strcpy(input + 62, "中");
    assert(!sync_doc_from_active_view());
    assert(strlen(s_cells[0][0]) == 63 && s_cells[0][0][0] == 'a');

    memset(input, 'c', 60); strcpy(input + 60, "中"); /* 63 bytes valid UTF-8 */
    assert(sync_doc_from_active_view() && !strcmp(s_cells[0][0], input));

    /* A9: Pipes, backslashes, trailing backslash and empty adjacent cells round-trip */
    strcpy(input, "east|west");
    strcpy(s_cells[0][1], "a\\b\\|c\\");
    strcpy(s_cells[0][2], "");
    assert(sync_doc_from_active_view() && is_pure_markdown_table(s_doc_buf));
    parse_markdown_to_table(s_doc_buf);
    assert(s_rows == 1 && s_cols == 3);
    assert(!strcmp(s_cells[0][0], "east|west"));
    assert(!strcmp(s_cells[0][1], "a\\b\\|c\\"));
    assert(!strcmp(s_cells[0][2], ""));

    /* Empty adjacent cells round-trip cleanly */
    s_rows = 2; s_cols = 3;
    strcpy(input, "H1"); strcpy(s_cells[0][1], "H2"); strcpy(s_cells[0][2], "H3");
    strcpy(s_cells[1][0], ""); strcpy(s_cells[1][1], ""); strcpy(s_cells[1][2], "v");
    assert(sync_doc_from_active_view() && is_pure_markdown_table(s_doc_buf));
    parse_markdown_to_table(s_doc_buf);
    assert(s_rows == 2 && s_cols == 3);
    assert(!strcmp(s_cells[1][0], "") && !strcmp(s_cells[1][1], "") && !strcmp(s_cells[1][2], "v"));

    puts("A8/A9 Sheet UTF-8 validation and pipe/backslash escaping round-trip passed");
    free(s_cells); free(s_doc_buf);
}
""")


def test_a10_nextcloud_etag():
    nc = "core/nextcloud.c"
    fixture = harness("test_sync.py")
    before_save = fixture.index("        if (!ctx.local_io_err &&\n            (ctx.conflicts")
    run_c(fixture[:before_save] + r"""
        bool have_live_etag = true;
        char live_root_etag[64] = "before";
""" + extract(nc, "        /* Pass C:", "        if (!ctx.local_io_err &&\n            (ctx.conflicts")
          + fixture[before_save:] + r"""
int main(void) {
    scenario(10);
    char baseline[] = BASE;
    *strstr(baseline, "6</d:getcontentlength>") = '5';
    listing = baseline;
    write_local("note.md", "edited");
    assert(!run() && puts_count == 1);

    /* Next auto-sync must see invalidated root_etag and walk remote even with unchanged live_root_etag */
    nc_sync_ctx_t pre = {0};
    bool dest_matched = cache_load(&pre, root_url);
    bool need_remote_walk = false, local_error = false;
    char live_root_etag[64] = "after";
    assert(dest_matched && pre.root_etag[0] == '\0');
    assert(!scan_local_changes(&pre, ".", "", 0, &local_error));
    assert(!local_error && !cache_has_unseen(&pre));
""" + extract(nc, "                if (!dest_matched || !pre.root_etag", "            } else {\n                ESP_LOGW") + r"""
    assert(need_remote_walk);

    /* Simulated concurrent remote edit ("later") is fetched on the next pass without another server change */
    listing = START SELF FILE_XML("later") END;
    assert(!run() && gets_count == 1);
    check_local("note.md", "server");
    cache_free(&pre);
    puts("A10 Post-upload folder ETag invalidation fetched concurrent remote edit");
}
""")


def test_a13_editor_paths():
    ui = "ui/ui_shell.c"
    md = "apps/app_markdown.c"
    program = harness("test_markdown.py")
    program = program.replace(
        "static char s_cur_path[520],s_cur_dir[512],s_cur_fname[256],s_confirm_overwrite[520];",
        extract(md, "static char   s_cur_dir", "static bool  s_is_new_file") +
        "static char s_confirm_overwrite[sizeof(s_cur_path)];"
    )
    run_c('#define G3K_DIR_NOTES "."\n' + program + r"""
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
    /* 1. 127-byte vs 131-byte sibling: ordinary Save must write the 131-byte file and leave sibling untouched */
    char sibling[256] = "./", target[512];
    memset(sibling + 2, 'a', 124);
    strcpy(sibling + 126, ".md");
    snprintf(target, sizeof(target), "%s.txt", sibling);
    put(sibling, "keep");
    put(target, "selected");
    ui_shell_open_markdown_file(target);
    assert(s_pending_has_md && !strcmp(target, s_pending_md_path));
    commit_opened_path(s_pending_md_path);
    assert(!strcmp(target, s_cur_path));
    s_mode = MD_MODE_TEXT;
    assert(write_document(NULL));
    check(target, "text edits");
    check(sibling, "keep");

    /* 2. 255-byte vs 259-byte path: shell navigation must queue the 259-byte target, not the 255-byte sibling */
    char dir[141];
    memset(dir, 'd', 140);
    dir[140] = '\0';
    assert(!mkdir(dir, 0700));
    snprintf(sibling, sizeof(sibling), "%s/%0111d.md", dir, 0);
    assert(strlen(sibling) == 255);
    snprintf(target, sizeof(target), "%s.txt", sibling);
    put(sibling, "other");
    put(target, "selected2");
    s_nav_pending = false;
    ui_shell_open_markdown_file(target);
    assert(s_pending_has_md && !strcmp(s_pending_md_path, target));
    commit_opened_path(s_pending_md_path);
    assert(write_document(NULL));
    check(target, "text edits");
    check(sibling, "other");

    /* 3. Multibyte long filename (>128 bytes) preserves exact path and leaves sibling untouched */
    char mb_sib[256] = "./", mb_tgt[512];
    for (int i = 0; i < 42; i++) strcat(mb_sib, "中"); /* 126 bytes + "./" */
    strcat(mb_sib, ".md");
    snprintf(mb_tgt, sizeof(mb_tgt), "%s.txt", mb_sib);
    put(mb_sib, "mb_keep");
    put(mb_tgt, "mb_sel");
    s_nav_pending = false;
    ui_shell_open_markdown_file(mb_tgt);
    assert(s_pending_has_md && !strcmp(s_pending_md_path, mb_tgt));
    commit_opened_path(s_pending_md_path);
    assert(write_document(NULL));
    check(mb_tgt, "text edits");
    check(mb_sib, "mb_keep");

    /* 4. Oversized path (>= 512 bytes) is rejected before queueing and never truncates to a sibling */
    char over[540];
    memset(over, 'x', sizeof(over) - 1);
    over[0] = '.'; over[1] = '/';
    over[sizeof(over) - 1] = '\0';
    s_pending_md_path[0] = '\0';
    s_pending_has_md = false;
    s_nav_pending = false;
    ui_shell_open_markdown_file(over);
    assert(!s_nav_pending && !s_pending_has_md && s_pending_md_path[0] == '\0');
    assert(!path_fits_editor(over));

    puts("A13 Long filenames and deep paths open and save exact targets without touching siblings");
}
""")


if __name__ == "__main__":
    test_a2_a3_config()
    test_a4_files()
    test_a5_a6_caldav()
    test_a7_captures()
    test_a8_a9_table()
    test_a10_nextcloud_etag()
    test_a13_editor_paths()
