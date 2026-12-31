"""Regression tests for A18, A19, A20, A21, A22, A24, A25, and A26 storage fixes."""
from functools import lru_cache
from pathlib import Path
import runpy

root = Path(__file__).resolve().parents[1]
helpers = runpy.run_path(str(root / "tests/test_audit_fixes.py"))
extract, run, harness = (helpers[k] for k in ("extract", "run_c", "harness"))
harness = lru_cache(maxsize=None)(harness)

common = r"""
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#define ESP_LOGI(...)
#define ESP_LOGW(...)
#define ESP_LOGE(...)
#define MALLOC_CAP_SPIRAM 0
#define MALLOC_CAP_8BIT 0
#define hal_sdcard_is_mounted() true
#define hal_sdcard_io_begin() true
#define hal_sdcard_io_end()
#define hal_sdcard_op_lock(ms) true
#define hal_sdcard_op_unlock()
#define heap_caps_calloc(n,s,c) calloc(n,s)
#define heap_caps_malloc(n,c) malloc(n)
static void seed(const char *p, const char *text) {
    FILE *f = fopen(p, "wb");
    assert(f && fputs(text, f) >= 0 && !fclose(f));
}
static void expect(const char *p, const char *text) {
    FILE *f = fopen(p, "rb");
    char buf[512] = {0};
    assert(f && fread(buf, 1, sizeof(buf) - 1, f) == strlen(text) && !fclose(f));
    assert(!strcmp(buf, text));
}
"""

atomic_fn = "bool hal_sdcard_write_file_atomic(" + (
    (root / "main/hal/hal_sdcard.c")
    .read_text()
    .split("bool hal_sdcard_write_file_atomic(")[1]
)


def test_a18_ssh_key_safety():
    keys = "core/ssh_key.c"
    run(common + r"""
typedef int esp_err_t;
enum { ESP_OK = 0, ESP_FAIL = -1, ESP_ERR_INVALID_STATE = 0x103 };
static bool s_mounted = true;
static int attempts, directories, probes;
static bool sim_eio = true;
#define G3K_DIR_ROOT "."
#define G3K_DIR_CONFIG "."
#define G3K_DIR_NOTES "./notes"
#define G3K_DIR_DCIM "./dcim"
#define G3K_DIR_LOGS "./logs"
#define G3K_DIR_DICT "./dict"
#define G3K_DIR_APPS "./apps"
#define G3K_DIR_FONTS "./fonts"
#define G3K_DIR_SSH "./ssh"
#define G3K_SSH_PRIVKEY_PATH "./ssh/id_ecdsa"
#define G3K_SSH_PUBKEY_PATH "./ssh/id_ecdsa.pub"
static int mock_stat(const char *path, struct stat *st) {
    probes++;
    if (sim_eio) { errno = EIO; return -1; }
    return stat(path, st);
}
static int mock_mkdir(const char *path, mode_t m) {
    directories++;
    return mkdir(path, m);
}
#define stat(a, b) mock_stat(a, b)
#define mkdir(a, b) mock_mkdir(a, b)
static esp_err_t generate_ecdsa_p256_on_sd(void) { attempts++; return ESP_OK; }
""" + extract(keys, "static bool file_exists_checked(", "static esp_err_t generate_ecdsa_p256_on_sd(")
        + extract(keys, "esp_err_t g3k_ssh_key_ensure_test_key(", "static const char *const s_pub_candidates")
        + extract("hal/hal_sdcard.c", "void hal_sdcard_ensure_default_dirs(", "static void refresh_stats_locked(")
        + r"""
#undef stat
#undef mkdir
int main(void) {
    hal_sdcard_ensure_default_dirs();
    assert(attempts == 0);

    probes = 0;
    assert(g3k_ssh_key_ensure_test_key() == ESP_FAIL);
    assert(attempts == 0);

    sim_eio = false;
    mkdir("./ssh", 0775);
    seed("./ssh/id_ecdsa", "short");
    assert(g3k_ssh_key_ensure_test_key() == ESP_OK);
    assert(attempts == 0);
    expect("./ssh/id_ecdsa", "short");

    assert(write_text_file_excl("./ssh/id_ecdsa", "clobbered") != ESP_OK);
    expect("./ssh/id_ecdsa", "short");
    assert(write_text_file_excl("./ssh/fresh", "brandnew") == ESP_OK);
    expect("./ssh/fresh", "brandnew");

    puts("A18 SSH key decoupling, EIO/partial preservation and O_EXCL write passed");
}
""")


