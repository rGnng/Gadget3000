"""Reproduce storage side effects on de3dc62 with synthetic data and no device or network."""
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
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#define ESP_LOGI(...)
#define ESP_LOGW(...)
#define hal_sdcard_is_mounted() true
#define heap_caps_calloc(n,s,c) calloc(n,s)
#define heap_caps_malloc(n,c) malloc(n)
static void seed(const char *p, const char *text) {
    FILE *f = fopen(p, "wb");
    assert(f && fputs(text, f) >= 0 && !fclose(f));
}
static void expect(const char *p, const char *text) {
    FILE *f = fopen(p, "rb");
    char buf[256] = {0};
    assert(f && fread(buf, 1, sizeof(buf), f) == strlen(text) && !fclose(f));
    assert(!strcmp(buf, text));
}
"""


def setup_side_effect():
    # Stop at the generator boundary. No key material is created or read.
    keys = "core/ssh_key.c"
    run(common + r"""
typedef int esp_err_t;
enum { ESP_OK, ESP_ERR_INVALID_STATE };
static bool s_mounted = true;
static int attempts, directories, probes;
#define G3K_DIR_CONFIG "."
#define G3K_DIR_SSH "./ssh"
#define G3K_SSH_PRIVKEY_PATH "./ssh/id_ecdsa"
#define G3K_SSH_PUBKEY_PATH "./ssh/id_ecdsa.pub"
#define mkdir(path,mode) (++directories)
#define stat(path,st) (++probes, errno=EIO, -1)
static int generate_ecdsa_p256_on_sd(void) { attempts++; return 0; }
""" + extract(keys, "static bool file_nonempty(", "static esp_err_t write_text_file(")
        + extract(keys, "esp_err_t g3k_ssh_key_ensure_test_key(", "static const char *const s_pub_candidates")
        + extract("hal/hal_sdcard.c", "void hal_sdcard_ensure_default_dirs(", "static void refresh_stats_locked(")
        + r"""
int main(void) {
    hal_sdcard_ensure_default_dirs();
    assert(attempts == 1 && probes == 6 && directories == 10);
    puts("A18  Six EIO results triggered key generation during directory setup");
}
""")


def history(app, prefix):
    run(common + f"""
#define {prefix}_HIST_PATH "history.txt"
#define {prefix}_HIST_MAX 100
#define {prefix}_HIST_LEN 160
static char (*s_hist)[{prefix}_HIST_LEN];
""" + r"""
static bool s_hist_loaded;
static size_t s_hist_cnt;
static int setups;
#define hal_sdcard_ensure_default_dirs() (++setups)
static bool fail_open = true;
static FILE *fault_open(const char *p, const char *mode) {
    if (fail_open && !strcmp(mode, "rb")) { errno = EIO; return NULL; }
    return fopen(p, mode);
}
#define fopen fault_open
""" + extract(f"apps/app_{app}.c", "static void hist_ensure_loaded(", "static void hist_step(")
        + r"""
