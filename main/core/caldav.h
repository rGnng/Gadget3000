#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define G3K_CALDAV_MAX_LISTS       16
#define G3K_CALDAV_MAX_TASKS       128   /* Initial capacity; grows dynamically up to HARD_MAX */
#define G3K_CALDAV_HARD_MAX_TASKS  4096
#define G3K_CALDAV_MAX_EVENTS      512

typedef struct {
    char href[160];
    char name[48];
    char ctag[96];
    bool supports_vtodo;
    bool supports_vevent;
} g3k_caldav_list_t;

typedef struct {
    char    href[224];
    char    uid[96];
    char    recurrence_id[96]; /* Raw RECURRENCE-ID suffix (empty = master VTODO) */
    char    etag[96];          /* Server ETag for If-Match concurrency control */
    char    summary[128];
    char    description[256];
    char    due[20];       /* "YYYY-MM-DD" or "YYYY-MM-DD HH:MM" or "" */
    uint8_t priority;      /* 0=none, 1..4=high, 5=med, 6..9=low */
    bool    completed;
    bool    pending;       /* Transient: true while toggle/delete is submitting to server */
} g3k_caldav_task_t;

typedef struct {
    char     uid[96];
    char     summary[128];
    char     location[96];
    char     cal_name[40];
    uint16_t year;
    uint8_t  month;        /* 1..12 */
    uint8_t  day;          /* 1..31 */
    uint8_t  start_hour;
    uint8_t  start_min;
    uint8_t  end_hour;
    uint8_t  end_min;
    bool     all_day;
} g3k_caldav_event_t;

/* Discover calendars & task lists from Nextcloud CalDAV (async).
 * Auto-selects the saved VTODO list, or the 1st VTODO list if none saved. */
esp_err_t g3k_caldav_sync_tasks_async(void);
esp_err_t g3k_caldav_sync_tasks_if_stale_async(void);
esp_err_t g3k_caldav_toggle_task_async(const char *uid);
esp_err_t g3k_caldav_create_task_async(const char *summary, const char *due_ymd);
esp_err_t g3k_caldav_delete_task_async(const char *uid);

/* Fetch VEVENTs for a given year/month from all Nextcloud VEVENT calendars (async). */
esp_err_t g3k_caldav_sync_events_async(int year, int month);
esp_err_t g3k_caldav_sync_events_if_stale_async(int year, int month);

/* Select which VTODO task list to display (persisted in SD config.json) */
esp_err_t g3k_caldav_select_task_list(size_t vtodo_idx);

/* Thread-safe snapshots for UI */
void   g3k_caldav_load_cache(void);
bool   g3k_caldav_is_busy(void);
bool   g3k_caldav_is_syncing(void);
void   g3k_caldav_get_status(char *out, size_t out_sz);
uint32_t g3k_caldav_generation(void);

typedef struct {
    char   account[160];
    char   list_href[160];
    char   list_name[48];
    bool   matches_requested;
    size_t count;
} g3k_caldav_task_snap_info_t;

size_t g3k_caldav_get_vtodo_lists(g3k_caldav_list_t *out, size_t max_cnt);
size_t g3k_caldav_get_task_count(void);
size_t g3k_caldav_get_tasks(g3k_caldav_task_t *out, size_t max_cnt);
size_t g3k_caldav_get_tasks_snapshot(g3k_caldav_task_t *out, size_t max_cnt,
                                     g3k_caldav_task_snap_info_t *info);
bool   g3k_caldav_is_task_pending(const char *uid);
size_t g3k_caldav_get_events(g3k_caldav_event_t *out, size_t max_cnt, int *out_year, int *out_month);

#ifdef __cplusplus
}
#endif
