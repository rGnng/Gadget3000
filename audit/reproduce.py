"""Reproduce observed defects on a63ddd6. Success means the defects were observed."""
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
    # Reuse the repository's C fixtures and mocks. This also runs their baseline tests.
    program = runpy.run_path(str(ROOT / "tests" / name))["program"]
    return program[:program.index("int main(void)")]


def run(program):
    with tempfile.TemporaryDirectory() as folder:
        subprocess.run(["cc", "-std=gnu11", "-Werror=implicit-function-declaration",
                        "-x", "c", "-", "-lm", "-o", "check"],
                       input=program, cwd=folder, text=True, check=True)
        subprocess.run(["./check"], cwd=folder, check=True)


def sync():
    nc = "core/nextcloud.c"
    # Restore Pass C, omitted by the baseline test. Model a second client
    # editing note.md after our PUT but before we read the folder ETag.
    fixture = harness("test_sync.py")
    before_save = fixture.index("        if (!ctx.local_io_err &&\n            (ctx.conflicts")
    run(fixture[:before_save] + r"""
        bool have_live_etag = true;
        char live_root_etag[64] = "before";
        #define nc_propfind_etag(c,u,out,n,st) \
            (listing = START SELF FILE_XML("later") END, strcpy(out,"after"), *(st)=207, ESP_OK)
""" + extract(nc, "        /* Pass C:", "        if (!ctx.local_io_err &&\n            (ctx.conflicts")
        + fixture[before_save:] + r"""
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

    scenario(8);
    listing = baseline;
    write_local("note.md", "edited");
    assert(!run() && puts_count == 1 && strstr(listing, "later"));
    nc_sync_ctx_t pre = {0};
    bool dest_matched = cache_load(&pre, root_url);
    bool need_remote_walk = false, local_error = false;
    char live_root_etag[64] = "after";
    assert(dest_matched && !strcmp(pre.root_etag, "after"));
    assert(cache_find(&pre, "note.md"));
    assert(!strcmp(cache_find(&pre, "note.md")->etag, "\"uploaded\""));
    assert(!scan_local_changes(&pre, ".", "", 0, &local_error));
    assert(!local_error && !cache_has_unseen(&pre));
""" + extract(nc, "                if (!dest_matched || !pre.root_etag", "            } else {\n                ESP_LOGW") + r"""
    assert(!need_remote_walk);
    puts("A10 New folder ETag suppressed a walk despite a stale file ETag");
    free(pre.items);
}
""")


def storage():
    sd = "core/sd_config.c"
    run(r"""
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
typedef int esp_err_t;
enum { ESP_OK, ESP_FAIL, ESP_ERR_NOT_FOUND, ESP_ERR_INVALID_STATE };
#define hal_sdcard_is_mounted() 1
#define G3K_CONFIG_PATH "config.json"
#define io_lock()
#define io_unlock()
#define ESP_LOGW(...)
#define ESP_LOGI(...)
#define cJSON_free free
#define save_wifi_nvs()
#define g3k_nextcloud_notify_dirty() notifications++
static int notifications, fail_rename, fail_sync;
#define rename(a,b) (fail_rename ? -1 : rename(a,b))
#define fsync(fd) (fail_sync ? -1 : fsync(fd))
static int g3k_sd_config_save(void) {
    char *json = strdup("{}");
""" + extract(sd, "    /* Atomic write:", "    return ESP_OK;\n}") + r"""
    return ESP_OK;
}
#define fopen(p,m) (errno=EIO, (FILE *)NULL)
""" + extract(sd, "esp_err_t g3k_sd_config_load(", "    fseek(fp, 0, SEEK_END)") + r"""
    abort();
}
#undef fopen
""" + extract("core/sys_state.c", "esp_err_t g3k_state_load_sd(", "esp_err_t g3k_state_save_settings(") + r"""
int main(void) {
    FILE *fp = fopen(G3K_CONFIG_PATH, "wb");
    assert(fp && fputs("{\"saved\":true}", fp) >= 0 && !fclose(fp));
    assert(g3k_state_load_sd() == ESP_OK);
    char buf[64];
    fp = fopen(G3K_CONFIG_PATH, "rb");
    assert(fp && fgets(buf, sizeof buf, fp) && !strcmp(buf, "{}\n") && !fclose(fp));
    puts("A2  EIO on config open led to replacement with the default fixture");
    fail_sync = 1;
    notifications = 0;
    assert(g3k_sd_config_save() == ESP_OK && notifications == 1);
    fail_sync = 0;
    fail_rename = 1;
    assert(g3k_sd_config_save() == ESP_FAIL);
    assert(access(G3K_CONFIG_PATH, F_OK) && errno == ENOENT);
    puts("A3  Failed fsync reported success and failed rename left config.json missing");
}
""")