#undef fopen
int main(void) {
    seed("history.txt", "one\ntwo\n");
    hist_ensure_loaded();
    fail_open = false;
    hist_push("three");
    assert(setups == 1);
    expect("history.txt", "three\n");
    seed("history.txt", "external update\n");
    hist_push("four");
    expect("history.txt", "three\nfour\n");
    free(s_hist);
""" + f'    puts("A19  {app} replaced history after a failed open");\n}}\n')


def known_hosts():
    # Isolate the local file update after formatting a synthetic record.
    run(common + r"""
#define SSH_KNOWN_HOSTS "known_hosts"
#define ssh_rx_str_ctx(...)
static bool fail_alloc;
static FILE *fault_open(const char *p, const char *mode) {
    if (!fail_alloc && !strcmp(mode, "rb")) { errno=EIO; return NULL; }
    return fopen(p, mode);
}
#define fopen fault_open
#undef heap_caps_malloc
#define heap_caps_malloc(n,c) (fail_alloc ? NULL : malloc(n))
static void record(void) {
    char prefix[]="new example ";
    size_t plen=strlen(prefix);
    char *b64=strdup("dummy");
    char *out_buf=calloc(1,32768);
    const char *host_tok="new", *type_str="example";
""" + extract("apps/app_ssh.c", "    size_t opos = 0;\n    bool already_exact", "static void audit_negotiated_crypto(")
        + r"""
#undef fopen
int main(void) {
    for (int i=0; i<2; i++) {
        fail_alloc = i;
        seed("known_hosts", "first example dummy\nsecond example dummy\n");
        record();
        expect("known_hosts", "new example dummy\n");
        assert(access("known_hosts.bak", F_OK) != 0);
    }
    puts("A20  Failed open or line allocation discarded both unrelated host records");
}
""")


def calendar():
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
        + """static bool discover(char *body, size_t blen) {\n"""
        + extract(cal, "    g3k_caldav_list_t *tmp = ps_calloc(", "static bool decode_calendar_data(")
        + r"""
int main(void) {
    char *body=calloc(1,8192);
    for (int i=1; i<=17; i++) {
        char row[256];
        snprintf(row,sizeof(row),"<response><href>/list%d/</href>"
            "<resourcetype><calendar/></resourcetype>"
            "<supported-calendar-component-set><comp name=\"VTODO\"/>"
            "</supported-calendar-component-set></response>",i);
        strcat(body,row);
    }
    strcpy(state.settings.todo_cal_href,"/list17/");
    size_t len=strlen(body);
    assert(discover(body,len));
    assert(s_list_n==16 && saves==1 && !strcmp(state.settings.todo_cal_href,"/list1/"));
    puts("A21  Discovery omitted list 17 and requested a settings save for list 1");
}
""")


def siblings():
    run(harness("test_markdown.py") + r"""
int main(void) {
    s_mode=MD_MODE_TEXT;
    commit_opened_path("./A.md");
    FILE *f=fopen("A.md","wb"); assert(f && !fclose(f));
    f=fopen("A.md.tmp","wb"); assert(f && fputs("user temporary",f)>=0 && !fclose(f));
    f=fopen("A.md.bak","wb"); assert(f && fputs("user backup",f)>=0 && !fclose(f));
    assert(write_document(NULL));
    check("A.md","text edits");
    assert(access("A.md.tmp",F_OK) && access("A.md.bak",F_OK));
    puts("A22  Saving A.md consumed both existing sibling files");
}
""")
    run(harness("test_sync.py") + r"""
int main(void) {
    scenario(1);
    write_local("note.md.nc.tmp","user temporary");
    write_local("note.md.nc.bak","user backup");
    listing=START SELF FILE_XML("server") END;
    assert(!run() && gets_count==1);
    check_local("note.md","server");
    assert(access("note.md.nc.tmp",F_OK) && access("note.md.nc.bak",F_OK));
    puts("A22  Sync consumed both existing .nc siblings");
}
""")


def sync_scope():
    # Reuse the sync fixture's real scan and fake HTTP endpoint. All payloads are dummy text.
    run(harness("test_sync.py") + r"""
int main(void) {
    const char *names[]={"config.json","serial_history.txt","ssh_history.txt"};
    listing=START SELF END;
    for (int i=0; i<3; i++) {
        assert(!mkdir(names[i],0700) && !chdir(names[i]));
        write_local(names[i],"synthetic");
        puts_count=0;
        assert(!run() && puts_count==1 && !strcmp(sent,"synthetic"));
        assert(!chdir(".."));
    }
    puts("A23  Config and both history files reached the mock sync endpoint");
}
""")


def retries():
    run(common + r"""
#include <setjmp.h>
static jmp_buf finished;
static bool s_sd_loaded=true;
static int attempts, wakeups=1, elapsed;
static uint32_t s_sd_save_seq=1, s_sd_saved_seq=0;
#define TickType_t uint32_t
#define pdTRUE 1
#define portMAX_DELAY (-1)
#define pdMS_TO_TICKS(ms) (ms)
#define xTaskGetTickCount() elapsed
#define ESP_OK 0
#define g3k_sd_config_save() (attempts++, -1)
#define xTaskNotifyGive(task) (++wakeups)
static int ulTaskNotifyTake(int clear, int wait) {
    if (wait == portMAX_DELAY) {
        if (attempts == 5) longjmp(finished, 1);
        assert(wakeups==1);
        wakeups=0;
        return 1;
    }
    elapsed += wait;
    return 0;
}
""" + extract("core/sys_state.c", "static void sd_save_worker(void *arg)\n{", "bool g3k_state_is_sd_loaded(")
        + r"""
int main(void) {
    if (!setjmp(finished)) sd_save_worker(NULL);
    assert(attempts==5 && elapsed==1750 && wakeups==1 && s_sd_save_seq==1);
    puts("A24  One pending change caused five failed save attempts and queued another");
}
""")


def short_writes():
    # Feed the final disk-write stages a short write. Skip the network and JSON serialization.
    cal = "core/caldav.c"
    code = common + r"""
#define CALDAV_TODO_CACHE_PATH "tasks"
#define CALDAV_CAL_CACHE_PATH "calendar"
#define WEATHER_CACHE_PATH "weather"
#define cJSON_free(js) ((void)0)
#define fwrite(p,s,n,f) fwrite(p,s,2,f)
"""
    for name, macro in (("tasks", "CALDAV_TODO_CACHE_PATH"), ("calendar", "CALDAV_CAL_CACHE_PATH")):
        code += f"static void {name}(const char *js) {{\n"
        code += extract(cal, f"    FILE *fp = fopen({macro}, \"wb\");", "    cJSON_free(js);")
        code += "}\n"
    code += extract("apps/app_weather.c", "static void save_weather_cache(", "static void load_weather_cache(")
    run(code + r"""
#undef fwrite
int main(void) {
    seed("tasks", "previous");
    seed("calendar", "previous");
    seed("weather", "previous");
    tasks("replacement");
    calendar("replacement");
    save_weather_cache("replacement");
    expect("tasks","re");
    expect("calendar","re");
    expect("weather","re");
    puts("A25  Short writes replaced three good offline caches with two-byte fragments");
}
""")


def serial_log():
    run(common + r"""
#define G3K_DIR_LOGS "."
#define log_session_end()
#define hal_sdcard_ensure_default_dirs()
#define fmt_timestamp_ms(dst,n,fmt) snprintf(dst,n,"20261231_090000_123")
static FILE *s_log_fp;
static void start(void) {
""" + extract("apps/app_serial.c", "    log_session_end();\n    if (!hal_sdcard_is_mounted())", "    if (s_trans == SER_TRANS_USB)")
        + r"""
}
int main(void) {
    const char *path="./serial_20261231_090000_123.log";
    seed(path, "earlier session");
    start();
    assert(s_log_fp && !fclose(s_log_fp));
    expect(path,"");
    puts("A26  A repeated timestamp truncated the earlier serial log at open");
}
""")


def wifi_preferences():
    # Synthetic profiles. Capture persistence requests without using NVS, SD or radio.
    state = "core/sys_state.c"
    run(common + extract("core/sys_state.h", "#define G3K_MAX_SAVED_WIFI", "} g3k_wifi_state_t;")
        + r"""
} g3k_wifi_state_t;
static struct { g3k_wifi_state_t wifi; } s_state;
static bool s_inited=true, s_started=true, s_user_disconnect;
static int s_reconn_attempt, sd_requests, nvs_requests;
typedef int esp_err_t;
enum { ESP_OK, ESP_ERR_INVALID_ARG, ESP_ERR_INVALID_STATE, CONFIG_FAILURE };
typedef struct { struct { unsigned char ssid[32],password[64]; struct {int authmode;} threshold; } sta; } wifi_config_t;
#define WIFI_AUTH_WPA2_PSK 1
#define WIFI_AUTH_OPEN 0
#define g3k_state_get() (&s_state)
#define g3k_state_lock()
#define g3k_state_unlock()
#define save_wifi_nvs() (++nvs_requests, ESP_OK)
#define save_sd_if_ready() (++sd_requests)
#define cancel_reconnect()
#define esp_wifi_start() ESP_OK
#define esp_wifi_disconnect()
#define esp_wifi_set_config(...) CONFIG_FAILURE
#define esp_wifi_connect() ESP_OK
""" + extract(state, "void g3k_state_wifi_remember(", "bool g3k_state_wifi_find_saved(")
        + extract(state, "esp_err_t g3k_state_save_wifi(", "esp_err_t g3k_state_save_nextcloud(")
        + extract("hal/hal_wifi.c", "static esp_err_t wifi_connect_internal(", "static void wifi_event_handler(")
        + r"""
int main(void) {
    g3k_state_wifi_remember("original","old");
    assert(wifi_connect_internal("original","candidate",true)==CONFIG_FAILURE);
    assert(!strcmp(s_state.wifi.saved[0].password,"candidate"));
    assert(sd_requests==1 && nvs_requests==1);
    for (unsigned i=1; i<G3K_MAX_SAVED_WIFI; i++) {
        char name[16];
        snprintf(name,sizeof(name),"network%u",i);
        g3k_state_wifi_remember(name,"dummy");
    }
    assert(wifi_connect_internal("new","candidate",true)==CONFIG_FAILURE);
    for (unsigned i=0; i<G3K_MAX_SAVED_WIFI; i++)
        assert(strcmp(s_state.wifi.saved[i].ssid,"original"));
    puts("A27  Failed Wi-Fi attempts replaced a saved value and evicted a profile at capacity");
}
""")


if __name__ == "__main__":
    setup_side_effect()
    history("serial", "SER")
    history("ssh", "SSH")
    known_hosts()
    calendar()
    siblings()
    sync_scope()
    retries()
    short_writes()
    serial_log()
    wifi_preferences()
