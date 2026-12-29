"""Check CalDAV month boundaries, snapshot retention and deletion with simulated HTTP."""
from pathlib import Path
import subprocess
import tempfile

core = Path(__file__).resolve().parents[1] / "main/core"
source = (core / "caldav.c").read_text()
header = (core / "caldav.h").read_text()


def section(start, end):
    i = source.index(start)
    return source[i:source.index(end, i)]


program = r"""
#include <assert.h>
#include <ctype.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
typedef void *esp_http_client_handle_t, *SemaphoreHandle_t;
typedef struct { char url[128]; } g3k_nextcloud_state_t;
static g3k_nextcloud_state_t nc;
static struct { struct { char todo_cal_href[32],todo_cal_name[32]; } settings; } state;
#define g3k_state_get() (&state)
#define g3k_state_lock()
#define g3k_state_unlock()
#define ESP_LOGI(...)
#define ESP_LOGW(...)
#define xSemaphoreTake(...)
#define xSemaphoreGive(...)
#define xSemaphoreCreateMutex() ((void*)1)
#define esp_timer_get_time() 100
#define heap_caps_calloc(n,s,c) calloc(n,s)
#define heap_caps_realloc(p,n,c) realloc(p,n)
#define save_todo_cache()
#define save_cal_cache()
#define discover_calendars_sync(...) false
static char *report;
static char query[512];
static int status=207, deletes, deletion_status=204;
static int mock_report(const char *request,char **body,size_t *len){
    assert(strlen(request)<sizeof query);
    strcpy(query,request);
    *body=strdup(report);
    *len=strlen(*body);
    return status;
}
static int mock_delete(const char *etag){
    assert(etag && !strcmp(etag,"\"v1\""));
    deletes++;
    return deletion_status;
}
#define caldav_http_req(c,u,m,d,t,r,b,n) mock_report(r,b,n)
#define caldav_http_req_ex(c,u,m,d,t,tag,...) mock_delete(tag)
""" + header[header.index("#define G3K_CALDAV_MAX_LISTS"):header.index("/* Discover calendars")] + section(
    "#define CALDAV_HTTP_MAX_RESP", "static void url_encode_seg("
) + section("static void xml_unescape(", "static void save_todo_cache(") + section(
    "static bool decode_calendar_data(", "static void format_utc_stamp("
) + r"""
static bool delete_first(void){
    void *session=NULL;
    struct { int kind; char arg1[32]; } request={1,"id0"}, *job=&request;
    enum { JOB_DELETE_TASK=1 };
    bool ok=true;
    if(false){
""" + section("    } else if (job->kind == JOB_DELETE_TASK)", "    } else if (job->kind == JOB_SYNC_EVENTS)") + r"""
    }
    return ok;
}
static void make_report(size_t count, const char *kind){
    free(report);
    report=calloc(count+1,512);
    assert(report);
    char *p=report;
    p+=sprintf(p,"<d:multistatus>");
    for(size_t i=0;i<count;i++){
        p+=sprintf(p,"<d:response><d:href>/%zu</d:href><d:getetag>&quot;v1&quot;</d:getetag>"
                   "<c:calendar-data>BEGIN:VCALENDAR\r\nBEGIN:%s\r\nUID:id%zu\r\n"
                   "SUMMARY:Test\r\nDTSTART:20261201T120000Z\r\nEND:%s\r\n"
                   "END:VCALENDAR\r\n</c:calendar-data></d:response>",i,kind,i,kind);
    }
    strcpy(p,"</d:multistatus>");
}
static void check_month(const char *tz, int month, const char *start, const char *end,
                        const char *event, int day, int hour){
    assert(!setenv("TZ",tz,1));
    tzset();
    make_report(1,"VEVENT");
    char *stamp=strstr(report,"20261201T120000Z");
    assert(stamp && strlen(event)==16);
    memcpy(stamp,event,16);
    assert(fetch_events_sync(NULL,&nc,2026,month));
    char range[96];
    snprintf(range,sizeof range,"<c:time-range start=\"%s\" end=\"%s\"/>",start,end);
    assert(strstr(query,range));
    assert(s_event_n==1 && s_events[0].day==day && s_events[0].start_hour==hour &&
           s_events[0].start_min==30);
}
int main(void){
    assert(!setenv("TZ","UTC0",1));
    tzset();
    ensure_init();
    s_list_n=1;
    s_lists[0].supports_vevent=true;
    strcpy(s_lists[0].href,"/tasks");
    strcpy(state.settings.todo_cal_href,"/tasks");
    strcpy(s_lists[0].ctag,"first");
    make_report(129,"VTODO");
    assert(fetch_tasks_sync(NULL,&nc,true) && s_task_n==129);
    strcpy(s_lists[0].ctag,"second");
    make_report(G3K_CALDAV_HARD_MAX_TASKS+1,"VTODO");
    s_last_tasks_sync_us=50;
    assert(!fetch_tasks_sync(NULL,&nc,true));
    assert(!strcmp(s_tasks_synced_ctag,"first") && s_task_n==129 && s_last_tasks_sync_us==50);
    make_report(1,"VTODO");
    strcpy(strstr(report,"</d:multistatus>"),"<d:response></d:multistatus>");
    assert(!fetch_tasks_sync(NULL,&nc,true) && s_task_n==129);
    puts("Incomplete and over-limit reports preserved the task snapshot and revision");
    make_report(2,"VTODO");
    assert(fetch_tasks_sync(NULL,&nc,true) && s_task_n==2);
    status=500;
    s_tasks[0].etag[0]=0;
    assert(!delete_first() && !deletes && !s_tasks[0].pending);
    strcpy(s_tasks[0].etag,"W/\"v1\"");
    assert(!delete_first() && !deletes && !s_tasks[0].pending);
    strcpy(s_tasks[0].etag,"\"v1\"");
    deletion_status=412;
    assert(!delete_first() && deletes==1 && s_task_n==2 && !s_tasks[0].pending);
    deletion_status=204;
    assert(delete_first() && deletes==2 && s_task_n==1 && !strcmp(s_tasks[0].uid,"id1"));
    puts("Missing and weak validators, 412 and confirmed deletion with refresh failure passed");
    status=207;
    make_report(129,"VEVENT");
    assert(fetch_events_sync(NULL,&nc,2026,12) && s_event_n==129);
    make_report(G3K_CALDAV_MAX_EVENTS+1,"VEVENT");
    assert(!fetch_events_sync(NULL,&nc,2026,12) && s_event_n==129);
    status=500;
    assert(!fetch_events_sync(NULL,&nc,2027,1));
    assert(s_event_n==129 && s_ev_month==12 && s_ev_year==2026);
    puts("Calendar retained all 129 events after capacity and HTTP errors");
    status=207;
    check_month("CST-8",12,"20261130T160000Z","20261231T160000Z","20261130T163000Z",1,0);
    // Even if the server includes this event in November, only December should display it.
    assert(fetch_events_sync(NULL,&nc,2026,11) && s_event_n==0);
    assert(strstr(query,"end=\"20261130T160000Z\""));
    check_month("EST5",12,"20261201T050000Z","20270101T050000Z","20270101T043000Z",31,23);
    check_month("UTC0",1,"20260101T000000Z","20260201T000000Z","20260101T003000Z",1,0);
    check_month("IST-5:30",1,"20251231T183000Z","20260131T183000Z","20251231T190000Z",1,0);
    const char *eastern="EST5EDT,M3.2.0/2,M11.1.0/2";
    check_month(eastern,3,"20260301T050000Z","20260401T040000Z","20260401T033000Z",31,23);
    check_month(eastern,11,"20261101T040000Z","20261201T050000Z","20261201T043000Z",30,23);
    assert(!fetch_events_sync(NULL,&nc,2026,13) && s_event_n==1 && s_ev_month==11);
    puts("A11 Calendar queries matched local month boundaries across offsets, DST and year rollover");
    free(report); free(s_tasks); free(s_events); free(s_lists);
}
"""
with tempfile.TemporaryDirectory() as folder:
    subprocess.run(["cc", "-std=gnu11", "-Werror=implicit-function-declaration",
                    "-x", "c", "-", "-o", "check"], input=program, cwd=folder, text=True, check=True)
    subprocess.run(["./check"], cwd=folder, check=True)