def test_a19_history_merge(app, prefix):
    run(common + f"""
#define G3K_DIR_CONFIG "."
#define {prefix}_HIST_PATH "history.txt"
#define {prefix}_HIST_MAX 100
#define {prefix}_HIST_LEN 160
static char (*s_hist)[{prefix}_HIST_LEN];
""" + r"""
static bool s_hist_loaded;
static size_t s_hist_cnt;
static int setups;
#define hal_sdcard_ensure_default_dirs() (++setups)
""" + atomic_fn + r"""
static bool fail_open = true;
static FILE *fault_open(const char *p, const char *mode) {
    if (fail_open && !strcmp(mode, "rb")) { errno = EIO; return NULL; }
    return fopen(p, mode);
}
#define fopen fault_open
""" + extract(f"apps/app_{app}.c", "static void hist_append_unique_mem(", "static void hist_step(")
        + r"""
#undef fopen
int main(void) {
    seed("history.txt", "one\ntwo\n");
    hist_ensure_loaded();
    hist_push("pending_during_eio");
    assert(setups == 0);
    expect("history.txt", "one\ntwo\n");

    fail_open = false;
    hist_push("three");
    assert(setups == 0);
    expect("history.txt", "one\ntwo\npending_during_eio\nthree\n");

    seed("history.txt", "external update\n");
    hist_push("four");
    expect("history.txt", "external update\none\ntwo\npending_during_eio\nthree\nfour\n");

    free(s_hist);
""" + f'    puts("A19 ({app}) history EIO preservation and merge passed");\n}}\n')


def test_a20_known_hosts_safety():
    run(common + r"""
#define G3K_DIR_ROOT "."
#define G3K_DIR_CONFIG "."
#define G3K_DIR_SSH "."
#define SSH_KNOWN_HOSTS "known_hosts"
#define ssh_rx_str_ctx(...)
""" + atomic_fn + r"""
static bool fail_alloc, fail_open;
static FILE *fault_open(const char *p, const char *mode) {
    if (fail_open && !strcmp(mode, "rb")) { errno = EIO; return NULL; }
    return fopen(p, mode);
}
#define fopen fault_open
#undef heap_caps_malloc
#define heap_caps_malloc(n,c) (fail_alloc ? NULL : malloc(n))
static void record(const char *host, const char *b64val) {
    char prefix[128];
    snprintf(prefix, sizeof(prefix), "%s example ", host);
    size_t plen = strlen(prefix);
    char *b64 = strdup(b64val);
    char *out_buf = calloc(1, 32768);
    const char *host_tok = host, *type_str = "example";
""" + extract("apps/app_ssh.c", "    size_t opos = 0;\n    bool already_exact", "static void audit_negotiated_crypto(")
        + r"""
#undef fopen
int main(void) {
    seed("known_hosts", "first example dummy\nsecond example dummy\n");

    fail_open = true; fail_alloc = false;
    record("new", "dummy");
    expect("known_hosts", "first example dummy\nsecond example dummy\n");

    fail_open = false; fail_alloc = true;
    record("new", "dummy");
    expect("known_hosts", "first example dummy\nsecond example dummy\n");

    fail_open = false; fail_alloc = false;
    record("new", "dummy");
    expect("known_hosts", "first example dummy\nsecond example dummy\nnew example dummy\n");

    puts("A20 known_hosts EIO/OOM preservation and atomic update passed");
}
""")