def files():
    fm = "apps/app_files.c"
    run(r"""
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <dirent.h>
#define G3K_DIR_ROOT "."
""" + extract(fm, "#define FM_MAX_ENTRIES", "/* Clickable breadcrumb") +
        extract(fm, "static void path_join(", "static const char *path_basename(") +
        extract(fm, "static void selected_full_path(", "/* ==================== CURSOR MEMORY") + r"""
int main(void) {
    fm_entry_t entries[1] = {0};
    s_entries = entries;
    struct dirent entry = {0}, *ent = &entry;
    memset(ent->d_name, 'a', 127);
    strcpy(ent->d_name + 127, ".txt");
""" + extract(fm, "            fm_entry_t *it = &s_entries[s_entry_count++];", "            if (ent->d_type") + r"""
    char path[FM_PATH_MAX];
    selected_full_path(path, sizeof path);
    assert(strlen(path) == strlen(s_cwd) + 1 + 127);
    assert(!strncmp(path + strlen(s_cwd) + 1, ent->d_name, 127));
    puts("A4  Selected 131-byte name resolved to the 127-byte sibling path");
}
""")


def tasks():
    cal = "core/caldav.c"
    # Match the production settings fields when compiling the list selector.
    fixture = harness("test_caldav.py").replace(
        "todo_cal_href[32],todo_cal_name[32]", "todo_cal_href[160],todo_cal_name[48]"
    )
    fixture = fixture.replace(
        "#define caldav_http_req(c,u,m,d,t,r,b,n) mock_report(b,n)",
        "static char query[512];\n#define caldav_http_req(c,u,m,d,t,r,b,n) (strcpy(query,r),mock_report(b,n))"
    )
    run(fixture + r"""
typedef int esp_err_t;
enum { ESP_OK, ESP_ERR_NOT_FOUND, ESP_ERR_INVALID_STATE, HTTP_METHOD_GET, HTTP_METHOD_PUT };
#define g3k_state_save_settings()
static int g3k_caldav_sync_tasks_async(void) { return ESP_ERR_INVALID_STATE; }
#undef caldav_http_req_ex
static int writes;
static int request(int method, const char *tag, const char *payload, char **out, size_t *size) {
    if (method == HTTP_METHOD_GET) {
        *out = strdup("BEGIN:VCALENDAR\r\nBEGIN:VTODO\r\nUID:id0\r\nEND:VTODO\r\nEND:VCALENDAR\r\n");
        *size = strlen(*out);
        return 200;  // no ETag
    }
    assert(method == HTTP_METHOD_PUT && !tag && strstr(payload, "STATUS:COMPLETED"));
    writes++;
    return 204;
}
#define caldav_http_req_ex(c,u,m,d,t,tag,p,b,n,...) request(m,tag,p,b,n)
""" + extract(cal, "static void format_utc_stamp(", "static bool put_vtodo_sync(") +
        extract(cal, "esp_err_t g3k_caldav_select_task_list(", "bool g3k_caldav_is_busy(") + r"""
int main(void) {
    ensure_init();
    s_list_n = 2;
    s_lists[0].supports_vtodo = s_lists[1].supports_vtodo = true;
    strcpy(s_lists[0].href, "/first");
    strcpy(s_lists[1].href, "/second");
    strcpy(state.settings.todo_cal_href, "/first");
    make_report(1,"VTODO");
    assert(fetch_tasks_sync(NULL, &nc, true) && s_task_n == 1);
    assert(g3k_caldav_select_task_list(1) == ESP_OK);
    assert(!strcmp(state.settings.todo_cal_href, "/second"));
    assert(s_task_n == 1 && !strcmp(s_tasks[0].uid, "id0"));
    puts("A5  List switch reported success despite a busy worker and retained the old task");

    g3k_caldav_task_t task = s_tasks[0];
    task.completed = true;
    task.etag[0] = 0;
    assert(toggle_vtodo_sync(NULL, &nc, &task, NULL, 0, NULL) && writes == 1);
    puts("A6  Task toggle sent an unconditional PUT when both ETags were absent");

    assert(!setenv("TZ", "CST-8", 1));
    tzset();
    s_lists[0].supports_vevent = true;
    make_report(1, "VEVENT");
    memcpy(strstr(report, "20261201T120000Z"), "20261130T163000Z", 16);
    assert(fetch_events_sync(NULL, &nc, 2026, 11) && s_event_n == 0);
    make_report(0, "VEVENT");  // this event ended before the December UTC query
    assert(fetch_events_sync(NULL, &nc, 2026, 12) && s_event_n == 0);
    assert(strstr(query, "start=\"20261201T000000Z\""));
    puts("A11 Local Dec 1 00:30 event fell between November filtering and December query");
    free(report); free(s_tasks); free(s_lists); free(s_events);
}
""")


