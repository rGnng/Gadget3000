/* Wrapper to compile real app_netdiag.c and populate deterministic mock console output */
#include "apps/app_netdiag.c"

void sim_netdiag_populate_mock(void)
{
    if (!s_log_mtx) s_log_mtx = xSemaphoreCreateMutex();
    if (!s_lines) {
        s_lines = calloc(LOG_MAX_LINES, sizeof(log_line_t));
        if (!s_lines) return;
    }
    log_clear();
    s_tool = TOOL_PORTSCAN;
    snprintf(s_targets[TOOL_PORTSCAN], sizeof(s_targets[TOOL_PORTSCAN]), "10.0.42.10");
    refresh_tool_sidebar();
    refresh_target_bar();

    xSemaphoreTake(s_log_mtx, portMAX_DELAY);
    log_append_locked(LC_TEXT,  "=== PORT SCAN  10.0.42.10 (lab-core.lan) ===");
    log_append_locked(LC_MUTED, "24 common TCP services (parallel=8, timeout=600ms)");
    log_append_locked(LC_DIM,   "");
    log_append_locked(LC_OK,    "  22/tcp   OPEN   ssh        OpenSSH_9.6p1 Debian");
    log_append_locked(LC_OK,    "  53/tcp   OPEN   domain     unbound 1.19.2");
    log_append_locked(LC_OK,    "  80/tcp   OPEN   http       nginx/1.26.1");
    log_append_locked(LC_OK,    " 443/tcp   OPEN   https      TLSv1.3  *.lab-core.lan");
    log_append_locked(LC_OK,    "1883/tcp   OPEN   mqtt       Mosquitto 2.0.18");
    log_append_locked(LC_OK,    "5432/tcp   OPEN   postgres   PostgreSQL 16");
    log_append_locked(LC_OK,    "6600/tcp   OPEN   mpd        OK MPD 0.23.15");
    log_append_locked(LC_OK,    "8443/tcp   OPEN   nextcloud  HTTP/1.1 200 OK");
    log_append_locked(LC_DIM,   "");
    log_append_locked(LC_TEXT,  "Summary    : 8 open, 16 closed  |  elapsed 1.42 s");
    log_append_locked(LC_MUTED, "Interface  : StudioLab-5G  Ch 44  -52 dBm  10.0.42.118");
    log_append_locked(LC_OK,    "Gateway    : 10.0.42.1  OK  |  1.8 ms  ttl=64");
    s_log_gen++;
    xSemaphoreGive(s_log_mtx);

    set_status("DONE", LC_OK);
    s_running = false;
    if (s_log_vp) lv_obj_invalidate(s_log_vp);
    update_hints();
}
