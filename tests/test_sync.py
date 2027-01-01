"""Run with python3 tests/test_sync.py. Only HTTP, UI and platform APIs are mocked."""
from pathlib import Path
import subprocess
import tempfile

source = (Path(__file__).resolve().parents[1] / "main/core/nextcloud.c").read_text()


def section(start, end):
    i = source.index(start)
    return source[i:source.index(end, i)]


program = r"""
#include <assert.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <utime.h>

typedef int esp_err_t, esp_http_client_method_t, g3k_nextcloud_state_t;
typedef void *esp_http_client_handle_t;
enum { ESP_OK, ESP_FAIL, ESP_ERR_NO_MEM, ESP_ERR_INVALID_ARG, ESP_ERR_NOT_FOUND, ESP_ERR_INVALID_STATE };
enum { HTTP_METHOD_GET, HTTP_METHOD_PROPFIND, HTTP_METHOD_DELETE, HTTP_METHOD_PUT, HTTP_METHOD_MKCOL };
#define ESP_LOGI(...)
#define ESP_LOGW(...)
#define ESP_LOGE(...)
#define G3K_DIR_ROOT "."
static bool fail_index;
#define heap_caps_malloc(n,c) (fail_index ? NULL : malloc(n))
#define heap_caps_calloc(n,s,c) calloc(n,s)
#define heap_caps_realloc(p,n,c) realloc(p,n)
#define hal_sdcard_is_mounted() true
#define hal_sdcard_io_begin() true
#define hal_sdcard_io_end()
#define hal_sdcard_op_lock(ms) true
#define hal_sdcard_op_unlock()
#define hal_power_idle_ms() 10000U
#define HAL_PWR_SLEEP 2
#define hal_power_get_state() 0
#define g3k_screenshot_is_busy() false
#define vTaskDelay(t)
#define pdMS_TO_TICKS(ms) (ms)
#define bsp_display_lock(t) true
#define bsp_display_unlock()
#define ui_shell_toast(...)
#define build_dav_url(out,n,nc,rel,dir) snprintf(out,n,"/dav/%s",rel)
#define esp_http_client_close(c)
#define esp_http_client_set_url(c,u) snprintf(mock_url,sizeof mock_url,"%s",u)
#define esp_http_client_set_method(c,m) (mock_method=m)
#define esp_http_client_fetch_headers(c) ((int)strlen(body))
#define esp_http_client_get_status_code(c) response
#define esp_http_client_is_complete_data_received(c) (!partial && !*body)
#define esp_http_client_delete_header(c,k) set_header(k,"")
#define esp_http_client_set_header(c,k,v) set_header(k,v)
""" + section("#define NC_URL_MAX", "static volatile bool    s_busy") + r"""
static const char *body, *listing;
static char mock_url[1024], match[96], none[96], editor[512], sent[128];
static int mock_method, response, puts_count, gets_count, deletes;
static bool partial, io_error, fail_list, fail_get, fail_put, collision, out_of_memory;
static nc_http_ctx_t headers;

static int set_header(const char *key, const char *value) {
    if (!strcmp(key,"If-Match")) strcpy(match,value);
    if (!strcmp(key,"If-None-Match")) strcpy(none,value);
    return ESP_OK;
}
static int esp_http_client_open(void *c, int bytes) {
    body = "";
    if (mock_method == HTTP_METHOD_PROPFIND) {
        assert(!match[0] && !none[0]);
        body = listing;
        response = fail_list ? 503 : 207;
    } else if (mock_method == HTTP_METHOD_GET) {
        assert(!none[0]);
        gets_count++;
        body = "server";
        response = fail_get ? 500 : 200;
        strcpy(headers.last_etag,"\"server\"");
    } else if (mock_method == HTTP_METHOD_DELETE) {
        assert(!strcmp(match,"\"v1\"") && !none[0]);
        deletes++;
        response = collision ? 412 : 204;
    } else if (mock_method == HTTP_METHOD_PUT) {
        puts_count++;
        if (!strcmp(mock_url,"/dav/note.md")) {
            assert(!strcmp(match,"\"v1\"") && !none[0]);
            response = collision ? 412 : 204;
        } else {
            assert(!match[0] && !strcmp(none,"*"));
            response = fail_put ? 503 : 201;
        }
        strcpy(headers.last_etag,"\"uploaded\"");
    } else assert(false);
    return ESP_OK;
}
static int esp_http_client_read(void *c, char *dst, int cap) {
    int n = strlen(body);
    if (n > cap) n = cap;
    if (n > 43) n = 43;  /* Split XML tags across reads. */
    memcpy(dst,body,n);
    body += n;
    return n;
}
static int esp_http_client_write(void *c, const void *src, int n) {
    if (mock_method == HTTP_METHOD_PUT) {
        assert(n < sizeof sent);
        memcpy(sent,src,n);
        sent[n] = 0;
    }
    return n;
}
static bool app_markdown_has_path(const char *p) { return !strcmp(editor,p); }
static void app_markdown_retarget(const char *a, const char *b) {
    if (app_markdown_has_path(a)) strcpy(editor,b);
}
static int mock_stat(const char *path, struct stat *st) {
    if (io_error && strstr(path,"note.md")) { errno=EIO; return -1; }
    return stat(path,st);
}
static void *try_grow(void *p,size_t n) {
    if (out_of_memory && n == 32*sizeof(nc_remote_entry_t)) return NULL;
    return realloc(p,n);
}
#define stat(a,b) mock_stat(a,b)
#define realloc try_grow
""" + section("static void *nc_alloc(", "static bool is_unreserved_pchar") + section(
    "static int hex_val(", "/* RFC 3986 percent-encoding"
) + section("static esp_err_t nc_http_simple(", "/* Lightweight PROPFIND") + section(
    "static bool should_skip_name(", "static void nc_set_status("
) + r"""
#undef stat
#undef realloc
#define START "<d:multistatus xmlns:d=\"DAV:\">"
#define END "</d:multistatus>"
#define OK "<d:status>HTTP/1.1 200 OK</d:status>"
#define SELF "<d:response><d:href>/dav/</d:href><d:propstat><d:prop><d:resourcetype>" \
             "<d:collection/></d:resourcetype></d:prop>" OK "</d:propstat></d:response>"
#define FILE_XML(tag) "<d:response><d:href>/dav/note.md</d:href><d:propstat><d:prop>" \
             "<d:resourcetype/><d:getetag>&quot;" tag "&quot;</d:getetag>" \
             "<d:getcontentlength>6</d:getcontentlength></d:prop>" OK "</d:propstat></d:response>"
#define BASE START SELF FILE_XML("v1") END
static const char *root_url = "/dav/";
static void write_local(const char *p,const char *data) {
    FILE *f = fopen(p,"wb");
    assert(f && fputs(data,f)>=0 && !fclose(f));
}
static void check_local(const char *p,const char *data) {
    char buf[128]={0};
    FILE *f=fopen(p,"rb");
    assert(f && fread(buf,1,sizeof buf,f)==strlen(data) && !fclose(f) && !strcmp(buf,data));
}
static int run(void) {
    g3k_nextcloud_state_t nc=0;
    nc_sync_ctx_t ctx={.root_dec_path="/dav/", .cli=&nc, .hctx=&headers};
    ctx.dirs=calloc(NC_DIR_CACHE_MAX,256);
    bool need_remote_walk=true,need_local_walk=true,force=true;
    bool dest_matched=cache_load(&ctx,root_url);
""" + section("        int downloaded = 0, uploaded", "        /* Pass C:") + section(
    "        if (!ctx.local_io_err &&\n            (ctx.conflicts", "        char msg[64];"
) + r"""
    return failed;
}
static void scenario(int id) {
    char dir[20];
    snprintf(dir,sizeof dir,"test%d",id);
    assert(!mkdir(dir,0700) && !chdir(dir));
    listing=BASE;
    gets_count=puts_count=deletes=0;
    fail_list=fail_get=fail_put=io_error=partial=collision=out_of_memory=false;
    editor[0]=0;
    write_local("note.md","local");
    struct stat st;
    assert(!stat("note.md",&st));
    nc_sync_ctx_t prior={0};
    cache_update(&prior,"note.md",st.st_size,st.st_mtime,"\"v1\"",false,false);
    cache_save(&prior,root_url);
    cache_free(&prior);
}
static void check_conflict(void) {
    assert(!strncmp(editor,"./note_conflict_",16) && strstr(editor,".md"));
    assert(!strpbrk(editor,"()") && !strstr(editor,"G3K"));
    check_local(editor,"edited");
    check_local("note.md","server");
    assert(!strcmp(sent,"edited"));
}
static void check_index(void) {
    nc_sync_ctx_t ctx={0};
    char path[48];
    fail_index=true;
    cache_update(&ctx,"test/0",0,0,"",false,false);
    assert(!ctx.path_index && cache_find(&ctx,"test/0")==ctx.items);
    fail_index=false;
    for(int i=1;i<4096;i++){
        snprintf(path,sizeof path,"test/%d",i);
        cache_update(&ctx,path,i,0,"",false,false);
    }
    assert(ctx.path_index && ctx.count==4096 && !cache_find(&ctx,"Test/0"));
    assert(!cache_find(&ctx,"missing"));
    bool collision=false;
    for(int i=0;i<4096;i++){
        snprintf(path,sizeof path,"test/%d",i);
        size_t slot=cache_slot(&ctx,path);
        uint32_t hash=2166136261u;
        for(const unsigned char *p=(const unsigned char*)path;*p;p++) hash=(hash^*p)*16777619u;
        assert(cache_find(&ctx,path)==&ctx.items[i]);
        if(slot!=hash%(2*ctx.cap)) collision=true;
        ctx.items[i].seen=i%2;
    }
    assert(collision && cache_prune_unseen(&ctx)==2048);
    for(int i=0;i<4096;i++){
        snprintf(path,sizeof path,"test/%d",i);
        nc_cache_entry_t *e=cache_find(&ctx,path);
        if(i%2) assert(e==&ctx.items[i/2] && e->size==i);
        else assert(!e);
    }
    cache_update(&ctx,"test/3",42,1,"",true,true);
    assert(ctx.count==2048 && cache_find(&ctx,"test/3")->size==42);
    cache_free(&ctx);
    puts("Sync index growth, compaction, updates and allocation fallback passed");
}
int main(void) {
    check_index();
    assert(!strong_etag("W/\"rev\"") && !strong_etag("old") && strong_etag("\"rev\""));
    assert(!set_write_condition(NULL,"W/\"rev\""));
    scenario(0);
    assert(!run() && !deletes && !gets_count && !puts_count);
    const char *invalid[]={
        START SELF FILE_XML("v1"),
        START "<d:response><d:href>/dav/</d:href><d:status>HTTP/1.1 507 Error</d:status></d:response>" END,
        START SELF "<d:response>" OK "</d:response>" END,
        START SELF "<d:response><d:href>/other/file</d:href>" OK "</d:response>" END,
        START FILE_XML("v1") END
    };
    for (size_t i=0;i<sizeof invalid/sizeof *invalid;i++) {
        listing=invalid[i];
        assert(run() && !deletes && !gets_count && !puts_count);
        check_local("note.md","local");
    }
    listing=BASE;
    io_error=true; assert(run() && !deletes);
    io_error=false; partial=true; assert(run() && !deletes);
    partial=false; out_of_memory=true; assert(run() && !deletes);
    check_local("note.md","local");
    puts("Invalid listings, incomplete transport, EIO and allocation failure preserved files");
    scenario(1);
    assert(!unlink("note.md"));
    fail_list=true; assert(run() && !deletes);
    fail_list=false; assert(!run() && deletes==1 && !gets_count);
    scenario(2);
    listing=START SELF END;
    assert(!run() && access("note.md",F_OK));
    scenario(3);
    assert(!unlink("note.md"));
    collision=true; assert(run() && deletes==1);
    listing=START SELF FILE_XML("v2") END;
    assert(!run() && deletes==1 && gets_count==1);
    check_local("note.md","server");
    puts("Confirmed deletes, conditional delete conflict and retry after 503 passed");
    scenario(4);
    write_local("note.md","edited");
    fail_list=true; assert(run() && !puts_count);
    fail_list=false; fail_get=true;
    listing=START SELF FILE_XML("v2") END;
    assert(run() && !puts_count);
    check_local("note.md","edited");
    fail_get=false;
    strcpy(editor,"./note.md");
    assert(!run() && puts_count==1);
    check_conflict();
    scenario(5);
    strcpy(editor,"./note.md");
    write_local("note.md","edited");
    collision=true;
    assert(!run() && gets_count==1 && puts_count==2);
    check_conflict();
    scenario(6);
    strcpy(editor,"./note.md");
    write_local("note.md","edited");
    collision=fail_put=true;
    assert(run());
    check_conflict();
    listing=START SELF FILE_XML("server") END;
    fail_put=false;
    assert(!run() && puts_count==3);
    check_conflict();
    printf("Concurrent edits and 412 preserved both files, including offline retry: %s\n",editor);
}
"""
with tempfile.TemporaryDirectory() as folder:
    subprocess.run(["cc", "-std=gnu11", "-Werror=implicit-function-declaration",
                    "-x", "c", "-", "-o", "check"], input=program, cwd=folder, text=True, check=True)
    subprocess.run(["./check"], cwd=folder, check=True)