def test_a21_caldav_discovery():
    cal = "core/caldav.c"
    run(common + extract("core/caldav.h", "#define G3K_CALDAV_MAX_LISTS", "typedef struct {\n    char    href")
        + r"""
static g3k_caldav_list_t s_lists[G3K_CALDAV_MAX_LISTS];
static size_t s_list_n;
static int saves;
static struct { struct { char todo_cal_href[160], todo_cal_name[48]; } settings; } state;
#define g3k_state_get() (&state)
#define g3k_state_lock()
#define g3k_state_unlock()
#define g3k_state_save_settings() (++saves)
#define xSemaphoreTake(...)
#define xSemaphoreGive(...)
#define ps_calloc calloc
""" + extract(cal, "static void xml_unescape(", "static void ics_unescape(")
        + """static bool discover(char *body, size_t blen, bool allow_todo_autoselect) {\n"""
        + extract(cal, "    g3k_caldav_list_t *tmp = ps_calloc(", "static bool decode_calendar_data(")
        + r"""
int main(void) {
    char *body17 = calloc(1, 8192);
    for (int i = 1; i <= 17; i++) {
        char row[256];
        snprintf(row, sizeof(row), "<response><href>/list%d/</href>"
            "<resourcetype><calendar/></resourcetype>"
            "<supported-calendar-component-set><comp name=\"VTODO\"/>"
            "</supported-calendar-component-set></response>", i);
        strcat(body17, row);
    }

    strcpy(state.settings.todo_cal_href, "/list17/");
    assert(discover(body17, strlen(body17), true));
    assert(s_list_n == 16 && saves == 0 && !strcmp(state.settings.todo_cal_href, "/list17/"));

    state.settings.todo_cal_href[0] = '\0';
    const char *one_list = "<response><href>/list1/</href><resourcetype><calendar/></resourcetype>"
                           "<supported-calendar-component-set><comp name=\"VTODO\"/></supported-calendar-component-set></response>";
    assert(discover(strdup(one_list), strlen(one_list), false));
    assert(saves == 0 && state.settings.todo_cal_href[0] == '\0');

    assert(discover(strdup(one_list), strlen(one_list), true));
    assert(saves == 1 && !strcmp(state.settings.todo_cal_href, "/list1/"));

    puts("A21 CalDAV discovery selection safety passed");
}
""")


def test_a22_sibling_preservation():
    run(harness("test_markdown.py") + r"""
int main(void) {
    s_mode = MD_MODE_TEXT;
    commit_opened_path("./A.md");
    FILE *f = fopen("A.md", "wb"); assert(f && !fclose(f));
    f = fopen("A.md.tmp", "wb"); assert(f && fputs("user temporary", f) >= 0 && !fclose(f));
    f = fopen("A.md.bak", "wb"); assert(f && fputs("user backup", f) >= 0 && !fclose(f));
    assert(write_document(NULL));
    check("A.md", "text edits");
    check("A.md.tmp", "user temporary");
    check("A.md.bak", "user backup");
    puts("A22 (markdown) user sibling preservation passed");
}
""")
    run(harness("test_sync.py") + r"""
int main(void) {
    scenario(1);
    write_local("note.md.nc.tmp", "user temporary");
    write_local("note.md.nc.bak", "user backup");
    listing = START SELF FILE_XML("server") END;
    assert(!run() && gets_count == 1);
    check_local("note.md", "server");
    check_local("note.md.nc.tmp", "user temporary");
    check_local("note.md.nc.bak", "user backup");
    assert(should_skip_name("note.md.g3k_tmp0"));
    assert(should_skip_name("note.md.g3k_bak12"));
    assert(should_skip_name("note.md.nc_tmp0"));
    assert(should_skip_name("note.md.nc_bak3"));
    assert(!should_skip_name("note.md"));
    puts("A22 (nextcloud) user sibling preservation and internal temp skip passed");
}
""")