def table():
    md = "apps/app_markdown.c"
    run(r"""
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
static char input[100], *s_cell_ta = input;
""" + extract(md, "#define MAX_TBL_ROWS", "static int       s_next_mode") +
        extract(md, "static char  *s_doc_buf", "static void update_top_header(void);") + r"""
int main(void) {
    s_cells = calloc(MAX_TBL_ROWS, sizeof(*s_cells));
    s_rows = s_cols = 1;
    memset(input, 'a', 62);
    strcpy(input + 62, "中");
    assert(sync_doc_from_active_view());
    assert(strlen(s_cells[0][0]) == 63 && (unsigned char)s_cells[0][0][62] == 0xe4);
    puts("A8  Table save retained only the first byte of a UTF-8 character");
    strcpy(input, "east|west");
    assert(sync_doc_from_active_view() && is_pure_markdown_table(s_doc_buf));
    parse_markdown_to_table(s_doc_buf);
    assert(s_cols == 2 && !strcmp(s_cells[0][1], "west"));
    puts("A9  One cell containing a pipe reopened as two columns");
    free(s_cells); free(s_doc_buf);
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


def snapshots():
    run(r"""
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#define hal_sdcard_is_mounted() 1
#define hal_sdcard_ensure_default_dirs()
#define G3K_DIR_DCIM "."
#define hal_audio_play(...)
#define xSemaphoreTake(...) 1
#define pdTRUE 1
#define xSemaphoreGive(...)
#define time(t) (*(t) = 1800000000)
#define ui_shell_toast(s) strcpy(message, s)
#define g3k_nextcloud_notify_dirty() notifications++
static int notifications, s_meta_mtx = 1, fail_write;
static char message[128], *s_last_jpg = "first";
static size_t s_last_jpg_len = 5;
#define fwrite(p,s,n,f) (fail_write ? 0 : fwrite(p,s,n,f))
""" + extract("apps/app_video.c", "static void do_snapshot(", "static void apply_fullscreen(") + r"""
int main(void) {
    do_snapshot();
    char original[128];
    strcpy(original, message);
    assert(!strncmp(original, "CAM_", 4));
    s_last_jpg = "later";
    do_snapshot();
    assert(!strcmp(original, message));
    FILE *fp = fopen(original, "rb");
    char data[6] = {0};
    assert(fp && fread(data, 1, 5, fp) == 5 && !strcmp(data, "later") && !fclose(fp));
    fail_write = 1;
    do_snapshot();
    fp = fopen(original, "rb");
    assert(fp && fgetc(fp) == EOF && feof(fp) && !fclose(fp));
    assert(notifications == 3 && !strcmp(original, message));
    puts("A7  Same-second capture overwrote the first image, then a zero-byte write signaled success");
}
""")


if __name__ == "__main__":
    sync()
    storage()
    files()
    tasks()
    table()
    calculator()
    snapshots()