def test_a24_sd_save_backoff():
    run(common + r"""
#include <setjmp.h>
static jmp_buf finished;
static bool s_sd_loaded = true;
static bool mounted = false;
static int attempts, elapsed, waits_seen;
static uint32_t s_sd_save_seq = 1, s_sd_saved_seq = 0;
static void *s_sd_save_task = NULL;
#undef hal_sdcard_is_mounted
#define hal_sdcard_is_mounted() mounted
#define xTaskNotifyGive(t) ((void)(t))
#define TickType_t uint32_t
#define pdTRUE 1
#define portMAX_DELAY (-1)
#define pdMS_TO_TICKS(ms) (ms)
#define xTaskGetTickCount() elapsed
#define ESP_OK 0
#define g3k_sd_config_save() (attempts++, -1)
static int ulTaskNotifyTake(int clear, int wait) {
    if (wait == portMAX_DELAY) {
        waits_seen++;
        if (waits_seen == 1) return 1;
        if (waits_seen == 2) {
            assert(attempts == 0);
            mounted = true;
            return 1;
        }
        longjmp(finished, 1);
    }
    elapsed += wait;
    if (attempts == 5) longjmp(finished, 1);
    return 0;
}
""" + extract("core/sys_state.c", "static void sd_save_worker(void *arg)\n{", "bool g3k_state_is_sd_loaded(")
        + r"""
int main(void) {
    if (!setjmp(finished)) sd_save_worker(NULL);
    assert(attempts == 5 && elapsed >= 15000);
    puts("A24 SD config save pause-when-unmounted and backoff passed");
}
""")


def test_a25_atomic_cache_write():
    run(common + r"""
static bool short_wr = true;
static size_t fault_fwrite(const void *p, size_t s, size_t n, FILE *f) {
    if (short_wr && s * n > 2) return fwrite(p, 1, 2, f);
    return fwrite(p, s, n, f);
}
#define fwrite fault_fwrite
""" + atomic_fn + r"""
#undef fwrite
int main(void) {
    seed("cache.json", "previous");
    seed("cache.json.tmp", "user_tmp");
    seed("cache.json.bak", "user_bak");

    short_wr = true;
    assert(!hal_sdcard_write_file_atomic("cache.json", "replacement", 11));
    expect("cache.json", "previous");
    expect("cache.json.tmp", "user_tmp");
    expect("cache.json.bak", "user_bak");
    assert(access("cache.json.g3k_tmp0", F_OK) != 0);

    short_wr = false;
    assert(hal_sdcard_write_file_atomic("cache.json", "replacement", 11));
    expect("cache.json", "replacement");
    expect("cache.json.tmp", "user_tmp");
    expect("cache.json.bak", "user_bak");

    puts("A25 atomic cache write short-write safety passed");
}
""")


def test_a26_unique_serial_log():
    run(common + r"""
#define G3K_DIR_CONFIG "."
#define G3K_DIR_LOGS "."
#define log_session_end()
#define fmt_timestamp_ms(dst,n,fmt) snprintf(dst,n,"20261231_090000_123")
static FILE *s_log_fp;
static void start(void) {
""" + extract("apps/app_serial.c", "    log_session_end();\n    if (!hal_sdcard_is_mounted())", "    if (s_trans == SER_TRANS_USB)")
        + r"""
}
int main(void) {
    const char *p0 = "./serial_20261231_090000_123.log";
    const char *p1 = "./serial_20261231_090000_123_1.log";
    seed(p0, "earlier session");
    start();
    assert(s_log_fp && !fclose(s_log_fp));
    expect(p0, "earlier session");
    assert(access(p1, F_OK) == 0);
    puts("A26 unique O_EXCL serial log creation passed");
}
""")


if __name__ == "__main__":
    test_a18_ssh_key_safety()
    test_a19_history_merge("serial", "SER")
    test_a19_history_merge("ssh", "SSH")
    test_a20_known_hosts_safety()
    test_a21_caldav_discovery()
    test_a22_sibling_preservation()
    test_a24_sd_save_backoff()
    test_a25_atomic_cache_write()
    test_a26_unique_serial_log()
