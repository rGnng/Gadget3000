#include "ui/ui_launcher.h"
#include "ui/ui_shell.h"
#include "apps/app_markdown.h"
#include "apps/app_serial.h"
#include "apps/app_ssh.h"
#include "apps/app_uvc.h"
#include "apps/app_files.h"
#include "apps/app_video.h"
#include "apps/app_kvm.h"
#include "apps/app_elf.h"
#include "apps/app_settings.h"
#include "core/caldav.h"
#include "core/fonts.h"
#include "core/ime.h"
#include "core/ssh_key.h"
#include "core/theme.h"
#include "core/sys_state.h"
#include "core/timer_svc.h"
#include "hal/hal_input.h"
#include "hal/hal_audio.h"
#include "hal/hal_bt.h"
#include "hal/hal_usb.h"
#include "hal/hal_sdcard.h"
#include "hal/hal_launcher.h"
#include "app_config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <dirent.h>
#include <sys/stat.h>
#include "bsp/esp-bsp.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"
#include "esp_heap_caps.h"
#include "esp_system.h"

typedef struct {
    g3k_app_id_t id;
    const char  *title;
    const char  *hdr;
} launcher_item_t;

static const launcher_item_t s_all_items[] = {
    { G3K_APP_MARKDOWN, "Markdown & Tables", "MARKDOWN & TABLES" },
    { G3K_APP_SERIAL,   "Serial Console",    "SERIAL CONSOLE" },
    { G3K_APP_SSH,      "Secure Shell",      "SECURE SHELL" },
    { G3K_APP_TELNET,   "Telnet",            "TELNET" },
    { G3K_APP_FILES,    "File Manager",      "FILE MANAGER" },
    { G3K_APP_VIDEO,    "Media Streaming",   "MEDIA STREAMING" },
    { G3K_APP_KVM,      "KVM",               "KVM" },
    { G3K_APP_TODO,     "ToDo",              "TODO" },
    { G3K_APP_UTILITY,  "Utility",           "UTILITY" },
    { G3K_APP_ELF_APPS, "ELF Apps",          "ELF APPS" },
};

#define LAUNCHER_MAX   (sizeof(s_all_items) / sizeof(s_all_items[0]))
#define MAX_SUB_ITEMS  24

/* Dynamic visible menu projection (shortcuts 1..9, 0 bind to visible slot position,
 * never hardcoded to specific apps, so future reordering or show/hide works automatically). */
static const char      k_slot_keys[] = "1234567890";
static launcher_item_t s_vis_items[LAUNCHER_MAX];
static size_t          s_vis_count   = 0;

static char launcher_slot_key(size_t vis_idx)
{
    return (vis_idx < sizeof(k_slot_keys) - 1) ? k_slot_keys[vis_idx] : '\0';
}

static int launcher_key_to_slot(uint32_t lv_key)
{
    if (lv_key < 0x20 || lv_key > 0x7E) return -1;
    size_t lim = s_vis_count < (sizeof(k_slot_keys) - 1) ? s_vis_count : (sizeof(k_slot_keys) - 1);
    for (size_t i = 0; i < lim; i++) {
        if ((uint32_t)(unsigned char)k_slot_keys[i] == lv_key) return (int)i;
    }
    return -1;
}

static void build_visible_items(void)
{
    s_vis_count = 0;
    for (size_t i = 0; i < LAUNCHER_MAX; i++) {
        s_vis_items[s_vis_count++] = s_all_items[i];
    }
}

#define L_BLE_UUID_FFE1   "0000ffe1-0000-1000-8000-00805f9b34fb"
#define L_BLE_UUID_FFF6   "0000fff6-0000-1000-8000-00805f9b34fb"
#define L_BLE_UUID_NUS_RX "6e400003-b5a3-f393-e0a9-e50e24dcca9e"
#define L_BLE_UUID_NUS_TX "6e400002-b5a3-f393-e0a9-e50e24dcca9e"

static const uint32_t s_ser_bauds[]  = { 9600, 19200, 38400, 57600, 115200, 230400, 460800, 921600 };
static const char    *s_ser_eols[]   = { "CR", "CRLF", "LF", "None" };
static const char    *s_ssh_terms[]  = { "dumb", "vt100", "xterm" };
static const uint16_t s_ssh_kas[]    = { 0, 15, 30, 60, 120 };
static const uint16_t s_ssh_tos[]    = { 5, 10, 15, 30, 60 };
static const uint32_t s_kvm_bauds[]  = { 57600, 9600, 115200 };

typedef enum {
    SUB_ACT_MD_NEW_TABLE = 0,
    SUB_ACT_MD_NEW_DOC,
    SUB_ACT_MD_OPEN_DIR,
    SUB_ACT_MD_OPEN_FILE,
    SUB_ACT_SER_USB,
    SUB_ACT_SER_BLE,
    SUB_ACT_SER_LOGS,
    SUB_ACT_SER_SET_BAUD,
    SUB_ACT_SER_SET_LIVE,
    SUB_ACT_SER_SET_EOL,
    SUB_ACT_SER_SET_BLE_PROF,
    SUB_ACT_SER_SET_BLE_RX,
    SUB_ACT_SER_SET_BLE_TX,
    SUB_ACT_SSH_NEW,
    SUB_ACT_SSH_HOST,
    SUB_ACT_SSH_PUBKEY,
    SUB_ACT_SSH_SET_LIVE,
    SUB_ACT_SSH_SET_TERM,
    SUB_ACT_SSH_SET_KA,
    SUB_ACT_SSH_SET_TO,
    SUB_ACT_TEL_NEW,
    SUB_ACT_TEL_HOST,
    SUB_ACT_TEL_SET_LIVE,
    SUB_ACT_TEL_SET_TERM,
    SUB_ACT_TEL_SET_KA,
    SUB_ACT_TEL_SET_TO,
    SUB_ACT_UVC_START,
    SUB_ACT_UVC_DCIM,
    SUB_ACT_FILES_DIR,
    SUB_ACT_VID_NEW,
    SUB_ACT_VID_STREAM,
    SUB_ACT_KVM_START,
    SUB_ACT_KVM_SET_MOUSE,
    SUB_ACT_KVM_SET_BAUD,
    SUB_ACT_TODO_ITEM,
    SUB_ACT_TODO_OPEN,
    SUB_ACT_TODO_SYNC,
    SUB_ACT_UTIL_DICT,
    SUB_ACT_UTIL_CALC,
    SUB_ACT_UTIL_WEATHER,
    SUB_ACT_UTIL_CALENDAR,
    SUB_ACT_UTIL_NETDIAG,
    SUB_ACT_UTIL_TIMER,
    SUB_ACT_UTIL_ALARM,
    SUB_ACT_UTIL_WORLDCLOCK,
    SUB_ACT_ELF_LAUNCH,
    SUB_ACT_ELF_REFRESH,
} sub_act_t;

typedef enum {
    EDIT_FIELD_NONE = 0,
    EDIT_FIELD_BLE_RX,
    EDIT_FIELD_BLE_TX,
} edit_field_t;

static lv_obj_t    *s_edit_scrim = NULL;
static lv_obj_t    *s_edit_ta    = NULL;
static lv_obj_t    *s_edit_err   = NULL;
static edit_field_t s_edit_field = EDIT_FIELD_NONE;

/* SSH New/Edit Host modal state */
static lv_obj_t    *s_host_scrim    = NULL;
static lv_obj_t    *s_host_tas[6];  /* 0:Name, 1:Host, 2:Port, 3:User, 4:Pass, 5:Cmd */
static lv_obj_t    *s_host_mode_box = NULL;
static lv_obj_t    *s_host_mode_lbl = NULL;
static lv_obj_t    *s_host_err      = NULL;
static int          s_host_focus    = 0; /* 0..4: text inputs, 5: Mode (SSH/Rex) */
static uint8_t      s_host_mode     = G3K_SSH_MODE_SSH;
static int          s_host_edit_idx = -1; /* -1=New, >=0=Edit existing */

/* SSH/Telnet Delete Host confirmation modal state */
static lv_obj_t    *s_del_scrim     = NULL;
static lv_obj_t    *s_del_list      = NULL;
static int          s_del_idx       = 0; /* 0:Delete, 1:Cancel */
static int          s_del_host_idx  = -1;
static bool         s_del_is_telnet = false;

/* Telnet New/Edit Host modal state */
static lv_obj_t    *s_tel_scrim     = NULL;
static lv_obj_t    *s_tel_tas[4];   /* 0:Name, 1:Host, 2:Port, 3:Cmd */
static lv_obj_t    *s_tel_err       = NULL;
static int          s_tel_focus     = 0;
static int          s_tel_edit_idx  = -1; /* -1=New, >=0=Edit existing */

/* SSH Public Key modal state */
static lv_obj_t    *s_pub_scrim     = NULL;
static lv_obj_t    *s_pub_kbox      = NULL;

/* Media Stream New/Edit modal state */
static lv_obj_t    *s_vid_scrim     = NULL;
static lv_obj_t    *s_vid_tas[2];   /* 0:Name, 1:URL */
static lv_obj_t    *s_vid_codec_box = NULL;
static lv_obj_t    *s_vid_codec_lbl = NULL;
static lv_obj_t    *s_vid_err       = NULL;
static int          s_vid_focus     = 0; /* 0:Name, 1:URL, 2:Codec */
static uint8_t      s_vid_codec     = 0; /* 0:Auto, 1:MJPEG, 2:JPEG, 3:H.264 */
static int          s_vid_edit_idx  = -1;

/* Media Stream Delete confirmation modal state */
static lv_obj_t    *s_vdel_scrim    = NULL;
static lv_obj_t    *s_vdel_list     = NULL;
static int          s_vdel_idx      = 0; /* 0:Delete, 1:Cancel */
static int          s_vdel_st_idx   = -1;

static void fmt_short_uuid(const char *u, char *out, size_t sz)
{
    if (!u || !u[0]) { snprintf(out, sz, "FFE1"); return; }
    size_t n = strlen(u);
    if (n == 36 && strncasecmp(u, "0000", 4) == 0 &&
        strcasecmp(u + 8, "-0000-1000-8000-00805f9b34fb") == 0) {
        char s4[5] = { (char)toupper((unsigned char)u[4]), (char)toupper((unsigned char)u[5]),
                       (char)toupper((unsigned char)u[6]), (char)toupper((unsigned char)u[7]), '\0' };
        snprintf(out, sz, "0x%s", s4);
    } else if (n <= 12) {
        snprintf(out, sz, "%s", u);
    } else {
        snprintf(out, sz, "%.8s...", u);
    }
}

static int ble_prof_idx(const char *rx, const char *tx)
{
    if ((strcasecmp(rx, L_BLE_UUID_FFE1) == 0 || strcasecmp(rx, "ffe1") == 0) &&
        (strcasecmp(tx, L_BLE_UUID_FFE1) == 0 || strcasecmp(tx, "ffe1") == 0)) return 0;
    if ((strcasecmp(rx, L_BLE_UUID_FFF6) == 0 || strcasecmp(rx, "fff6") == 0) &&
        (strcasecmp(tx, L_BLE_UUID_FFF6) == 0 || strcasecmp(tx, "fff6") == 0)) return 1;
    if (strcasecmp(rx, L_BLE_UUID_NUS_RX) == 0 && strcasecmp(tx, L_BLE_UUID_NUS_TX) == 0) return 2;
    return 3;
}

typedef struct {
    const char *section;
    char        shortcut;   /* 'q','w','e','r','t' for RECENT; '1'..'9','0' for fixed actions */
    char        label[64];
    char        right[48];
    sub_act_t   act;
    int         param;
    char        path[160];
} sub_item_t;

typedef struct {
    char   name[64];
    char   full[160];
    time_t mtime;
} recent_file_t;

static int cmp_recent_desc(const void *a, const void *b)
{
    const recent_file_t *ra = (const recent_file_t *)a;
    const recent_file_t *rb = (const recent_file_t *)b;
    if (rb->mtime > ra->mtime) return 1;
    if (rb->mtime < ra->mtime) return -1;
    return strcmp(ra->name, rb->name);
}

static int        s_sel              = 0;
static bool       s_right_focused    = false;
static int        s_sub_idx          = 0;
static size_t     s_sub_count        = 0;
static sub_item_t s_sub_items[MAX_SUB_ITEMS];
/* Owned by the launcher. Only the worker's private copy is used outside the display lock. */
typedef struct {
    size_t count;
    recent_file_t files[9];
} recent_list_t;
static recent_list_t *s_recent;
static bool s_recent_loading, s_recent_dirty;
static int s_restore_recent = -1;
static uint32_t s_recent_generation;
static void recent_worker(void *arg);

static bool       s_ssh_has_hosts    = false;
static bool       s_tel_has_hosts    = false;
static bool       s_todo_has_items   = false;
static bool       s_elf_has_apps     = false;
static char       s_todo_sec_hdr[48] = "TODO";
static uint32_t   s_todo_gen         = 0;
static lv_timer_t *s_launcher_tmr    = NULL;
static int        s_last_hint_mode   = -1;

static void update_launcher_hints(void);
static void update_left_selection(void);
static void update_right_selection(void);

static lv_obj_t *s_rows[LAUNCHER_MAX];
static lv_obj_t *s_keys[LAUNCHER_MAX];
static lv_obj_t *s_titles[LAUNCHER_MAX];

static g3k_app_id_t current_app_id(void)
{
    if (s_vis_count == 0 || s_sel < 0 || (size_t)s_sel >= s_vis_count) return G3K_APP_MARKDOWN;
    return s_vis_items[s_sel].id;
}
static lv_obj_t *s_right_wrap    = NULL;
static lv_obj_t *s_right_list    = NULL;
static lv_obj_t *s_sticky_hdr    = NULL;
static lv_obj_t *s_sticky_lbl    = NULL;
static lv_obj_t *s_sub_rows[MAX_SUB_ITEMS];
static lv_obj_t *s_sub_keys[MAX_SUB_ITEMS];
static lv_obj_t *s_sub_lbls[MAX_SUB_ITEMS];
static lv_obj_t *s_sub_rights[MAX_SUB_ITEMS];

#define MAX_SEC_HDRS    12
#define RIGHT_ROW_H     64
#define RIGHT_SEC_HDR_H 32

typedef struct {
    lv_obj_t *obj;
    char      title[48];
} sec_hdr_t;

static sec_hdr_t s_sec_hdrs[MAX_SEC_HDRS];
static size_t    s_sec_hdr_cnt = 0;
static int8_t    s_sub_sec_idx[MAX_SUB_ITEMS];
static bool      s_sub_is_first[MAX_SUB_ITEMS];

static void add_sub(const char *section, char shortcut, const char *label, const char *right,
                    sub_act_t act, int param, const char *path)
{
    if (s_sub_count >= MAX_SUB_ITEMS) return;
    sub_item_t *it = &s_sub_items[s_sub_count++];
    memset(it, 0, sizeof(*it));
    it->section  = section;
    it->shortcut = shortcut;
    snprintf(it->label, sizeof(it->label), "%s", label ? label : "");
    snprintf(it->right, sizeof(it->right), "%s", right ? right : "");
    it->act   = act;
    it->param = param;
    if (path) snprintf(it->path, sizeof(it->path), "%s", path);
}

static bool s_todo_poll_rebuild = false;

static void build_sub_items(g3k_app_id_t app_id)
{
    static const char s_hist_keys[9] = { '1', '2', '3', '4', '5', '6', '7', '8', '9' };
    s_sub_count = 0;
    s_ssh_has_hosts   = false;
    s_tel_has_hosts   = false;
    s_todo_has_items  = false;

    switch (app_id) {
    case G3K_APP_MARKDOWN: {
        s_recent_dirty = false;
        if (!s_recent && !s_recent_loading && hal_sdcard_is_mounted()) {
            s_recent_loading = xTaskCreatePinnedToCoreWithCaps(recent_worker, "recent_notes", 12288,
                (void *)(uintptr_t)s_recent_generation, 2, NULL, 1,
                MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) == pdPASS;
        }
        for (size_t i = 0; s_recent && i < s_recent->count; i++) {
            const recent_file_t *file = &s_recent->files[i];
            add_sub("RECENT", s_hist_keys[i], file->name, "", SUB_ACT_MD_OPEN_FILE, 0, file->full);
        }
        /* Bottom section: FILE fixed actions -> shortcuts T / N / O */
        add_sub("FILE", 'T', "New Table",    "", SUB_ACT_MD_NEW_TABLE, 0, NULL);
        add_sub("FILE", 'N', "New Markdown", "", SUB_ACT_MD_NEW_DOC,   0, NULL);
        add_sub("FILE", 'O', "Open File",    "", SUB_ACT_MD_OPEN_DIR,  0, G3K_DIR_NOTES);
        break;
    }

    case G3K_APP_SERIAL: {
        g3k_state_lock();
        g3k_sys_settings_t st = g3k_state_get()->settings;
        g3k_state_unlock();

        char usb_r[24], baud_r[24], rx_r[24], tx_r[24], ble_r[48];
        snprintf(usb_r, sizeof(usb_r), "%lu 8N1", (unsigned long)st.serial_baud);
        snprintf(baud_r, sizeof(baud_r), "%lu", (unsigned long)st.serial_baud);
        fmt_short_uuid(st.serial_ble_rx, rx_r, sizeof(rx_r));
        fmt_short_uuid(st.serial_ble_tx, tx_r, sizeof(tx_r));
        int bp = ble_prof_idx(st.serial_ble_rx, st.serial_ble_tx);
        const char *bp_name = (bp == 0) ? "HM-10 (FFE1)" : (bp == 1) ? "BT580 (FFF6)" : (bp == 2) ? "Nordic (NUS)" : "Custom";
        if (st.serial_ble_name[0]) snprintf(ble_r, sizeof(ble_r), "%.30s", st.serial_ble_name);
        else                       snprintf(ble_r, sizeof(ble_r), "%s", bp == 2 ? "NUS" : rx_r);

        add_sub("CONNECT",    '1', "USB Serial",  usb_r,                                   SUB_ACT_SER_USB,          0, NULL);
        add_sub("CONNECT",    '2', "BLE Serial",  ble_r,                                   SUB_ACT_SER_BLE,          0, NULL);
        add_sub("CONNECT",    '3', "Open Logs",   "/Gadget3000/logs",                      SUB_ACT_SER_LOGS,         0, G3K_DIR_LOGS);
        add_sub("SETTINGS",    0,  "Send Mode",   st.serial_live ? "Live" : "Line",        SUB_ACT_SER_SET_LIVE,     0, NULL);
        add_sub("SETTINGS",    0,  "Line Ending", s_ser_eols[st.serial_eol <= 3 ? st.serial_eol : 1], SUB_ACT_SER_SET_EOL, 0, NULL);
        add_sub("USB SERIAL",  0,  "Baud Rate",   baud_r,                                  SUB_ACT_SER_SET_BAUD,     0, NULL);
        add_sub("BLE SERIAL",  0,  "BLE Profile", bp_name,                                 SUB_ACT_SER_SET_BLE_PROF, 0, NULL);
        add_sub("BLE SERIAL",  0,  "BLE RX UUID", rx_r,                                    SUB_ACT_SER_SET_BLE_RX,   0, NULL);
        add_sub("BLE SERIAL",  0,  "BLE TX UUID", tx_r,                                    SUB_ACT_SER_SET_BLE_TX,   0, NULL);
        break;
    }

    case G3K_APP_SSH: {
        g3k_state_lock();
        g3k_state_t *st = g3k_state_get();
        size_t n = st->ssh_host_count;
        if (n > G3K_MAX_SSH_HOSTS) n = G3K_MAX_SSH_HOSTS;
        for (size_t i = 0; i < n && s_sub_count < MAX_SUB_ITEMS - 6; i++) {
            char dst[56];
            const char *pfx = (st->ssh_hosts[i].mode == G3K_SSH_MODE_REX) ? "REX  " : "";
            if (st->ssh_hosts[i].user[0]) {
                snprintf(dst, sizeof(dst), "%s%.14s@%.20s:%u", pfx,
                         st->ssh_hosts[i].user, st->ssh_hosts[i].host, (unsigned)st->ssh_hosts[i].port);
            } else {
                snprintf(dst, sizeof(dst), "%s%.34s:%u", pfx,
                         st->ssh_hosts[i].host, (unsigned)st->ssh_hosts[i].port);
            }
            const char *nm = st->ssh_hosts[i].name[0] ? st->ssh_hosts[i].name : st->ssh_hosts[i].host;
            char sc = (i < 9) ? s_hist_keys[i] : 0;
            add_sub("HOSTS", sc, nm, dst, SUB_ACT_SSH_HOST, (int)i, NULL);
        }
        s_ssh_has_hosts = (n > 0);
        bool     ssh_live = st->settings.ssh_live;
        uint8_t  term_t   = st->settings.ssh_term_type < 3 ? st->settings.ssh_term_type : 0;
        uint16_t ka       = st->settings.ssh_keepalive;
        uint16_t to       = st->settings.ssh_timeout ? st->settings.ssh_timeout : 10;
        g3k_state_unlock();

        char ka_r[16], to_r[16];
        if (ka == 0) snprintf(ka_r, sizeof(ka_r), "Off");
        else         snprintf(ka_r, sizeof(ka_r), "%us", (unsigned)ka);
        snprintf(to_r, sizeof(to_r), "%us", (unsigned)to);

        add_sub("CONNECTION", 'N', "New Host",       "",                         SUB_ACT_SSH_NEW,      -1, NULL);
        add_sub("SETTINGS",    0,  "Send Mode",      ssh_live ? "Live" : "Line", SUB_ACT_SSH_SET_LIVE,  0, NULL);
        add_sub("SETTINGS",    0,  "SSH Public Key", g3k_ssh_key_type_label(),   SUB_ACT_SSH_PUBKEY,    0, NULL);
        add_sub("SETTINGS",    0,  "Terminal",       s_ssh_terms[term_t],        SUB_ACT_SSH_SET_TERM,  0, NULL);
        add_sub("SETTINGS",    0,  "Keepalive",      ka_r,                       SUB_ACT_SSH_SET_KA,    0, NULL);
        add_sub("SETTINGS",    0,  "Timeout",        to_r,                       SUB_ACT_SSH_SET_TO,    0, NULL);
        break;
    }

    case G3K_APP_TELNET: {
        g3k_state_lock();
        g3k_state_t *st = g3k_state_get();
        size_t n = st->telnet_host_count;
        if (n > G3K_MAX_TELNET_HOSTS) n = G3K_MAX_TELNET_HOSTS;
        for (size_t i = 0; i < n && s_sub_count < MAX_SUB_ITEMS - 5; i++) {
            char dst[56];
            uint16_t port = st->telnet_hosts[i].port ? st->telnet_hosts[i].port : 23;
            snprintf(dst, sizeof(dst), "%.38s:%u", st->telnet_hosts[i].host, (unsigned)port);
            const char *nm = st->telnet_hosts[i].name[0] ? st->telnet_hosts[i].name : st->telnet_hosts[i].host;
            char sc = (i < 9) ? s_hist_keys[i] : 0;
            add_sub("HOSTS", sc, nm, dst, SUB_ACT_TEL_HOST, (int)i, NULL);
        }
        s_tel_has_hosts = (n > 0);
        bool     tel_live = st->settings.telnet_live;
        uint8_t  term_t   = st->settings.telnet_term_type < 3 ? st->settings.telnet_term_type : 1;
        uint16_t ka       = st->settings.telnet_keepalive;
        uint16_t to       = st->settings.telnet_timeout ? st->settings.telnet_timeout : 10;
        g3k_state_unlock();

        char ka_r[16], to_r[16];
        if (ka == 0) snprintf(ka_r, sizeof(ka_r), "Off");
        else         snprintf(ka_r, sizeof(ka_r), "%us", (unsigned)ka);
        snprintf(to_r, sizeof(to_r), "%us", (unsigned)to);

        add_sub("CONNECTION", 'N', "New Host",  "",                         SUB_ACT_TEL_NEW,      -1, NULL);
        add_sub("SETTINGS",    0,  "Send Mode", tel_live ? "Live" : "Line", SUB_ACT_TEL_SET_LIVE,  0, NULL);
        add_sub("SETTINGS",    0,  "Terminal",  s_ssh_terms[term_t],        SUB_ACT_TEL_SET_TERM,  0, NULL);
        add_sub("SETTINGS",    0,  "Keepalive", ka_r,                       SUB_ACT_TEL_SET_KA,    0, NULL);
        add_sub("SETTINGS",    0,  "Timeout",   to_r,                       SUB_ACT_TEL_SET_TO,    0, NULL);
        break;
    }

    case G3K_APP_FILES:
        add_sub("FOLDERS", '1', "Root",   "/Gadget3000",       SUB_ACT_FILES_DIR, 0, G3K_DIR_ROOT);
        add_sub("FOLDERS", '2', "Notes",  "/Gadget3000/notes", SUB_ACT_FILES_DIR, 0, G3K_DIR_NOTES);
        add_sub("FOLDERS", '3', "Photos", "/Gadget3000/dcim",  SUB_ACT_FILES_DIR, 0, G3K_DIR_DCIM);
        add_sub("FOLDERS", '4', "Logs",   "/Gadget3000/logs",  SUB_ACT_FILES_DIR, 0, G3K_DIR_LOGS);
        add_sub("FOLDERS", '5', "SSH",    "/Gadget3000/ssh",   SUB_ACT_FILES_DIR, 0, G3K_DIR_SSH);
        break;

    case G3K_APP_VIDEO: {
        static const char *cnames[] = { "AUTO", "MJPEG", "JPEG", "H.264" };
        g3k_state_lock();
        g3k_state_t *st = g3k_state_get();
        size_t n = st->stream_count;
        if (n > G3K_MAX_STREAMS) n = G3K_MAX_STREAMS;
        for (size_t i = 0; i < n && s_sub_count < MAX_SUB_ITEMS - 4; i++) {
            const char *nm = st->streams[i].name[0] ? st->streams[i].name : "Stream";
            const char *cn = cnames[st->streams[i].codec < 4 ? st->streams[i].codec : 0];
            char sc = (i < 9) ? s_hist_keys[i] : 0;
            add_sub("CONNECTIONS", sc, nm, cn, SUB_ACT_VID_STREAM, (int)i, NULL);
        }
        g3k_state_unlock();

        char uvc_r[24] = "No USB";
        hal_usb_uvc_mode_t modes[HAL_USB_UVC_MAX_MODES];
        size_t mn = hal_usb_uvc_get_modes(modes, HAL_USB_UVC_MAX_MODES);
        if (mn > 0) {
            size_t best = 0;
            for (size_t i = 0; i < mn; i++) {
                if (modes[i].width <= G3K_SCREEN_W && modes[i].height <= G3K_SCREEN_H) best = i;
            }
            snprintf(uvc_r, sizeof(uvc_r), "%ux%u", (unsigned)modes[best].width, (unsigned)modes[best].height);
        }
        add_sub("CONNECTIONS", 'U', "USB Video Class",    uvc_r,              SUB_ACT_UVC_START, 0, NULL);
        add_sub("MEDIA",       'N', "New Network Stream", "",                 SUB_ACT_VID_NEW,  -1, NULL);
        add_sub("MEDIA",       'O', "Open Captures",      "/Gadget3000/dcim", SUB_ACT_UVC_DCIM,  0, G3K_DIR_DCIM);
        break;
    }

    case G3K_APP_KVM: {
        char st_r[32] = "No USB";
        bool has_uvc = hal_usb_uvc_is_present();
        bool has_ser = hal_usb_serial_is_present();
        if (has_uvc && has_ser)      snprintf(st_r, sizeof(st_r), "UVC + HID");
        else if (has_uvc)            snprintf(st_r, sizeof(st_r), "UVC only");
        else if (has_ser)            snprintf(st_r, sizeof(st_r), "HID only");
        else                         snprintf(st_r, sizeof(st_r), "No USB");

        char baud_r[16];
        snprintf(baud_r, sizeof(baud_r), "%lu", (unsigned long)app_kvm_get_baud());

        add_sub("CONNECT",  '1', "Open KVM",      st_r,                                          SUB_ACT_KVM_START,     0, NULL);
        add_sub("CONNECT",  '2', "Open Captures", "/Gadget3000/dcim",                            SUB_ACT_UVC_DCIM,      0, G3K_DIR_DCIM);
        add_sub("SETTINGS",  0,  "Mouse Mode",    app_kvm_get_mouse_abs() ? "Absolute" : "Relative", SUB_ACT_KVM_SET_MOUSE, 0, NULL);
        add_sub("SETTINGS",  0,  "Baud Rate",     baud_r,                                        SUB_ACT_KVM_SET_BAUD,  0, NULL);
        break;
    }

    case G3K_APP_TODO: {
        g3k_caldav_load_cache();
        if (!s_todo_poll_rebuild) {
            g3k_caldav_sync_tasks_if_stale_async();
        }

        char cal_name[48] = {0};
        g3k_state_lock();
        snprintf(cal_name, sizeof(cal_name), "%s", g3k_state_get()->settings.todo_cal_name);
        g3k_state_unlock();

        if (cal_name[0]) {
            size_t j = 0;
            for (; cal_name[j] && j + 1 < sizeof(s_todo_sec_hdr); j++) {
                s_todo_sec_hdr[j] = (char)toupper((unsigned char)cal_name[j]);
            }
            s_todo_sec_hdr[j] = '\0';
        } else {
            snprintf(s_todo_sec_hdr, sizeof(s_todo_sec_hdr), "TODO");
        }

        size_t tcap = g3k_caldav_get_task_count();
        g3k_caldav_task_t *tasks = NULL;
        if (tcap > 0) {
            tasks = heap_caps_calloc(tcap, sizeof(g3k_caldav_task_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (!tasks) tasks = calloc(tcap, sizeof(g3k_caldav_task_t));
        }
        size_t shown = 0;
        if (tasks) {
            size_t tcnt = g3k_caldav_get_tasks(tasks, tcap);
            for (size_t i = 0; i < tcnt && shown < 16 && s_sub_count < MAX_SUB_ITEMS - 2; i++) {
                if (tasks[i].completed) continue;
                char sc = (shown < 9) ? s_hist_keys[shown] : 0;
                add_sub(s_todo_sec_hdr, sc,
                        tasks[i].summary[0] ? tasks[i].summary : "(Untitled)",
                        tasks[i].pending ? "..." : tasks[i].due,
                        SUB_ACT_TODO_ITEM, tasks[i].pending ? 1 : 0, tasks[i].uid);
                shown++;
            }
            free(tasks);
        }
        s_todo_has_items = (shown > 0);
        s_todo_gen = g3k_caldav_generation();

        add_sub("ACTIONS", 'O', "Open ToDo", "", SUB_ACT_TODO_OPEN, 0, NULL);
        add_sub("ACTIONS", 'R', "Sync",      "", SUB_ACT_TODO_SYNC, 0, NULL);
        break;
    }

    case G3K_APP_UTILITY: {
        char tmeta[28] = "";
        char ameta[20] = "";
        g3k_timer_state_t tst = G3K_TMR_READY;
        g3k_timer_svc_format_badge(tmeta, sizeof(tmeta), &tst);
        g3k_next_alarm_t na;
        if (g3k_timer_svc_get_next_alarm(&na)) {
            snprintf(ameta, sizeof(ameta), "%02u:%02u", (unsigned)na.hour, (unsigned)na.minute);
        }
        add_sub(NULL, '1', "Dictionary",  "",    SUB_ACT_UTIL_DICT,       0, NULL);
        add_sub(NULL, '2', "Calculator",  "",    SUB_ACT_UTIL_CALC,       0, NULL);
        add_sub(NULL, '3', "Weather",     "",    SUB_ACT_UTIL_WEATHER,    0, NULL);
        add_sub(NULL, '4', "Calendar",    "",    SUB_ACT_UTIL_CALENDAR,   0, NULL);
        add_sub(NULL, '5', "NetDiag",     "",    SUB_ACT_UTIL_NETDIAG,    0, NULL);
        add_sub(NULL, '6', "Timer",       tmeta, SUB_ACT_UTIL_TIMER,      0, NULL);
        add_sub(NULL, '7', "Alarm Clock", ameta, SUB_ACT_UTIL_ALARM,      0, NULL);
        add_sub(NULL, '8', "World Clock", "",    SUB_ACT_UTIL_WORLDCLOCK, 0, NULL);
        break;
    }

    case G3K_APP_ELF_APPS: {
        int found = 0;
        if (hal_sdcard_is_mounted()) {
            DIR *d = opendir(G3K_DIR_APPS);
            if (d) {
                struct dirent *ent;
                while ((ent = readdir(d)) != NULL && found < 16 && s_sub_count < MAX_SUB_ITEMS - 2) {
                    const char *nm = ent->d_name;
                    size_t nlen = strlen(nm);
                    if (nlen < 5 || strcasecmp(nm + nlen - 4, ".elf") != 0) continue;
                    char fpath[320];
                    snprintf(fpath, sizeof(fpath), "%s/%.120s", G3K_DIR_APPS, nm);
                    struct stat st = {0};
                    if (stat(fpath, &st) != 0 || !S_ISREG(st.st_mode)) continue;

                    char disp[64];
                    char ver[24] = {0};
                    size_t stem = nlen - 4;
                    if (stem >= sizeof(disp)) stem = sizeof(disp) - 1;
                    memcpy(disp, nm, stem);
                    disp[stem] = '\0';

                    /* Read official name & version embedded in ELF .g3k_meta header section */
                    g3k_elf_meta_t emeta;
                    if (app_elf_read_meta(fpath, &emeta)) {
                        snprintf(disp, sizeof(disp), "%.63s", emeta.name);
                        if (emeta.version[0]) snprintf(ver, sizeof(ver), "%.23s", emeta.version);
                    }

                    char sz_str[44];
                    unsigned long kb = (unsigned long)((st.st_size + 1023) / 1024);
                    if (ver[0]) snprintf(sz_str, sizeof(sz_str), "v%s  %lu KB", ver, kb);
                    else        snprintf(sz_str, sizeof(sz_str), "%lu KB", kb);
                    char sc = (found < 9) ? s_hist_keys[found] : 0;
                    add_sub("INSTALLED", sc, disp, sz_str, SUB_ACT_ELF_LAUNCH, 0, fpath);
                    found++;
                }
                closedir(d);
            }
        }
        s_elf_has_apps = (found > 0);
        add_sub("ACTIONS", 'R', "Refresh", "", SUB_ACT_ELF_REFRESH, 0, NULL);
        break;
    }

    default:
        break;
    }

    if (s_sub_idx >= (int)s_sub_count) s_sub_idx = 0;
}

static void render_right_pane(void);

static void close_edit_modal(void)
{
    if (s_edit_scrim) {
        ui_shell_clear_custom_input(s_edit_scrim);
        lv_obj_delete(s_edit_scrim);
        s_edit_scrim = NULL;
        s_edit_ta    = NULL;
        s_edit_err   = NULL;
    }
    s_edit_field = EDIT_FIELD_NONE;
}

static lv_obj_t *create_modal_err_slot(lv_obj_t *parent)
{
    const g3k_fonts_t *f = g3k_fonts_get();
    lv_obj_t *err = lv_label_create(parent);
    lv_obj_remove_flag(err, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_grow(err, 1);
    lv_obj_set_height(err, LV_SIZE_CONTENT);
    lv_label_set_long_mode(err, LV_LABEL_LONG_CLIP);
    lv_label_set_text(err, "");
    lv_obj_set_style_text_font(err, f->mono_sm, 0);
    lv_obj_set_style_text_color(err, G3K_COL_DANGER, 0);
    return err;
}

static void confirm_edit_modal(void)
{
    if (!s_edit_ta) { close_edit_modal(); return; }
    char val[64] = {0};
    snprintf(val, sizeof(val), "%s", lv_textarea_get_text(s_edit_ta));
    /* Trim whitespace */
    char *p = val;
    while (*p && isspace((unsigned char)*p)) p++;
    if (p != val) memmove(val, p, strlen(p) + 1);
    size_t len = strlen(val);
    while (len > 0 && isspace((unsigned char)val[len - 1])) val[--len] = '\0';

    edit_field_t f = s_edit_field;
    if (!val[0]) { close_edit_modal(); return; }

    if (f == EDIT_FIELD_BLE_RX || f == EDIT_FIELD_BLE_TX) {
        char rx_u[40], tx_u[40];
        g3k_state_lock();
        snprintf(rx_u, sizeof(rx_u), "%s", g3k_state_get()->settings.serial_ble_rx);
        snprintf(tx_u, sizeof(tx_u), "%s", g3k_state_get()->settings.serial_ble_tx);
        g3k_state_unlock();
        if (f == EDIT_FIELD_BLE_RX) snprintf(rx_u, sizeof(rx_u), "%.39s", val);
        else                        snprintf(tx_u, sizeof(tx_u), "%.39s", val);

        if (hal_bt_serial_set_uuids(rx_u, tx_u) != ESP_OK) {
            hal_audio_play(HAL_SFX_ERROR);
            if (s_edit_err) lv_label_set_text(s_edit_err, "Invalid UUID");
            return;
        }
        close_edit_modal();
        g3k_state_lock();
        snprintf(g3k_state_get()->settings.serial_ble_rx, sizeof(g3k_state_get()->settings.serial_ble_rx), "%s", rx_u);
        snprintf(g3k_state_get()->settings.serial_ble_tx, sizeof(g3k_state_get()->settings.serial_ble_tx), "%s", tx_u);
        g3k_state_unlock();
        g3k_state_save_settings();
        hal_audio_play(HAL_SFX_CONFIRM);
    } else {
        close_edit_modal();
    }

    build_sub_items(current_app_id());
    render_right_pane();
}

static bool edit_modal_key_cb(uint32_t lv_key, uint8_t mod, uint8_t hid, void *ctx)
{
    (void)hid; (void)ctx;
    if (!s_edit_ta) return true;
    bool ctrl = (mod & (HAL_MOD_LCTRL | HAL_MOD_RCTRL)) != 0;
    bool alt  = (mod & (HAL_MOD_LALT  | HAL_MOD_RALT))  != 0;
    bool gui  = (mod & (HAL_MOD_LGUI  | HAL_MOD_RGUI))  != 0;

    if (lv_key == LV_KEY_ESC) { hal_audio_play(HAL_SFX_BACK); close_edit_modal(); return true; }
    if (lv_key == LV_KEY_ENTER) { confirm_edit_modal(); return true; }
    if (lv_key == LV_KEY_BACKSPACE) { if (s_edit_err) lv_label_set_text(s_edit_err, ""); lv_textarea_delete_char(s_edit_ta); return true; }
    if (lv_key == LV_KEY_DEL)       { if (s_edit_err) lv_label_set_text(s_edit_err, ""); lv_textarea_delete_char_forward(s_edit_ta); return true; }
    if (lv_key == LV_KEY_LEFT)      { lv_textarea_cursor_left(s_edit_ta); return true; }
    if (lv_key == LV_KEY_RIGHT)     { lv_textarea_cursor_right(s_edit_ta); return true; }
    if (lv_key == LV_KEY_HOME)      { lv_textarea_set_cursor_pos(s_edit_ta, 0); return true; }
    if (lv_key == LV_KEY_END)       { lv_textarea_set_cursor_pos(s_edit_ta, LV_TEXTAREA_CURSOR_LAST); return true; }
    if (!ctrl && !alt && !gui && lv_key >= 0x20 && lv_key < 0x7F) {
        if (s_edit_err) lv_label_set_text(s_edit_err, "");
        lv_textarea_add_char(s_edit_ta, lv_key);
        return true;
    }
    return true;
}

static void edit_modal_commit_cb(const char *utf8, void *ctx)
{
    (void)ctx;
    if (s_edit_ta && utf8 && utf8[0]) {
        if (s_edit_err) lv_label_set_text(s_edit_err, "");
        lv_textarea_add_text(s_edit_ta, utf8);
    }
}

static void on_edit_scrim_click(lv_event_t *e)
{
    if (lv_event_get_target(e) == s_edit_scrim) {
        hal_audio_play(HAL_SFX_BACK);
        close_edit_modal();
    }
}

static void on_edit_cancel_btn(lv_event_t *e) { (void)e; hal_audio_play(HAL_SFX_BACK); close_edit_modal(); }
static void on_edit_ok_btn(lv_event_t *e)     { (void)e; confirm_edit_modal(); }

static void open_edit_modal(edit_field_t field)
{
    close_edit_modal();
    ui_shell_blur_input();
    hal_audio_play(HAL_SFX_MENU);
    s_edit_field = field;

    char init_val[64] = {0};
    const char *title = "EDIT";
    const char *ph    = "";
    g3k_state_lock();
    if (field == EDIT_FIELD_BLE_RX) {
        title = "BLE RX UUID (-r)";
        ph = "0000ffe1-0000-1000-8000-00805f9b34fb";
        snprintf(init_val, sizeof(init_val), "%s", g3k_state_get()->settings.serial_ble_rx);
    } else if (field == EDIT_FIELD_BLE_TX) {
        title = "BLE TX UUID (-w)";
        ph = "0000ffe1-0000-1000-8000-00805f9b34fb";
        snprintf(init_val, sizeof(init_val), "%s", g3k_state_get()->settings.serial_ble_tx);
    }
    g3k_state_unlock();

    s_edit_scrim = lv_obj_create(lv_layer_top());
    lv_obj_set_size(s_edit_scrim, G3K_SCREEN_W, G3K_SCREEN_H);
    lv_obj_align(s_edit_scrim, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_remove_flag(s_edit_scrim, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(s_edit_scrim, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_edit_scrim, LV_OPA_60, 0);
    lv_obj_set_style_border_width(s_edit_scrim, 0, 0);
    lv_obj_set_style_radius(s_edit_scrim, 0, 0);
    lv_obj_set_style_pad_all(s_edit_scrim, 0, 0);
    lv_obj_add_event_cb(s_edit_scrim, on_edit_scrim_click, LV_EVENT_CLICKED, NULL);

    lv_obj_t *box = lv_obj_create(s_edit_scrim);
    lv_obj_set_size(box, 760, LV_SIZE_CONTENT);
    lv_obj_center(box);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(box, G3K_COL_CTX_BG, 0);
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(box, G3K_COL_CTX_BORDER, 0);
    lv_obj_set_style_border_width(box, 1, 0);
    lv_obj_set_style_radius(box, 0, 0);
    lv_obj_set_style_pad_all(box, 0, 0);
    lv_obj_set_flex_flow(box, LV_FLEX_FLOW_COLUMN);

    g3k_ui_pane_hdr(box, title, "", NULL);

    lv_obj_t *body = g3k_ui_pane(box, G3K_COL_CTX_BG);
    lv_obj_remove_flag(body, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(body, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_pad_all(body, 14, 0);
    lv_obj_set_flex_flow(body, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(body, 12, 0);

    s_edit_ta = g3k_ui_input(body, ph, false);
    lv_obj_set_size(s_edit_ta, LV_PCT(100), 44);
    lv_textarea_set_max_length(s_edit_ta, 39);
    lv_textarea_set_text(s_edit_ta, init_val);
    lv_textarea_set_cursor_pos(s_edit_ta, LV_TEXTAREA_CURSOR_LAST);
    lv_obj_scroll_to_x(s_edit_ta, 0, LV_ANIM_OFF);
    lv_obj_add_state(s_edit_ta, LV_STATE_FOCUSED);
    lv_group_t *grp = hal_input_get_group();
    if (grp) lv_group_remove_obj(s_edit_ta);

    lv_obj_t *acts = lv_obj_create(body);
    lv_obj_remove_flag(acts, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(acts, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(acts, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(acts, 0, 0);
    lv_obj_set_style_pad_all(acts, 0, 0);
    lv_obj_set_flex_flow(acts, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(acts, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(acts, 8, 0);

    s_edit_err = create_modal_err_slot(acts);

    lv_obj_t *b_cancel = g3k_ui_btn_outline(acts, "Cancel", on_edit_cancel_btn, NULL);
    lv_obj_t *b_ok     = g3k_ui_btn(acts, "Save", G3K_COL_ACCENT, on_edit_ok_btn, NULL);
    if (grp) {
        lv_group_remove_obj(b_cancel);
        lv_group_remove_obj(b_ok);
    }

    ui_shell_set_custom_input(edit_modal_key_cb, edit_modal_commit_cb, s_edit_scrim);
}

/* ==================== SSH NEW HOST MODAL ==================== */
static void trim_inplace(char *s)
{
    if (!s) return;
    char *p = s;
    while (*p && isspace((unsigned char)*p)) p++;
    if (p != s) memmove(s, p, strlen(p) + 1);
    size_t len = strlen(s);
    while (len > 0 && isspace((unsigned char)s[len - 1])) s[--len] = '\0';
}

static void close_ssh_host_modal(void)
{
    if (s_host_scrim) {
        ui_shell_clear_custom_input(s_host_scrim);
        lv_obj_delete(s_host_scrim);
        s_host_scrim = NULL;
    }
    for (int i = 0; i < 6; i++) s_host_tas[i] = NULL;
    s_host_mode_box = s_host_mode_lbl = NULL;
    s_host_err      = NULL;
    s_host_focus    = 0;
    s_host_mode     = G3K_SSH_MODE_SSH;
    s_host_edit_idx = -1;
    update_launcher_hints();
}

static void update_ssh_host_mode_ui(void)
{
    if (s_host_mode_lbl) {
        lv_label_set_text(s_host_mode_lbl,
            s_host_mode == G3K_SSH_MODE_REX ? "<  Rex  >" : "<  SSH  >");
    }
}

static void focus_ssh_host_field(int idx)
{
    if (idx < 0) idx = 0;
    if (idx > 6) idx = 6;
    s_host_focus = idx;
    for (int i = 0; i < 6; i++) {
        if (!s_host_tas[i]) continue;
        if (i == idx) {
            lv_obj_add_state(s_host_tas[i], LV_STATE_FOCUSED);
            lv_textarea_set_cursor_pos(s_host_tas[i], LV_TEXTAREA_CURSOR_LAST);
        } else {
            lv_obj_remove_state(s_host_tas[i], LV_STATE_FOCUSED);
        }
    }
    if (s_host_mode_box) {
        lv_obj_set_style_border_color(s_host_mode_box,
            idx == 6 ? G3K_COL_FOCUS_BG : G3K_COL_BORDER_STRONG, 0);
    }
}

static void confirm_ssh_host_modal(void)
{
    if (!s_host_tas[1]) { close_ssh_host_modal(); return; }

    g3k_ssh_host_t h;
    memset(&h, 0, sizeof(h));
    snprintf(h.name, sizeof(h.name), "%s", lv_textarea_get_text(s_host_tas[0]));
    snprintf(h.host, sizeof(h.host), "%s", lv_textarea_get_text(s_host_tas[1]));
    const char *port_s = lv_textarea_get_text(s_host_tas[2]);
    snprintf(h.user, sizeof(h.user), "%s", lv_textarea_get_text(s_host_tas[3]));
    snprintf(h.pass, sizeof(h.pass), "%s", lv_textarea_get_text(s_host_tas[4]));
    snprintf(h.cmd,  sizeof(h.cmd),  "%s", lv_textarea_get_text(s_host_tas[5]));
    h.mode = (s_host_mode == G3K_SSH_MODE_REX) ? G3K_SSH_MODE_REX : G3K_SSH_MODE_SSH;

    trim_inplace(h.name);
    trim_inplace(h.host);
    trim_inplace(h.user);
    trim_inplace(h.cmd);

    if (!h.host[0]) {
        hal_audio_play(HAL_SFX_ERROR);
        focus_ssh_host_field(1);
        if (s_host_err) lv_label_set_text(s_host_err, "Host required");
        return;
    }
    int port = (port_s && port_s[0]) ? atoi(port_s) : 22;
    if (port < 1 || port > 65535) port = 22;
    h.port = (uint16_t)port;
    if (!h.name[0]) {
        snprintf(h.name, sizeof(h.name), "%.31s", h.host);
    }

    int target_idx = -1;
    bool is_edit = (s_host_edit_idx >= 0);
    g3k_state_lock();
    g3k_state_t *st = g3k_state_get();
    if (is_edit && (size_t)s_host_edit_idx < st->ssh_host_count) {
        target_idx = s_host_edit_idx;
        st->ssh_hosts[target_idx] = h;
    } else if (!is_edit && st->ssh_host_count < G3K_MAX_SSH_HOSTS) {
        target_idx = (int)st->ssh_host_count;
        st->ssh_hosts[st->ssh_host_count++] = h;
    }
    g3k_state_unlock();

    if (target_idx < 0) {
        hal_audio_play(HAL_SFX_ERROR);
        if (s_host_err) lv_label_set_text(s_host_err, "Host list full");
        return;
    }

    g3k_state_save_ssh();
    close_ssh_host_modal();
    hal_audio_play(HAL_SFX_CONFIRM);

    build_sub_items(current_app_id());
    if (target_idx < (int)s_sub_count) s_sub_idx = target_idx;
    render_right_pane();
}

static bool ssh_host_modal_key_cb(uint32_t lv_key, uint8_t mod, uint8_t hid, void *ctx)
{
    (void)ctx;
    bool ctrl = (mod & (HAL_MOD_LCTRL | HAL_MOD_RCTRL)) != 0;
    bool alt  = (mod & (HAL_MOD_LALT  | HAL_MOD_RALT))  != 0;
    bool gui  = (mod & (HAL_MOD_LGUI  | HAL_MOD_RGUI))  != 0;

    if (lv_key == LV_KEY_ESC) { hal_audio_play(HAL_SFX_BACK); close_ssh_host_modal(); return true; }
    if (lv_key == LV_KEY_NEXT || lv_key == LV_KEY_DOWN) {
        hal_audio_play(HAL_SFX_NAV);
        focus_ssh_host_field((s_host_focus + 1) % 7);
        return true;
    }
    if (lv_key == LV_KEY_PREV || lv_key == LV_KEY_UP) {
        hal_audio_play(HAL_SFX_NAV);
        focus_ssh_host_field((s_host_focus + 6) % 7);
        return true;
    }
    if (lv_key == LV_KEY_ENTER) { confirm_ssh_host_modal(); return true; }

    if (s_host_focus == 6) {
        if (lv_key == LV_KEY_LEFT || lv_key == LV_KEY_RIGHT ||
            lv_key == '[' || lv_key == ']' || lv_key == ' ') {
            s_host_mode = (s_host_mode == G3K_SSH_MODE_REX) ? G3K_SSH_MODE_SSH : G3K_SSH_MODE_REX;
            hal_audio_play(HAL_SFX_NAV);
            update_ssh_host_mode_ui();
            return true;
        }
        return true;
    }

    lv_obj_t *ta = (s_host_focus >= 0 && s_host_focus < 6) ? s_host_tas[s_host_focus] : NULL;
    if (!ta) return true;
    if (ctrl && (hid == 0x18 || lv_key == 0x15)) { if (s_host_err) lv_label_set_text(s_host_err, ""); lv_textarea_set_text(ta, ""); return true; } /* Ctrl+U */
    if (lv_key == LV_KEY_BACKSPACE) { if (s_host_err) lv_label_set_text(s_host_err, ""); lv_textarea_delete_char(ta); return true; }
    if (lv_key == LV_KEY_DEL)       { if (s_host_err) lv_label_set_text(s_host_err, ""); lv_textarea_delete_char_forward(ta); return true; }
    if (lv_key == LV_KEY_LEFT)      { lv_textarea_cursor_left(ta); return true; }
    if (lv_key == LV_KEY_RIGHT)     { lv_textarea_cursor_right(ta); return true; }
    if (lv_key == LV_KEY_HOME)      { lv_textarea_set_cursor_pos(ta, 0); return true; }
    if (lv_key == LV_KEY_END)       { lv_textarea_set_cursor_pos(ta, LV_TEXTAREA_CURSOR_LAST); return true; }
    if (!ctrl && !alt && !gui && lv_key >= 0x20 && lv_key < 0x7F) {
        if (s_host_focus == 2 && !isdigit((int)lv_key)) return true; /* Port digits only */
        if (s_host_err) lv_label_set_text(s_host_err, "");
        lv_textarea_add_char(ta, lv_key);
        return true;
    }
    return true;
}

static void ssh_host_modal_commit_cb(const char *utf8, void *ctx)
{
    (void)ctx;
    lv_obj_t *ta = (s_host_focus >= 0 && s_host_focus < 6) ? s_host_tas[s_host_focus] : NULL;
    if (ta && s_host_focus != 2 && utf8 && utf8[0]) {
        if (s_host_err) lv_label_set_text(s_host_err, "");
        lv_textarea_add_text(ta, utf8);
    }
}

static void on_host_field_click(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    focus_ssh_host_field(idx);
}

static void on_host_mode_click(lv_event_t *e)
{
    (void)e;
    focus_ssh_host_field(6);
    s_host_mode = (s_host_mode == G3K_SSH_MODE_REX) ? G3K_SSH_MODE_SSH : G3K_SSH_MODE_REX;
    hal_audio_play(HAL_SFX_NAV);
    update_ssh_host_mode_ui();
}

static void on_host_scrim_click(lv_event_t *e)
{
    if (lv_event_get_target(e) == s_host_scrim) {
        hal_audio_play(HAL_SFX_BACK);
        close_ssh_host_modal();
    }
}

static void on_host_cancel_btn(lv_event_t *e) { (void)e; hal_audio_play(HAL_SFX_BACK); close_ssh_host_modal(); }
static void on_host_save_btn(lv_event_t *e)   { (void)e; confirm_ssh_host_modal(); }

static void open_ssh_host_modal(int edit_idx)
{
    close_edit_modal();
    close_ssh_host_modal();
    ui_shell_blur_input();
    hal_audio_play(HAL_SFX_MENU);

    g3k_ssh_host_t init_h;
    memset(&init_h, 0, sizeof(init_h));
    init_h.port = 22;
    init_h.mode = G3K_SSH_MODE_SSH;
    s_host_edit_idx = -1;
    if (edit_idx >= 0) {
        g3k_state_lock();
        g3k_state_t *st = g3k_state_get();
        if ((size_t)edit_idx < st->ssh_host_count) {
            init_h = st->ssh_hosts[edit_idx];
            if (init_h.port == 0) init_h.port = 22;
            s_host_edit_idx = edit_idx;
        }
        g3k_state_unlock();
    }
    s_host_mode = (init_h.mode == G3K_SSH_MODE_REX) ? G3K_SSH_MODE_REX : G3K_SSH_MODE_SSH;

    const g3k_fonts_t *f = g3k_fonts_get();
    lv_group_t *grp = hal_input_get_group();

    s_host_scrim = lv_obj_create(lv_layer_top());
    lv_obj_set_size(s_host_scrim, G3K_SCREEN_W, G3K_SCREEN_H);
    lv_obj_align(s_host_scrim, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_remove_flag(s_host_scrim, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(s_host_scrim, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_host_scrim, LV_OPA_60, 0);
    lv_obj_set_style_border_width(s_host_scrim, 0, 0);
    lv_obj_set_style_radius(s_host_scrim, 0, 0);
    lv_obj_set_style_pad_all(s_host_scrim, 0, 0);
    lv_obj_add_event_cb(s_host_scrim, on_host_scrim_click, LV_EVENT_CLICKED, NULL);

    lv_obj_t *box = lv_obj_create(s_host_scrim);
    lv_obj_set_size(box, 660, LV_SIZE_CONTENT);
    lv_obj_center(box);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(box, G3K_COL_CTX_BG, 0);
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(box, G3K_COL_CTX_BORDER, 0);
    lv_obj_set_style_border_width(box, 1, 0);
    lv_obj_set_style_radius(box, 0, 0);
    lv_obj_set_style_pad_all(box, 0, 0);
    lv_obj_set_flex_flow(box, LV_FLEX_FLOW_COLUMN);

    g3k_ui_pane_hdr(box, s_host_edit_idx >= 0 ? "EDIT HOST" : "NEW HOST", "", NULL);

    lv_obj_t *body = g3k_ui_pane(box, G3K_COL_CTX_BG);
    lv_obj_remove_flag(body, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(body, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_pad_all(body, 16, 0);
    lv_obj_set_flex_flow(body, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(body, 10, 0);

    char port_init[12];
    snprintf(port_init, sizeof(port_init), "%u", (unsigned)init_h.port);
    const char *init_vals[6] = { init_h.name, init_h.host, port_init, init_h.user, init_h.pass, init_h.cmd };

    static const struct {
        const char *label;
        const char *ph;
        bool        pass;
        uint32_t    max_len;
    } fields[6] = {
        { "Name",     "My Server",            false, 31  },
        { "Host",     "192.168.1.10",         false, 63  },
        { "Port",     "22",                   false, 5   },
        { "User",     "root",                 false, 31  },
        { "Password", "Optional",             true,  63  },
        { "Command",  "Optional (e.g. btop)", false, 127 },
    };

    for (int i = 0; i < 6; i++) {
        lv_obj_t *row = lv_obj_create(body);
        lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_size(row, LV_PCT(100), LV_SIZE_CONTENT);
        lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(row, 0, 0);
        lv_obj_set_style_pad_all(row, 0, 0);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(row, 12, 0);

        lv_obj_t *lbl = lv_label_create(row);
        lv_label_set_text(lbl, fields[i].label);
        lv_obj_set_width(lbl, 112);
        lv_obj_set_style_text_font(lbl, f->ui_sm, 0);
        lv_obj_set_style_text_color(lbl, G3K_COL_TEXT_MUTED, 0);

        lv_obj_t *ta = g3k_ui_input(row, fields[i].ph, fields[i].pass);
        lv_obj_set_height(ta, 42);
        if (i == 2) lv_obj_set_width(ta, 140);
        else        lv_obj_set_flex_grow(ta, 1);
        lv_textarea_set_max_length(ta, fields[i].max_len);
        lv_textarea_set_text(ta, init_vals[i]);
        lv_obj_add_event_cb(ta, on_host_field_click, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        if (grp) lv_group_remove_obj(ta);
        s_host_tas[i] = ta;
    }

    /* Mode selector row: SSH (default) / Rex */
    lv_obj_t *mrow = lv_obj_create(body);
    lv_obj_remove_flag(mrow, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(mrow, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(mrow, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(mrow, 0, 0);
    lv_obj_set_style_pad_all(mrow, 0, 0);
    lv_obj_set_flex_flow(mrow, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(mrow, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(mrow, 12, 0);

    lv_obj_t *mlbl = lv_label_create(mrow);
    lv_label_set_text(mlbl, "Mode");
    lv_obj_set_width(mlbl, 112);
    lv_obj_set_style_text_font(mlbl, f->ui_sm, 0);
    lv_obj_set_style_text_color(mlbl, G3K_COL_TEXT_MUTED, 0);

    s_host_mode_box = lv_button_create(mrow);
    lv_obj_set_size(s_host_mode_box, 180, 42);
    lv_obj_set_style_bg_color(s_host_mode_box, G3K_COL_BG, 0);
    lv_obj_set_style_bg_opa(s_host_mode_box, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(s_host_mode_box, G3K_COL_BORDER_STRONG, 0);
    lv_obj_set_style_border_width(s_host_mode_box, 1, 0);
    lv_obj_set_style_radius(s_host_mode_box, 0, 0);
    lv_obj_set_style_shadow_width(s_host_mode_box, 0, 0);
    lv_obj_set_style_pad_all(s_host_mode_box, 0, 0);
    lv_obj_add_event_cb(s_host_mode_box, on_host_mode_click, LV_EVENT_CLICKED, NULL);
    if (grp) lv_group_remove_obj(s_host_mode_box);

    s_host_mode_lbl = lv_label_create(s_host_mode_box);
    lv_obj_center(s_host_mode_lbl);
    lv_obj_set_style_text_font(s_host_mode_lbl, f->mono_sm, 0);
    lv_obj_set_style_text_color(s_host_mode_lbl, G3K_COL_TEXT, 0);
    update_ssh_host_mode_ui();

    lv_obj_t *acts = lv_obj_create(body);
    lv_obj_remove_flag(acts, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(acts, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(acts, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(acts, 0, 0);
    lv_obj_set_style_pad_top(acts, 6, 0);
    lv_obj_set_style_pad_bottom(acts, 0, 0);
    lv_obj_set_style_pad_hor(acts, 0, 0);
    lv_obj_set_flex_flow(acts, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(acts, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(acts, 8, 0);

    s_host_err = create_modal_err_slot(acts);

    lv_obj_t *b_cancel = g3k_ui_btn_outline(acts, "Cancel", on_host_cancel_btn, NULL);
    lv_obj_t *b_ok     = g3k_ui_btn(acts, "Save", G3K_COL_ACCENT, on_host_save_btn, NULL);
    if (grp) {
        lv_group_remove_obj(b_cancel);
        lv_group_remove_obj(b_ok);
    }

    focus_ssh_host_field(0);
    ui_shell_set_custom_input(ssh_host_modal_key_cb, ssh_host_modal_commit_cb, s_host_scrim);
    update_launcher_hints();
}

/* ==================== TELNET NEW/EDIT HOST MODAL ==================== */
static void close_telnet_host_modal(void)
{
    if (s_tel_scrim) {
        ui_shell_clear_custom_input(s_tel_scrim);
        lv_obj_delete(s_tel_scrim);
        s_tel_scrim = NULL;
    }
    for (int i = 0; i < 4; i++) s_tel_tas[i] = NULL;
    s_tel_err      = NULL;
    s_tel_focus    = 0;
    s_tel_edit_idx = -1;
    update_launcher_hints();
}

static void focus_telnet_host_field(int idx)
{
    if (idx < 0) idx = 0;
    if (idx > 3) idx = 3;
    s_tel_focus = idx;
    for (int i = 0; i < 4; i++) {
        if (!s_tel_tas[i]) continue;
        if (i == idx) {
            lv_obj_add_state(s_tel_tas[i], LV_STATE_FOCUSED);
            lv_textarea_set_cursor_pos(s_tel_tas[i], LV_TEXTAREA_CURSOR_LAST);
        } else {
            lv_obj_remove_state(s_tel_tas[i], LV_STATE_FOCUSED);
        }
    }
}

static void confirm_telnet_host_modal(void)
{
    if (!s_tel_tas[1]) { close_telnet_host_modal(); return; }

    g3k_telnet_host_t h;
    memset(&h, 0, sizeof(h));
    snprintf(h.name, sizeof(h.name), "%s", lv_textarea_get_text(s_tel_tas[0]));
    snprintf(h.host, sizeof(h.host), "%s", lv_textarea_get_text(s_tel_tas[1]));
    const char *port_s = lv_textarea_get_text(s_tel_tas[2]);
    snprintf(h.cmd,  sizeof(h.cmd),  "%s", lv_textarea_get_text(s_tel_tas[3]));

    trim_inplace(h.name);
    trim_inplace(h.host);
    trim_inplace(h.cmd);

    if (!h.host[0]) {
        hal_audio_play(HAL_SFX_ERROR);
        focus_telnet_host_field(1);
        if (s_tel_err) lv_label_set_text(s_tel_err, "Host required");
        return;
    }
    int port = (port_s && port_s[0]) ? atoi(port_s) : 23;
    if (port < 1 || port > 65535) port = 23;
    h.port = (uint16_t)port;
    if (!h.name[0]) {
        snprintf(h.name, sizeof(h.name), "%.31s", h.host);
    }

    int target_idx = -1;
    bool is_edit = (s_tel_edit_idx >= 0);
    g3k_state_lock();
    g3k_state_t *st = g3k_state_get();
    if (is_edit && (size_t)s_tel_edit_idx < st->telnet_host_count) {
        target_idx = s_tel_edit_idx;
        st->telnet_hosts[target_idx] = h;
    } else if (!is_edit && st->telnet_host_count < G3K_MAX_TELNET_HOSTS) {
        target_idx = (int)st->telnet_host_count;
        st->telnet_hosts[st->telnet_host_count++] = h;
    }
    g3k_state_unlock();

    if (target_idx < 0) {
        hal_audio_play(HAL_SFX_ERROR);
        if (s_tel_err) lv_label_set_text(s_tel_err, "Host list full");
        return;
    }

    g3k_state_save_telnet();
    close_telnet_host_modal();
    hal_audio_play(HAL_SFX_CONFIRM);

    build_sub_items(current_app_id());
    if (target_idx < (int)s_sub_count) s_sub_idx = target_idx;
    render_right_pane();
}

static bool telnet_host_modal_key_cb(uint32_t lv_key, uint8_t mod, uint8_t hid, void *ctx)
{
    (void)ctx;
    bool ctrl = (mod & (HAL_MOD_LCTRL | HAL_MOD_RCTRL)) != 0;
    bool alt  = (mod & (HAL_MOD_LALT  | HAL_MOD_RALT))  != 0;
    bool gui  = (mod & (HAL_MOD_LGUI  | HAL_MOD_RGUI))  != 0;

    if (lv_key == LV_KEY_ESC) { hal_audio_play(HAL_SFX_BACK); close_telnet_host_modal(); return true; }
    if (lv_key == LV_KEY_NEXT || lv_key == LV_KEY_DOWN) {
        hal_audio_play(HAL_SFX_NAV);
        focus_telnet_host_field((s_tel_focus + 1) % 4);
        return true;
    }
    if (lv_key == LV_KEY_PREV || lv_key == LV_KEY_UP) {
        hal_audio_play(HAL_SFX_NAV);
        focus_telnet_host_field((s_tel_focus + 3) % 4);
        return true;
    }
    if (lv_key == LV_KEY_ENTER) { confirm_telnet_host_modal(); return true; }

    lv_obj_t *ta = (s_tel_focus >= 0 && s_tel_focus < 4) ? s_tel_tas[s_tel_focus] : NULL;
    if (!ta) return true;
    if (ctrl && (hid == 0x18 || lv_key == 0x15)) { if (s_tel_err) lv_label_set_text(s_tel_err, ""); lv_textarea_set_text(ta, ""); return true; }
    if (lv_key == LV_KEY_BACKSPACE) { if (s_tel_err) lv_label_set_text(s_tel_err, ""); lv_textarea_delete_char(ta); return true; }
    if (lv_key == LV_KEY_DEL)       { if (s_tel_err) lv_label_set_text(s_tel_err, ""); lv_textarea_delete_char_forward(ta); return true; }
    if (lv_key == LV_KEY_LEFT)      { lv_textarea_cursor_left(ta); return true; }
    if (lv_key == LV_KEY_RIGHT)     { lv_textarea_cursor_right(ta); return true; }
    if (lv_key == LV_KEY_HOME)      { lv_textarea_set_cursor_pos(ta, 0); return true; }
    if (lv_key == LV_KEY_END)       { lv_textarea_set_cursor_pos(ta, LV_TEXTAREA_CURSOR_LAST); return true; }
    if (!ctrl && !alt && !gui && lv_key >= 0x20 && lv_key < 0x7F) {
        if (s_tel_focus == 2 && !isdigit((int)lv_key)) return true; /* Port digits only */
        if (s_tel_err) lv_label_set_text(s_tel_err, "");
        lv_textarea_add_char(ta, lv_key);
        return true;
    }
    return true;
}

static void telnet_host_modal_commit_cb(const char *utf8, void *ctx)
{
    (void)ctx;
    lv_obj_t *ta = (s_tel_focus >= 0 && s_tel_focus < 4) ? s_tel_tas[s_tel_focus] : NULL;
    if (ta && s_tel_focus != 2 && utf8 && utf8[0]) {
        if (s_tel_err) lv_label_set_text(s_tel_err, "");
        lv_textarea_add_text(ta, utf8);
    }
}

static void on_tel_field_click(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    focus_telnet_host_field(idx);
}

static void on_tel_scrim_click(lv_event_t *e)
{
    if (lv_event_get_target(e) == s_tel_scrim) {
        hal_audio_play(HAL_SFX_BACK);
        close_telnet_host_modal();
    }
}

static void on_tel_cancel_btn(lv_event_t *e) { (void)e; hal_audio_play(HAL_SFX_BACK); close_telnet_host_modal(); }
static void on_tel_save_btn(lv_event_t *e)   { (void)e; confirm_telnet_host_modal(); }

static void open_telnet_host_modal(int edit_idx)
{
    close_edit_modal();
    close_ssh_host_modal();
    close_telnet_host_modal();
    ui_shell_blur_input();
    hal_audio_play(HAL_SFX_MENU);

    g3k_telnet_host_t init_h;
    memset(&init_h, 0, sizeof(init_h));
    init_h.port = 23;
    s_tel_edit_idx = -1;
    if (edit_idx >= 0) {
        g3k_state_lock();
        g3k_state_t *st = g3k_state_get();
        if ((size_t)edit_idx < st->telnet_host_count) {
            init_h = st->telnet_hosts[edit_idx];
            if (init_h.port == 0) init_h.port = 23;
            s_tel_edit_idx = edit_idx;
        }
        g3k_state_unlock();
    }

    const g3k_fonts_t *f = g3k_fonts_get();
    lv_group_t *grp = hal_input_get_group();

    s_tel_scrim = lv_obj_create(lv_layer_top());
    lv_obj_set_size(s_tel_scrim, G3K_SCREEN_W, G3K_SCREEN_H);
    lv_obj_align(s_tel_scrim, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_remove_flag(s_tel_scrim, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(s_tel_scrim, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_tel_scrim, LV_OPA_60, 0);
    lv_obj_set_style_border_width(s_tel_scrim, 0, 0);
    lv_obj_set_style_radius(s_tel_scrim, 0, 0);
    lv_obj_set_style_pad_all(s_tel_scrim, 0, 0);
    lv_obj_add_event_cb(s_tel_scrim, on_tel_scrim_click, LV_EVENT_CLICKED, NULL);

    lv_obj_t *box = lv_obj_create(s_tel_scrim);
    lv_obj_set_size(box, 660, LV_SIZE_CONTENT);
    lv_obj_center(box);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(box, G3K_COL_CTX_BG, 0);
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(box, G3K_COL_CTX_BORDER, 0);
    lv_obj_set_style_border_width(box, 1, 0);
    lv_obj_set_style_radius(box, 0, 0);
    lv_obj_set_style_pad_all(box, 0, 0);
    lv_obj_set_flex_flow(box, LV_FLEX_FLOW_COLUMN);

    g3k_ui_pane_hdr(box, s_tel_edit_idx >= 0 ? "EDIT TELNET HOST" : "NEW TELNET HOST", "", NULL);

    lv_obj_t *body = g3k_ui_pane(box, G3K_COL_CTX_BG);
    lv_obj_remove_flag(body, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(body, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_pad_all(body, 16, 0);
    lv_obj_set_flex_flow(body, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(body, 10, 0);

    char port_init[12];
    snprintf(port_init, sizeof(port_init), "%u", (unsigned)init_h.port);
    const char *init_vals[4] = { init_h.name, init_h.host, port_init, init_h.cmd };

    static const struct {
        const char *label;
        const char *ph;
        uint32_t    max_len;
    } fields[4] = {
        { "Name",    "Router",            31  },
        { "Host",    "192.168.1.1",       63  },
        { "Port",    "23",                5   },
        { "Command", "Optional startup",  127 },
    };

    for (int i = 0; i < 4; i++) {
        lv_obj_t *row = lv_obj_create(body);
        lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_size(row, LV_PCT(100), LV_SIZE_CONTENT);
        lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(row, 0, 0);
        lv_obj_set_style_pad_all(row, 0, 0);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(row, 12, 0);

        lv_obj_t *lbl = lv_label_create(row);
        lv_label_set_text(lbl, fields[i].label);
        lv_obj_set_width(lbl, 112);
        lv_obj_set_style_text_font(lbl, f->ui_sm, 0);
        lv_obj_set_style_text_color(lbl, G3K_COL_TEXT_MUTED, 0);

        lv_obj_t *ta = g3k_ui_input(row, fields[i].ph, false);
        lv_obj_set_height(ta, 42);
        if (i == 2) lv_obj_set_width(ta, 140);
        else        lv_obj_set_flex_grow(ta, 1);
        lv_textarea_set_max_length(ta, fields[i].max_len);
        lv_textarea_set_text(ta, init_vals[i]);
        lv_obj_add_event_cb(ta, on_tel_field_click, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        if (grp) lv_group_remove_obj(ta);
        s_tel_tas[i] = ta;
    }

    lv_obj_t *acts = lv_obj_create(body);
    lv_obj_remove_flag(acts, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(acts, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(acts, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(acts, 0, 0);
    lv_obj_set_style_pad_top(acts, 6, 0);
    lv_obj_set_style_pad_bottom(acts, 0, 0);
    lv_obj_set_style_pad_hor(acts, 0, 0);
    lv_obj_set_flex_flow(acts, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(acts, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(acts, 8, 0);

    s_tel_err = create_modal_err_slot(acts);

    lv_obj_t *b_cancel = g3k_ui_btn_outline(acts, "Cancel", on_tel_cancel_btn, NULL);
    lv_obj_t *b_ok     = g3k_ui_btn(acts, "Save", G3K_COL_ACCENT, on_tel_save_btn, NULL);
    if (grp) {
        lv_group_remove_obj(b_cancel);
        lv_group_remove_obj(b_ok);
    }

    focus_telnet_host_field(0);
    ui_shell_set_custom_input(telnet_host_modal_key_cb, telnet_host_modal_commit_cb, s_tel_scrim);
    update_launcher_hints();
}

/* ==================== SSH DELETE HOST CONFIRM MODAL ==================== */
static void close_ssh_del_modal(void)
{
    if (s_del_scrim) {
        ui_shell_clear_custom_input(s_del_scrim);
        lv_obj_delete(s_del_scrim);
        s_del_scrim = NULL;
        s_del_list  = NULL;
    }
    s_del_host_idx  = -1;
    s_del_is_telnet = false;
    update_launcher_hints();
}

static void confirm_ssh_del_modal(void)
{
    int  idx       = s_del_host_idx;
    bool is_telnet = s_del_is_telnet;
    close_ssh_del_modal();
    if (idx < 0) return;

    bool deleted = false;
    g3k_state_lock();
    g3k_state_t *st = g3k_state_get();
    if (is_telnet) {
        if ((size_t)idx < st->telnet_host_count) {
            for (size_t i = (size_t)idx; i + 1 < st->telnet_host_count; i++) {
                st->telnet_hosts[i] = st->telnet_hosts[i + 1];
            }
            st->telnet_host_count--;
            deleted = true;
        }
    } else {
        if ((size_t)idx < st->ssh_host_count) {
            for (size_t i = (size_t)idx; i + 1 < st->ssh_host_count; i++) {
                st->ssh_hosts[i] = st->ssh_hosts[i + 1];
            }
            st->ssh_host_count--;
            deleted = true;
        }
    }
    g3k_state_unlock();

    if (deleted) {
        if (is_telnet) g3k_state_save_telnet();
        else           g3k_state_save_ssh();
        hal_audio_play(HAL_SFX_CONFIRM);
        build_sub_items(current_app_id());
        if (s_sub_idx >= (int)s_sub_count && s_sub_count > 0) s_sub_idx = (int)s_sub_count - 1;
        render_right_pane();
    }
}

static void run_del_choice(int idx)
{
    if (idx == 0) {
        confirm_ssh_del_modal();
    } else {
        hal_audio_play(HAL_SFX_BACK);
        close_ssh_del_modal();
    }
}

static void on_del_row_click(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    run_del_choice(idx);
}

static void on_del_scrim_click(lv_event_t *e)
{
    if (lv_event_get_target(e) == s_del_scrim) {
        run_del_choice(1);
    }
}

static void render_del_rows(void)
{
    if (!s_del_list) return;
    lv_obj_clean(s_del_list);
    lv_group_t *grp = hal_input_get_group();
    static const char *const k_labels[2] = { "Delete", "Cancel" };
    static const char *const k_rights[2] = { "Y",      "Esc"    };
    for (int i = 0; i < 2; i++) {
        lv_obj_t *row = g3k_ui_menu_row(s_del_list, k_labels[i], k_rights[i],
                                        i == s_del_idx, false, 46,
                                        on_del_row_click, (void *)(intptr_t)i);
        if (grp) lv_group_remove_obj(row);
    }
}

static bool ssh_del_modal_key_cb(uint32_t lv_key, uint8_t mod, uint8_t hid, void *ctx)
{
    (void)mod; (void)hid; (void)ctx;
    if (lv_key == LV_KEY_ESC || lv_key == 'n' || lv_key == 'N') {
        run_del_choice(1);
        return true;
    }
    if (lv_key == LV_KEY_UP || lv_key == LV_KEY_DOWN || lv_key == LV_KEY_NEXT || lv_key == LV_KEY_PREV) {
        s_del_idx = 1 - s_del_idx;
        hal_audio_play(HAL_SFX_NAV);
        render_del_rows();
        return true;
    }
    if (lv_key == 'y' || lv_key == 'Y' || lv_key == 'd' || lv_key == 'D') {
        run_del_choice(0);
        return true;
    }
    if (lv_key == LV_KEY_ENTER) {
        run_del_choice(s_del_idx);
        return true;
    }
    return true;
}

static void open_host_del_modal(int host_idx, bool is_telnet)
{
    close_ssh_del_modal();
    char msg[128] = {0};
    bool ok = false;
    g3k_state_lock();
    g3k_state_t *st = g3k_state_get();
    if (is_telnet) {
        if (host_idx >= 0 && (size_t)host_idx < st->telnet_host_count) {
            const g3k_telnet_host_t *th = &st->telnet_hosts[host_idx];
            const char *nm = th->name[0] ? th->name : th->host;
            snprintf(msg, sizeof(msg), "%.24s  %.48s:%u", nm, th->host, (unsigned)(th->port ? th->port : 23));
            ok = true;
        }
    } else {
        if (host_idx >= 0 && (size_t)host_idx < st->ssh_host_count) {
            const g3k_ssh_host_t *h = &st->ssh_hosts[host_idx];
            const char *nm = h->name[0] ? h->name : h->host;
            if (h->user[0]) {
                snprintf(msg, sizeof(msg), "%.24s  %.16s@%.36s:%u", nm, h->user, h->host, (unsigned)h->port);
            } else {
                snprintf(msg, sizeof(msg), "%.24s  %.48s:%u", nm, h->host, (unsigned)h->port);
            }
            ok = true;
        }
    }
    g3k_state_unlock();
    if (!ok) return;

    ui_shell_blur_input();
    hal_audio_play(HAL_SFX_MENU);
    s_del_host_idx  = host_idx;
    s_del_is_telnet = is_telnet;
    s_del_idx       = 1;

    const g3k_fonts_t *f = g3k_fonts_get();

    s_del_scrim = lv_obj_create(lv_layer_top());
    lv_obj_set_size(s_del_scrim, G3K_SCREEN_W, G3K_SCREEN_H);
    lv_obj_align(s_del_scrim, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_remove_flag(s_del_scrim, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(s_del_scrim, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_del_scrim, LV_OPA_60, 0);
    lv_obj_set_style_border_width(s_del_scrim, 0, 0);
    lv_obj_set_style_radius(s_del_scrim, 0, 0);
    lv_obj_set_style_pad_all(s_del_scrim, 0, 0);
    lv_obj_add_event_cb(s_del_scrim, on_del_scrim_click, LV_EVENT_CLICKED, NULL);

    lv_obj_t *box = lv_obj_create(s_del_scrim);
    lv_obj_set_size(box, 420, 40 + 40 + 2 * 46 + 2);
    lv_obj_center(box);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(box, G3K_COL_CTX_BG, 0);
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(box, G3K_COL_CTX_BORDER, 0);
    lv_obj_set_style_border_width(box, 1, 0);
    lv_obj_set_style_radius(box, 0, 0);
    lv_obj_set_style_pad_all(box, 0, 0);
    lv_obj_set_flex_flow(box, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(box, 0, 0);

    g3k_ui_pane_hdr(box, "DELETE HOST", "", NULL);

    lv_obj_t *info = lv_obj_create(box);
    lv_obj_remove_flag(info, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(info, LV_PCT(100), 40);
    lv_obj_set_style_bg_color(info, G3K_COL_SURFACE_ALT, 0);
    lv_obj_set_style_bg_opa(info, LV_OPA_COVER, 0);
    lv_obj_set_style_border_side(info, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_color(info, G3K_COL_BORDER, 0);
    lv_obj_set_style_border_width(info, 1, 0);
    lv_obj_set_style_radius(info, 0, 0);
    lv_obj_set_style_pad_hor(info, 16, 0);
    lv_obj_set_style_pad_ver(info, 0, 0);

    lv_obj_t *lbl = lv_label_create(info);
    lv_label_set_text(lbl, msg);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_DOT);
    lv_obj_set_width(lbl, LV_PCT(100));
    lv_obj_set_style_text_font(lbl, f->mono_sm, 0);
    lv_obj_set_style_text_color(lbl, G3K_COL_TEXT_MUTED, 0);
    lv_obj_align(lbl, LV_ALIGN_LEFT_MID, 0, 0);

    s_del_list = lv_obj_create(box);
    lv_obj_set_size(s_del_list, LV_PCT(100), LV_PCT(100));
    lv_obj_set_flex_grow(s_del_list, 1);
    lv_obj_remove_flag(s_del_list, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(s_del_list, G3K_COL_CTX_BG, 0);
    lv_obj_set_style_bg_opa(s_del_list, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_del_list, 0, 0);
    lv_obj_set_style_radius(s_del_list, 0, 0);
    lv_obj_set_style_pad_all(s_del_list, 0, 0);
    lv_obj_set_flex_flow(s_del_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_del_list, 0, 0);

    render_del_rows();
    ui_shell_set_custom_input(ssh_del_modal_key_cb, NULL, s_del_scrim);
    update_launcher_hints();
}

static void open_ssh_del_modal(int host_idx)    { open_host_del_modal(host_idx, false); }
static void open_telnet_del_modal(int host_idx) { open_host_del_modal(host_idx, true); }

/* ==================== SSH PUBLIC KEY MODAL ==================== */
static void close_ssh_pub_modal(void)
{
    if (s_pub_scrim) {
        ui_shell_clear_custom_input(s_pub_scrim);
        lv_obj_delete(s_pub_scrim);
        s_pub_scrim = NULL;
        s_pub_kbox  = NULL;
    }
    update_launcher_hints();
}

static bool ssh_pub_modal_key_cb(uint32_t lv_key, uint8_t mod, uint8_t hid, void *ctx)
{
    (void)mod; (void)hid; (void)ctx;
    if (lv_key == LV_KEY_UP && s_pub_kbox) {
        lv_obj_scroll_by(s_pub_kbox, 0, 40, LV_ANIM_OFF);
        return true;
    }
    if (lv_key == LV_KEY_DOWN && s_pub_kbox) {
        lv_obj_scroll_by(s_pub_kbox, 0, -40, LV_ANIM_OFF);
        return true;
    }
    if (lv_key == LV_KEY_ESC || lv_key == LV_KEY_ENTER || lv_key == LV_KEY_BACKSPACE) {
        hal_audio_play(HAL_SFX_BACK);
        close_ssh_pub_modal();
        return true;
    }
    return true;
}

static void on_pub_scrim_click(lv_event_t *e)
{
    if (lv_event_get_target(e) == s_pub_scrim) { hal_audio_play(HAL_SFX_BACK); close_ssh_pub_modal(); }
}
static void on_pub_close_btn(lv_event_t *e) { (void)e; hal_audio_play(HAL_SFX_BACK); close_ssh_pub_modal(); }

static void open_ssh_pub_modal(void)
{
    close_ssh_pub_modal();
    ui_shell_blur_input();
    hal_audio_play(HAL_SFX_MENU);

    char pub[1024] = {0};
    char path[96]  = {0};
    bool ok = g3k_ssh_key_read_pub(pub, sizeof(pub), path, sizeof(path));

    const g3k_fonts_t *f = g3k_fonts_get();
    lv_group_t *grp = hal_input_get_group();

    s_pub_scrim = lv_obj_create(lv_layer_top());
    lv_obj_set_size(s_pub_scrim, G3K_SCREEN_W, G3K_SCREEN_H);
    lv_obj_align(s_pub_scrim, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_remove_flag(s_pub_scrim, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(s_pub_scrim, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_pub_scrim, LV_OPA_60, 0);
    lv_obj_set_style_border_width(s_pub_scrim, 0, 0);
    lv_obj_set_style_radius(s_pub_scrim, 0, 0);
    lv_obj_set_style_pad_all(s_pub_scrim, 0, 0);
    lv_obj_add_event_cb(s_pub_scrim, on_pub_scrim_click, LV_EVENT_CLICKED, NULL);

    lv_obj_t *box = lv_obj_create(s_pub_scrim);
    lv_obj_set_size(box, 880, LV_SIZE_CONTENT);
    lv_obj_center(box);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(box, G3K_COL_CTX_BG, 0);
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(box, G3K_COL_CTX_BORDER, 0);
    lv_obj_set_style_border_width(box, 1, 0);
    lv_obj_set_style_radius(box, 0, 0);
    lv_obj_set_style_pad_all(box, 0, 0);
    lv_obj_set_flex_flow(box, LV_FLEX_FLOW_COLUMN);

    g3k_ui_pane_hdr(box, "SSH PUBLIC KEY", "", NULL);

    lv_obj_t *body = g3k_ui_pane(box, G3K_COL_CTX_BG);
    lv_obj_remove_flag(body, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(body, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_pad_all(body, 16, 0);
    lv_obj_set_flex_flow(body, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(body, 10, 0);

    if (ok) {
        lv_obj_t *plbl = lv_label_create(body);
        const char *disp_path = path;
        if (strncmp(disp_path, "/sdcard", 7) == 0) disp_path += 7;
        lv_label_set_text(plbl, disp_path);
        lv_obj_set_style_text_font(plbl, f->mono_sm, 0);
        lv_obj_set_style_text_color(plbl, G3K_COL_TEXT_MUTED, 0);
    }

    lv_obj_t *kbox = lv_obj_create(body);
    s_pub_kbox = kbox;
    lv_obj_set_size(kbox, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_max_height(kbox, 260, 0);
    lv_obj_set_style_bg_color(kbox, G3K_COL_BG, 0);
    lv_obj_set_style_bg_opa(kbox, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(kbox, G3K_COL_BORDER_STRONG, 0);
    lv_obj_set_style_border_width(kbox, 1, 0);
    lv_obj_set_style_radius(kbox, 0, 0);
    lv_obj_set_style_pad_all(kbox, 12, 0);

    lv_obj_t *klbl = lv_label_create(kbox);
    const char *fallback = hal_sdcard_is_mounted()
                         ? "No SSH public key in /Gadget3000/ssh"
                         : "SD card not mounted";
    lv_label_set_text(klbl, ok ? pub : fallback);
    lv_label_set_long_mode(klbl, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(klbl, LV_PCT(100));
    lv_obj_set_style_text_font(klbl, f->mono_sm, 0);
    lv_obj_set_style_text_color(klbl, G3K_COL_TEXT, 0);

    lv_obj_t *acts = lv_obj_create(body);
    lv_obj_remove_flag(acts, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(acts, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(acts, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(acts, 0, 0);
    lv_obj_set_style_pad_all(acts, 0, 0);
    lv_obj_set_flex_flow(acts, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(acts, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    lv_obj_t *b_close = g3k_ui_btn(acts, "Close", G3K_COL_ACCENT, on_pub_close_btn, NULL);
    if (grp) lv_group_remove_obj(b_close);

    ui_shell_set_custom_input(ssh_pub_modal_key_cb, NULL, s_pub_scrim);
    update_launcher_hints();
}

/* ==================== MEDIA STREAM NEW/EDIT MODAL ==================== */
static const char *const s_vid_codec_names[4] = { "Auto", "MJPEG", "JPEG", "H.264" };

static void close_vid_stream_modal(void)
{
    if (s_vid_scrim) {
        ui_shell_clear_custom_input(s_vid_scrim);
        lv_obj_delete(s_vid_scrim);
        s_vid_scrim = NULL;
    }
    s_vid_tas[0] = s_vid_tas[1] = NULL;
    s_vid_codec_box = s_vid_codec_lbl = NULL;
    s_vid_err      = NULL;
    s_vid_focus    = 0;
    s_vid_edit_idx = -1;
    update_launcher_hints();
}

static void update_vid_codec_ui(void)
{
    if (s_vid_codec_lbl) {
        char buf[32];
        snprintf(buf, sizeof(buf), "<  %s  >", s_vid_codec_names[s_vid_codec < 4 ? s_vid_codec : 0]);
        lv_label_set_text(s_vid_codec_lbl, buf);
    }
}

static void focus_vid_field(int idx)
{
    if (idx < 0) idx = 0;
    if (idx > 2) idx = 2;
    s_vid_focus = idx;
    for (int i = 0; i < 2; i++) {
        if (!s_vid_tas[i]) continue;
        if (i == idx) {
            lv_obj_add_state(s_vid_tas[i], LV_STATE_FOCUSED);
            lv_textarea_set_cursor_pos(s_vid_tas[i], LV_TEXTAREA_CURSOR_LAST);
        } else {
            lv_obj_remove_state(s_vid_tas[i], LV_STATE_FOCUSED);
        }
    }
    if (s_vid_codec_box) {
        lv_obj_set_style_border_color(s_vid_codec_box,
            idx == 2 ? G3K_COL_FOCUS_BG : G3K_COL_BORDER_STRONG, 0);
    }
}

static void confirm_vid_stream_modal(void)
{
    if (!s_vid_tas[1]) { close_vid_stream_modal(); return; }

    g3k_media_stream_t ms;
    memset(&ms, 0, sizeof(ms));
    snprintf(ms.name, sizeof(ms.name), "%s", lv_textarea_get_text(s_vid_tas[0]));
    snprintf(ms.url,  sizeof(ms.url),  "%s", lv_textarea_get_text(s_vid_tas[1]));
    ms.codec = s_vid_codec < 4 ? s_vid_codec : 0;

    trim_inplace(ms.name);
    trim_inplace(ms.url);

    if (!ms.url[0]) {
        hal_audio_play(HAL_SFX_ERROR);
        focus_vid_field(1);
        if (s_vid_err) lv_label_set_text(s_vid_err, "URL required");
        return;
    }

    int target_idx = -1;
    bool is_edit = (s_vid_edit_idx >= 0);
    g3k_state_lock();
    g3k_state_t *st = g3k_state_get();
    if (!ms.name[0]) {
        snprintf(ms.name, sizeof(ms.name), "Stream %u",
                 (unsigned)(is_edit ? (s_vid_edit_idx + 1) : (st->stream_count + 1)));
    }
    if (is_edit && (size_t)s_vid_edit_idx < st->stream_count) {
        target_idx = s_vid_edit_idx;
        st->streams[target_idx] = ms;
    } else if (!is_edit && st->stream_count < G3K_MAX_STREAMS) {
        target_idx = (int)st->stream_count;
        st->streams[st->stream_count++] = ms;
    }
    g3k_state_unlock();

    if (target_idx < 0) {
        hal_audio_play(HAL_SFX_ERROR);
        if (s_vid_err) lv_label_set_text(s_vid_err, "Stream list full");
        return;
    }

    g3k_state_save_streams();
    close_vid_stream_modal();
    hal_audio_play(HAL_SFX_CONFIRM);

    build_sub_items(current_app_id());
    if (target_idx < (int)s_sub_count) s_sub_idx = target_idx;
    render_right_pane();
}

static bool vid_modal_key_cb(uint32_t lv_key, uint8_t mod, uint8_t hid, void *ctx)
{
    (void)ctx;
    bool ctrl = (mod & (HAL_MOD_LCTRL | HAL_MOD_RCTRL)) != 0;
    bool alt  = (mod & (HAL_MOD_LALT  | HAL_MOD_RALT))  != 0;
    bool gui  = (mod & (HAL_MOD_LGUI  | HAL_MOD_RGUI))  != 0;

    if (lv_key == LV_KEY_ESC) { hal_audio_play(HAL_SFX_BACK); close_vid_stream_modal(); return true; }
    if (lv_key == LV_KEY_NEXT || lv_key == LV_KEY_DOWN) {
        hal_audio_play(HAL_SFX_NAV);
        focus_vid_field((s_vid_focus + 1) % 3);
        return true;
    }
    if (lv_key == LV_KEY_PREV || lv_key == LV_KEY_UP) {
        hal_audio_play(HAL_SFX_NAV);
        focus_vid_field((s_vid_focus + 2) % 3);
        return true;
    }
    if (lv_key == LV_KEY_ENTER) { confirm_vid_stream_modal(); return true; }

    if (s_vid_focus == 2) {
        if (lv_key == LV_KEY_LEFT || lv_key == '[') {
            s_vid_codec = (uint8_t)((s_vid_codec + 3) % 4);
            hal_audio_play(HAL_SFX_NAV);
            update_vid_codec_ui();
            return true;
        }
        if (lv_key == LV_KEY_RIGHT || lv_key == ']' || lv_key == ' ') {
            s_vid_codec = (uint8_t)((s_vid_codec + 1) % 4);
            hal_audio_play(HAL_SFX_NAV);
            update_vid_codec_ui();
            return true;
        }
        return true;
    }

    lv_obj_t *ta = (s_vid_focus >= 0 && s_vid_focus < 2) ? s_vid_tas[s_vid_focus] : NULL;
    if (!ta) return true;
    if (ctrl && (hid == 0x18 || lv_key == 0x15)) { if (s_vid_err) lv_label_set_text(s_vid_err, ""); lv_textarea_set_text(ta, ""); return true; }
    if (lv_key == LV_KEY_BACKSPACE) { if (s_vid_err) lv_label_set_text(s_vid_err, ""); lv_textarea_delete_char(ta); return true; }
    if (lv_key == LV_KEY_DEL)       { if (s_vid_err) lv_label_set_text(s_vid_err, ""); lv_textarea_delete_char_forward(ta); return true; }
    if (lv_key == LV_KEY_LEFT)      { lv_textarea_cursor_left(ta); return true; }
    if (lv_key == LV_KEY_RIGHT)     { lv_textarea_cursor_right(ta); return true; }
    if (lv_key == LV_KEY_HOME)      { lv_textarea_set_cursor_pos(ta, 0); return true; }
    if (lv_key == LV_KEY_END)       { lv_textarea_set_cursor_pos(ta, LV_TEXTAREA_CURSOR_LAST); return true; }
    if (!ctrl && !alt && !gui && lv_key >= 0x20 && lv_key < 0x7F) {
        if (s_vid_err) lv_label_set_text(s_vid_err, "");
        lv_textarea_add_char(ta, lv_key);
        return true;
    }
    return true;
}

static void vid_modal_commit_cb(const char *utf8, void *ctx)
{
    (void)ctx;
    lv_obj_t *ta = (s_vid_focus >= 0 && s_vid_focus < 2) ? s_vid_tas[s_vid_focus] : NULL;
    if (ta && utf8 && utf8[0]) {
        if (s_vid_err) lv_label_set_text(s_vid_err, "");
        lv_textarea_add_text(ta, utf8);
    }
}

static void on_vid_field_click(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    focus_vid_field(idx);
}

static void on_vid_codec_click(lv_event_t *e)
{
    (void)e;
    focus_vid_field(2);
    s_vid_codec = (uint8_t)((s_vid_codec + 1) % 4);
    hal_audio_play(HAL_SFX_NAV);
    update_vid_codec_ui();
}

static void on_vid_scrim_click(lv_event_t *e)
{
    if (lv_event_get_target(e) == s_vid_scrim) { hal_audio_play(HAL_SFX_BACK); close_vid_stream_modal(); }
}
static void on_vid_cancel_btn(lv_event_t *e) { (void)e; hal_audio_play(HAL_SFX_BACK); close_vid_stream_modal(); }
static void on_vid_save_btn(lv_event_t *e)   { (void)e; confirm_vid_stream_modal(); }

static void open_vid_stream_modal(int edit_idx)
{
    close_edit_modal();
    close_vid_stream_modal();
    ui_shell_blur_input();
    hal_audio_play(HAL_SFX_MENU);

    g3k_media_stream_t init_m;
    memset(&init_m, 0, sizeof(init_m));
    s_vid_edit_idx = -1;
    if (edit_idx >= 0) {
        g3k_state_lock();
        g3k_state_t *st = g3k_state_get();
        if ((size_t)edit_idx < st->stream_count) {
            init_m = st->streams[edit_idx];
            s_vid_edit_idx = edit_idx;
        }
        g3k_state_unlock();
    }
    s_vid_codec = init_m.codec < 4 ? init_m.codec : 0;

    const g3k_fonts_t *f = g3k_fonts_get();
    lv_group_t *grp = hal_input_get_group();

    s_vid_scrim = lv_obj_create(lv_layer_top());
    lv_obj_set_size(s_vid_scrim, G3K_SCREEN_W, G3K_SCREEN_H);
    lv_obj_align(s_vid_scrim, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_remove_flag(s_vid_scrim, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(s_vid_scrim, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_vid_scrim, LV_OPA_60, 0);
    lv_obj_set_style_border_width(s_vid_scrim, 0, 0);
    lv_obj_set_style_radius(s_vid_scrim, 0, 0);
    lv_obj_set_style_pad_all(s_vid_scrim, 0, 0);
    lv_obj_add_event_cb(s_vid_scrim, on_vid_scrim_click, LV_EVENT_CLICKED, NULL);

    lv_obj_t *box = lv_obj_create(s_vid_scrim);
    lv_obj_set_size(box, 760, LV_SIZE_CONTENT);
    lv_obj_center(box);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(box, G3K_COL_CTX_BG, 0);
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(box, G3K_COL_CTX_BORDER, 0);
    lv_obj_set_style_border_width(box, 1, 0);
    lv_obj_set_style_radius(box, 0, 0);
    lv_obj_set_style_pad_all(box, 0, 0);
    lv_obj_set_flex_flow(box, LV_FLEX_FLOW_COLUMN);

    g3k_ui_pane_hdr(box, s_vid_edit_idx >= 0 ? "EDIT STREAM" : "NEW STREAM", "", NULL);

    lv_obj_t *body = g3k_ui_pane(box, G3K_COL_CTX_BG);
    lv_obj_remove_flag(body, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(body, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_pad_all(body, 16, 0);
    lv_obj_set_flex_flow(body, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(body, 10, 0);

    const char *init_vals[2] = { init_m.name, init_m.url };
    static const struct { const char *label; const char *ph; uint32_t max_len; } fields[2] = {
        { "Name", "Front Cam",                      31  },
        { "URL",  "http://192.168.1.10:8080/video", 159 },
    };

    for (int i = 0; i < 2; i++) {
        lv_obj_t *row = lv_obj_create(body);
        lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_size(row, LV_PCT(100), LV_SIZE_CONTENT);
        lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(row, 0, 0);
        lv_obj_set_style_pad_all(row, 0, 0);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(row, 12, 0);

        lv_obj_t *lbl = lv_label_create(row);
        lv_label_set_text(lbl, fields[i].label);
        lv_obj_set_width(lbl, 96);
        lv_obj_set_style_text_font(lbl, f->ui_sm, 0);
        lv_obj_set_style_text_color(lbl, G3K_COL_TEXT_MUTED, 0);

        lv_obj_t *ta = g3k_ui_input(row, fields[i].ph, false);
        lv_obj_set_height(ta, 42);
        lv_obj_set_flex_grow(ta, 1);
        lv_textarea_set_max_length(ta, fields[i].max_len);
        lv_textarea_set_text(ta, init_vals[i]);
        lv_obj_scroll_to_x(ta, 0, LV_ANIM_OFF);
        lv_obj_add_event_cb(ta, on_vid_field_click, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        if (grp) lv_group_remove_obj(ta);
        s_vid_tas[i] = ta;
    }

    /* Codec selector row */
    lv_obj_t *crow = lv_obj_create(body);
    lv_obj_remove_flag(crow, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(crow, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(crow, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(crow, 0, 0);
    lv_obj_set_style_pad_all(crow, 0, 0);
    lv_obj_set_flex_flow(crow, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(crow, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(crow, 12, 0);

    lv_obj_t *clbl = lv_label_create(crow);
    lv_label_set_text(clbl, "Codec");
    lv_obj_set_width(clbl, 96);
    lv_obj_set_style_text_font(clbl, f->ui_sm, 0);
    lv_obj_set_style_text_color(clbl, G3K_COL_TEXT_MUTED, 0);

    s_vid_codec_box = lv_button_create(crow);
    lv_obj_set_size(s_vid_codec_box, 200, 42);
    lv_obj_set_style_bg_color(s_vid_codec_box, G3K_COL_BG, 0);
    lv_obj_set_style_bg_opa(s_vid_codec_box, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(s_vid_codec_box, G3K_COL_BORDER_STRONG, 0);
    lv_obj_set_style_border_width(s_vid_codec_box, 1, 0);
    lv_obj_set_style_radius(s_vid_codec_box, 0, 0);
    lv_obj_set_style_shadow_width(s_vid_codec_box, 0, 0);
    lv_obj_set_style_pad_all(s_vid_codec_box, 0, 0);
    lv_obj_add_event_cb(s_vid_codec_box, on_vid_codec_click, LV_EVENT_CLICKED, NULL);
    if (grp) lv_group_remove_obj(s_vid_codec_box);

    s_vid_codec_lbl = lv_label_create(s_vid_codec_box);
    lv_obj_set_style_text_font(s_vid_codec_lbl, f->mono_sm, 0);
    lv_obj_set_style_text_color(s_vid_codec_lbl, G3K_COL_TEXT, 0);
    lv_obj_center(s_vid_codec_lbl);
    update_vid_codec_ui();

    lv_obj_t *acts = lv_obj_create(body);
    lv_obj_remove_flag(acts, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(acts, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(acts, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(acts, 0, 0);
    lv_obj_set_style_pad_top(acts, 6, 0);
    lv_obj_set_style_pad_bottom(acts, 0, 0);
    lv_obj_set_style_pad_hor(acts, 0, 0);
    lv_obj_set_flex_flow(acts, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(acts, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(acts, 8, 0);

    s_vid_err = create_modal_err_slot(acts);

    lv_obj_t *b_cancel = g3k_ui_btn_outline(acts, "Cancel", on_vid_cancel_btn, NULL);
    lv_obj_t *b_ok     = g3k_ui_btn(acts, "Save", G3K_COL_ACCENT, on_vid_save_btn, NULL);
    if (grp) {
        lv_group_remove_obj(b_cancel);
        lv_group_remove_obj(b_ok);
    }

    focus_vid_field(0);
    ui_shell_set_custom_input(vid_modal_key_cb, vid_modal_commit_cb, s_vid_scrim);
    update_launcher_hints();
}

/* ==================== MEDIA STREAM DELETE CONFIRM MODAL ==================== */
static void close_vid_del_modal(void)
{
    if (s_vdel_scrim) {
        ui_shell_clear_custom_input(s_vdel_scrim);
        lv_obj_delete(s_vdel_scrim);
        s_vdel_scrim = NULL;
        s_vdel_list  = NULL;
    }
    s_vdel_st_idx = -1;
    update_launcher_hints();
}

static void confirm_vid_del_modal(void)
{
    int idx = s_vdel_st_idx;
    close_vid_del_modal();
    if (idx < 0) return;

    bool deleted = false;
    g3k_state_lock();
    g3k_state_t *st = g3k_state_get();
    if ((size_t)idx < st->stream_count) {
        for (size_t i = (size_t)idx; i + 1 < st->stream_count; i++) {
            st->streams[i] = st->streams[i + 1];
        }
        st->stream_count--;
        deleted = true;
    }
    g3k_state_unlock();

    if (deleted) {
        g3k_state_save_streams();
        hal_audio_play(HAL_SFX_CONFIRM);
        build_sub_items(current_app_id());
        if (s_sub_idx >= (int)s_sub_count && s_sub_count > 0) s_sub_idx = (int)s_sub_count - 1;
        render_right_pane();
    }
}

static void run_vdel_choice(int idx)
{
    if (idx == 0) {
        confirm_vid_del_modal();
    } else {
        hal_audio_play(HAL_SFX_BACK);
        close_vid_del_modal();
    }
}

static void on_vdel_row_click(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    run_vdel_choice(idx);
}

static void on_vdel_scrim_click(lv_event_t *e)
{
    if (lv_event_get_target(e) == s_vdel_scrim) run_vdel_choice(1);
}

static void render_vdel_rows(void)
{
    if (!s_vdel_list) return;
    lv_obj_clean(s_vdel_list);
    lv_group_t *grp = hal_input_get_group();
    static const char *const k_labels[2] = { "Delete", "Cancel" };
    static const char *const k_rights[2] = { "Y",      "Esc"    };
    for (int i = 0; i < 2; i++) {
        lv_obj_t *row = g3k_ui_menu_row(s_vdel_list, k_labels[i], k_rights[i],
                                        i == s_vdel_idx, false, 46,
                                        on_vdel_row_click, (void *)(intptr_t)i);
        if (grp) lv_group_remove_obj(row);
    }
}

static bool vid_del_modal_key_cb(uint32_t lv_key, uint8_t mod, uint8_t hid, void *ctx)
{
    (void)mod; (void)hid; (void)ctx;
    if (lv_key == LV_KEY_ESC || lv_key == 'n' || lv_key == 'N') {
        run_vdel_choice(1);
        return true;
    }
    if (lv_key == LV_KEY_UP || lv_key == LV_KEY_DOWN || lv_key == LV_KEY_NEXT || lv_key == LV_KEY_PREV) {
        s_vdel_idx = 1 - s_vdel_idx;
        hal_audio_play(HAL_SFX_NAV);
        render_vdel_rows();
        return true;
    }
    if (lv_key == 'y' || lv_key == 'Y' || lv_key == 'd' || lv_key == 'D') {
        run_vdel_choice(0);
        return true;
    }
    if (lv_key == LV_KEY_ENTER) {
        run_vdel_choice(s_vdel_idx);
        return true;
    }
    return true;
}

static void open_vid_del_modal(int stream_idx)
{
    close_vid_del_modal();
    g3k_media_stream_t ms;
    bool ok = false;
    g3k_state_lock();
    g3k_state_t *st = g3k_state_get();
    if (stream_idx >= 0 && (size_t)stream_idx < st->stream_count) {
        ms = st->streams[stream_idx];
        ok = true;
    }
    g3k_state_unlock();
    if (!ok) return;

    ui_shell_blur_input();
    hal_audio_play(HAL_SFX_MENU);
    s_vdel_st_idx = stream_idx;
    s_vdel_idx    = 1;

    const g3k_fonts_t *f = g3k_fonts_get();

    s_vdel_scrim = lv_obj_create(lv_layer_top());
    lv_obj_set_size(s_vdel_scrim, G3K_SCREEN_W, G3K_SCREEN_H);
    lv_obj_align(s_vdel_scrim, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_remove_flag(s_vdel_scrim, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(s_vdel_scrim, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_vdel_scrim, LV_OPA_60, 0);
    lv_obj_set_style_border_width(s_vdel_scrim, 0, 0);
    lv_obj_set_style_radius(s_vdel_scrim, 0, 0);
    lv_obj_set_style_pad_all(s_vdel_scrim, 0, 0);
    lv_obj_add_event_cb(s_vdel_scrim, on_vdel_scrim_click, LV_EVENT_CLICKED, NULL);

    lv_obj_t *box = lv_obj_create(s_vdel_scrim);
    lv_obj_set_size(box, 420, 40 + 40 + 2 * 46 + 2);
    lv_obj_center(box);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(box, G3K_COL_CTX_BG, 0);
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(box, G3K_COL_CTX_BORDER, 0);
    lv_obj_set_style_border_width(box, 1, 0);
    lv_obj_set_style_radius(box, 0, 0);
    lv_obj_set_style_pad_all(box, 0, 0);
    lv_obj_set_flex_flow(box, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(box, 0, 0);

    g3k_ui_pane_hdr(box, "DELETE STREAM", "", NULL);

    lv_obj_t *info = lv_obj_create(box);
    lv_obj_remove_flag(info, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(info, LV_PCT(100), 40);
    lv_obj_set_style_bg_color(info, G3K_COL_SURFACE_ALT, 0);
    lv_obj_set_style_bg_opa(info, LV_OPA_COVER, 0);
    lv_obj_set_style_border_side(info, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_color(info, G3K_COL_BORDER, 0);
    lv_obj_set_style_border_width(info, 1, 0);
    lv_obj_set_style_radius(info, 0, 0);
    lv_obj_set_style_pad_hor(info, 16, 0);
    lv_obj_set_style_pad_ver(info, 0, 0);

    const char *nm = ms.name[0] ? ms.name : "Stream";
    char msg[128];
    snprintf(msg, sizeof(msg), "%.24s  %.64s", nm, ms.url);
    lv_obj_t *lbl = lv_label_create(info);
    lv_label_set_text(lbl, msg);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_DOT);
    lv_obj_set_width(lbl, LV_PCT(100));
    lv_obj_set_style_text_font(lbl, f->mono_sm, 0);
    lv_obj_set_style_text_color(lbl, G3K_COL_TEXT_MUTED, 0);
    lv_obj_align(lbl, LV_ALIGN_LEFT_MID, 0, 0);

    s_vdel_list = lv_obj_create(box);
    lv_obj_set_size(s_vdel_list, LV_PCT(100), LV_PCT(100));
    lv_obj_set_flex_grow(s_vdel_list, 1);
    lv_obj_remove_flag(s_vdel_list, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(s_vdel_list, G3K_COL_CTX_BG, 0);
    lv_obj_set_style_bg_opa(s_vdel_list, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_vdel_list, 0, 0);
    lv_obj_set_style_radius(s_vdel_list, 0, 0);
    lv_obj_set_style_pad_all(s_vdel_list, 0, 0);
    lv_obj_set_flex_flow(s_vdel_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_vdel_list, 0, 0);

    render_vdel_rows();
    ui_shell_set_custom_input(vid_del_modal_key_cb, NULL, s_vdel_scrim);
    update_launcher_hints();
}

static bool is_adjustable_act(sub_act_t act)
{
    return act == SUB_ACT_SER_SET_BAUD || act == SUB_ACT_SER_SET_LIVE ||
           act == SUB_ACT_SER_SET_EOL || act == SUB_ACT_SER_SET_BLE_PROF ||
           act == SUB_ACT_SSH_SET_LIVE || act == SUB_ACT_SSH_SET_TERM ||
           act == SUB_ACT_SSH_SET_KA || act == SUB_ACT_SSH_SET_TO ||
           act == SUB_ACT_TEL_SET_LIVE || act == SUB_ACT_TEL_SET_TERM ||
           act == SUB_ACT_TEL_SET_KA || act == SUB_ACT_TEL_SET_TO ||
           act == SUB_ACT_KVM_SET_MOUSE || act == SUB_ACT_KVM_SET_BAUD;
}

static void update_launcher_hints(void)
{
    if (!s_right_list) return;
    int mode = 0; /* 0=left, 1=right_default, 2=right_ssh_host, 3=right_adjust, 4=form_modal, 5=del_modal, 6=pub_modal, 7=right_vid_stream */
    if (s_del_scrim || s_vdel_scrim) {
        mode = 5;
    } else if (s_host_scrim || s_tel_scrim || s_vid_scrim) {
        mode = 4;
    } else if (s_pub_scrim) {
        mode = 6;
    } else if (s_right_focused && s_sub_idx >= 0 && (size_t)s_sub_idx < s_sub_count) {
        sub_act_t act = s_sub_items[s_sub_idx].act;
        if (act == SUB_ACT_SSH_HOST || act == SUB_ACT_TEL_HOST) mode = 2;
        else if (act == SUB_ACT_VID_STREAM)                     mode = 7;
        else if (act == SUB_ACT_TODO_ITEM)                      mode = 8;
        else if (is_adjustable_act(act))                        mode = 3;
        else                                                    mode = 1;
    }
    if (mode == s_last_hint_mode) return;
    s_last_hint_mode = mode;

    if (mode == 5) {
        const g3k_hint_t h[] = {
            { "Up/Down", "Select" },
            { "Enter",   "Confirm" },
            { "Esc",     "Cancel" },
        };
        ui_shell_set_hints(h, sizeof(h) / sizeof(h[0]));
    } else if (mode == 4) {
        const g3k_hint_t h[] = {
            { "Tab",     "Field" },
            { "Enter",   "Save" },
            { "Esc",     "Cancel" },
        };
        ui_shell_set_hints(h, sizeof(h) / sizeof(h[0]));
    } else if (mode == 6) {
        const g3k_hint_t h[] = {
            { "Esc",     "Close" },
        };
        ui_shell_set_hints(h, sizeof(h) / sizeof(h[0]));
    } else if (mode == 2 || mode == 7) {
        const g3k_hint_t h[] = {
            { "Left/Right", "Pane" },
            { "Enter",      mode == 2 ? "Connect" : "Play" },
            { "Space",      "Edit" },
            { "Del",        "Delete" },
            { "Alt+Z",      "Menu" },
        };
        ui_shell_set_hints(h, sizeof(h) / sizeof(h[0]));
    } else if (mode == 8) {
        const g3k_hint_t h[] = {
            { "Left/Right", "Pane" },
            { "Space",      "Done" },
            { "Enter",      "Open" },
            { "Alt+Z",      "Menu" },
        };
        ui_shell_set_hints(h, sizeof(h) / sizeof(h[0]));
    } else if (mode == 3) {
        const g3k_hint_t h[] = {
            { "Left/Right", "Pane" },
            { "[/]",        "Adjust" },
            { "Enter",      "Cycle" },
            { "Alt+Z",      "Menu" },
        };
        ui_shell_set_hints(h, sizeof(h) / sizeof(h[0]));
    } else if (mode == 1) {
        const g3k_hint_t h[] = {
            { "Left/Right", "Pane" },
            { "Enter",      "Open" },
            { "Alt+Z",      "Menu" },
        };
        ui_shell_set_hints(h, sizeof(h) / sizeof(h[0]));
    } else {
        const g3k_hint_t h[] = {
            { "Up/Down",    "Select" },
            { "Left/Right", "Pane" },
            { "Alt+Z",      "Settings" },
        };
        ui_shell_set_hints(h, sizeof(h) / sizeof(h[0]));
    }
}

static bool adjust_sub_item(int idx, int delta)
{
    if (idx < 0 || (size_t)idx >= s_sub_count) return false;
    sub_act_t act = s_sub_items[idx].act;
    bool changed = false;

    g3k_state_lock();
    g3k_sys_settings_t *s = &g3k_state_get()->settings;
    switch (act) {
    case SUB_ACT_SER_SET_BAUD: {
        size_t cnt = sizeof(s_ser_bauds) / sizeof(s_ser_bauds[0]);
        int cur = 4;
        for (size_t i = 0; i < cnt; i++) {
            if (s_ser_bauds[i] == s->serial_baud) { cur = (int)i; break; }
        }
        int nxt = cur + (delta > 0 ? 1 : -1);
        if (nxt < 0) nxt = 0;
        if (nxt >= (int)cnt) nxt = (int)cnt - 1;
        if (nxt != cur) { s->serial_baud = s_ser_bauds[nxt]; changed = true; }
        break;
    }
    case SUB_ACT_SER_SET_LIVE: {
        s->serial_live = !s->serial_live;
        changed = true;
        break;
    }
    case SUB_ACT_SER_SET_EOL: {
        int cur = s->serial_eol <= 3 ? s->serial_eol : 1;
        int nxt = (cur + (delta > 0 ? 1 : -1) + 4) % 4;
        s->serial_eol = (uint8_t)nxt;
        changed = true;
        break;
    }
    case SUB_ACT_SER_SET_BLE_PROF: {
        int cur = ble_prof_idx(s->serial_ble_rx, s->serial_ble_tx);
        int nxt = (cur >= 3) ? 0 : (cur + (delta > 0 ? 1 : -1) + 3) % 3;
        if (nxt == 0) {
            strcpy(s->serial_ble_rx, L_BLE_UUID_FFE1);
            strcpy(s->serial_ble_tx, L_BLE_UUID_FFE1);
        } else if (nxt == 1) {
            strcpy(s->serial_ble_rx, L_BLE_UUID_FFF6);
            strcpy(s->serial_ble_tx, L_BLE_UUID_FFF6);
        } else {
            strcpy(s->serial_ble_rx, L_BLE_UUID_NUS_RX);
            strcpy(s->serial_ble_tx, L_BLE_UUID_NUS_TX);
        }
        hal_bt_serial_set_uuids(s->serial_ble_rx, s->serial_ble_tx);
        changed = true;
        break;
    }
    case SUB_ACT_SSH_SET_LIVE: {
        s->ssh_live = !s->ssh_live;
        changed = true;
        break;
    }
    case SUB_ACT_SSH_SET_TERM: {
        int cur = s->ssh_term_type < 3 ? s->ssh_term_type : 0;
        s->ssh_term_type = (uint8_t)((cur + (delta > 0 ? 1 : -1) + 3) % 3);
        changed = true;
        break;
    }
    case SUB_ACT_SSH_SET_KA: {
        size_t cnt = sizeof(s_ssh_kas) / sizeof(s_ssh_kas[0]);
        int cur = 2;
        for (size_t i = 0; i < cnt; i++) {
            if (s_ssh_kas[i] == s->ssh_keepalive) { cur = (int)i; break; }
        }
        int nxt = cur + (delta > 0 ? 1 : -1);
        if (nxt < 0) nxt = 0;
        if (nxt >= (int)cnt) nxt = (int)cnt - 1;
        if (nxt != cur) { s->ssh_keepalive = s_ssh_kas[nxt]; changed = true; }
        break;
    }
    case SUB_ACT_SSH_SET_TO: {
        size_t cnt = sizeof(s_ssh_tos) / sizeof(s_ssh_tos[0]);
        int cur = 1;
        for (size_t i = 0; i < cnt; i++) {
            if (s_ssh_tos[i] == s->ssh_timeout) { cur = (int)i; break; }
        }
        int nxt = cur + (delta > 0 ? 1 : -1);
        if (nxt < 0) nxt = 0;
        if (nxt >= (int)cnt) nxt = (int)cnt - 1;
        if (nxt != cur) { s->ssh_timeout = s_ssh_tos[nxt]; changed = true; }
        break;
    }
    case SUB_ACT_TEL_SET_LIVE: {
        s->telnet_live = !s->telnet_live;
        changed = true;
        break;
    }
    case SUB_ACT_TEL_SET_TERM: {
        int cur = s->telnet_term_type < 3 ? s->telnet_term_type : 1;
        s->telnet_term_type = (uint8_t)((cur + (delta > 0 ? 1 : -1) + 3) % 3);
        changed = true;
        break;
    }
    case SUB_ACT_TEL_SET_KA: {
        size_t cnt = sizeof(s_ssh_kas) / sizeof(s_ssh_kas[0]);
        int cur = 2;
        for (size_t i = 0; i < cnt; i++) {
            if (s_ssh_kas[i] == s->telnet_keepalive) { cur = (int)i; break; }
        }
        int nxt = cur + (delta > 0 ? 1 : -1);
        if (nxt < 0) nxt = 0;
        if (nxt >= (int)cnt) nxt = (int)cnt - 1;
        if (nxt != cur) { s->telnet_keepalive = s_ssh_kas[nxt]; changed = true; }
        break;
    }
    case SUB_ACT_TEL_SET_TO: {
        size_t cnt = sizeof(s_ssh_tos) / sizeof(s_ssh_tos[0]);
        int cur = 1;
        for (size_t i = 0; i < cnt; i++) {
            if (s_ssh_tos[i] == s->telnet_timeout) { cur = (int)i; break; }
        }
        int nxt = cur + (delta > 0 ? 1 : -1);
        if (nxt < 0) nxt = 0;
        if (nxt >= (int)cnt) nxt = (int)cnt - 1;
        if (nxt != cur) { s->telnet_timeout = s_ssh_tos[nxt]; changed = true; }
        break;
    }
    case SUB_ACT_KVM_SET_MOUSE: {
        app_kvm_set_mouse_abs(!app_kvm_get_mouse_abs());
        changed = true;
        break;
    }
    case SUB_ACT_KVM_SET_BAUD: {
        size_t cnt = sizeof(s_kvm_bauds) / sizeof(s_kvm_bauds[0]);
        int cur = 0;
        uint32_t cur_b = app_kvm_get_baud();
        for (size_t i = 0; i < cnt; i++) {
            if (s_kvm_bauds[i] == cur_b) { cur = (int)i; break; }
        }
        int nxt = (cur + (delta > 0 ? 1 : -1) + (int)cnt) % (int)cnt;
        app_kvm_set_baud(s_kvm_bauds[nxt]);
        changed = true;
        break;
    }
    default:
        break;
    }
    g3k_state_unlock();

    if (changed) {
        g3k_state_save_settings();
        hal_audio_play(HAL_SFX_NAV);
        build_sub_items(current_app_id());
        render_right_pane();
    }
    return changed ||
           act == SUB_ACT_SER_SET_BAUD || act == SUB_ACT_SER_SET_LIVE ||
           act == SUB_ACT_SER_SET_EOL ||
           act == SUB_ACT_SER_SET_BLE_PROF ||
           act == SUB_ACT_SSH_SET_LIVE ||
           act == SUB_ACT_SSH_SET_TERM || act == SUB_ACT_SSH_SET_KA ||
           act == SUB_ACT_SSH_SET_TO ||
           act == SUB_ACT_TEL_SET_LIVE ||
           act == SUB_ACT_TEL_SET_TERM || act == SUB_ACT_TEL_SET_KA ||
           act == SUB_ACT_TEL_SET_TO ||
           act == SUB_ACT_KVM_SET_MOUSE || act == SUB_ACT_KVM_SET_BAUD;
}

static void execute_sub_item(int idx)
{
    if (idx < 0 || (size_t)idx >= s_sub_count) return;
    const sub_item_t *it = &s_sub_items[idx];

    switch (it->act) {
    case SUB_ACT_SER_SET_BAUD:
    case SUB_ACT_SER_SET_LIVE:
    case SUB_ACT_SER_SET_EOL:
    case SUB_ACT_SER_SET_BLE_PROF:
    case SUB_ACT_SSH_SET_LIVE:
    case SUB_ACT_SSH_SET_TERM:
    case SUB_ACT_SSH_SET_KA:
    case SUB_ACT_SSH_SET_TO:
    case SUB_ACT_TEL_SET_LIVE:
    case SUB_ACT_TEL_SET_TERM:
    case SUB_ACT_TEL_SET_KA:
    case SUB_ACT_TEL_SET_TO:
    case SUB_ACT_KVM_SET_MOUSE:
    case SUB_ACT_KVM_SET_BAUD:
        adjust_sub_item(idx, 1);
        return;
    case SUB_ACT_SER_SET_BLE_RX:
        open_edit_modal(EDIT_FIELD_BLE_RX);
        return;
    case SUB_ACT_SER_SET_BLE_TX:
        open_edit_modal(EDIT_FIELD_BLE_TX);
        return;
    case SUB_ACT_SSH_NEW:
        open_ssh_host_modal(-1);
        return;
    case SUB_ACT_SSH_PUBKEY:
        open_ssh_pub_modal();
        return;
    case SUB_ACT_TEL_NEW:
        open_telnet_host_modal(-1);
        return;
    case SUB_ACT_VID_NEW:
        open_vid_stream_modal(-1);
        return;
    default:
        break;
    }

    hal_audio_play(HAL_SFX_CONFIRM);

    switch (it->act) {
    case SUB_ACT_MD_NEW_TABLE:
        app_markdown_set_next_mode(true);
        ui_shell_open_app(G3K_APP_MARKDOWN);
        break;
    case SUB_ACT_MD_NEW_DOC:
        app_markdown_set_next_mode(false);
        ui_shell_open_app(G3K_APP_MARKDOWN);
        break;
    case SUB_ACT_MD_OPEN_FILE:
        ui_shell_open_markdown_file(it->path);
        break;
    case SUB_ACT_SER_USB:
        app_serial_set_next_transport(false);
        ui_shell_open_app(G3K_APP_SERIAL);
        break;
    case SUB_ACT_SER_BLE:
        app_serial_set_next_transport(true);
        ui_shell_open_app(G3K_APP_SERIAL);
        break;
    case SUB_ACT_MD_OPEN_DIR:
    case SUB_ACT_SER_LOGS:
    case SUB_ACT_UVC_DCIM:
    case SUB_ACT_FILES_DIR:
        app_files_set_next_dir(it->path);
        ui_shell_open_app(G3K_APP_FILES);
        break;
    case SUB_ACT_SSH_HOST:
        app_ssh_set_next_launch(it->param);
        ui_shell_open_app(G3K_APP_SSH);
        break;
    case SUB_ACT_TEL_HOST:
        app_telnet_set_next_launch(it->param);
        ui_shell_open_app(G3K_APP_TELNET);
        break;
    case SUB_ACT_UVC_START:
        ui_shell_open_app(G3K_APP_UVC);
        break;
    case SUB_ACT_VID_STREAM:
        app_video_set_next_launch(it->param);
        ui_shell_open_app(G3K_APP_VIDEO);
        break;
    case SUB_ACT_KVM_START:
        ui_shell_open_app(G3K_APP_KVM);
        break;
    case SUB_ACT_TODO_ITEM:
    case SUB_ACT_TODO_OPEN:
        ui_shell_open_app(G3K_APP_TODO);
        break;
    case SUB_ACT_TODO_SYNC:
        g3k_caldav_sync_tasks_async();
        break;
    case SUB_ACT_UTIL_DICT:
        ui_shell_open_app(G3K_APP_DICT);
        break;
    case SUB_ACT_UTIL_CALC:
        ui_shell_open_app(G3K_APP_CALC);
        break;
    case SUB_ACT_UTIL_WEATHER:
        ui_shell_open_app(G3K_APP_WEATHER);
        break;
    case SUB_ACT_UTIL_CALENDAR:
        ui_shell_open_app(G3K_APP_CALENDAR);
        break;
    case SUB_ACT_UTIL_NETDIAG:
        ui_shell_open_app(G3K_APP_NETDIAG);
        break;
    case SUB_ACT_UTIL_TIMER:
        ui_shell_open_app(G3K_APP_TIMER);
        break;
    case SUB_ACT_UTIL_ALARM:
        ui_shell_open_app(G3K_APP_ALARM);
        break;
    case SUB_ACT_UTIL_WORLDCLOCK:
        ui_shell_open_app(G3K_APP_WORLDCLOCK);
        break;
    case SUB_ACT_ELF_LAUNCH:
        if (it->path[0]) {
            ui_shell_open_elf_app(it->path);
        }
        break;
    case SUB_ACT_ELF_REFRESH:
        build_sub_items(G3K_APP_ELF_APPS);
        render_right_pane();
        break;
    default:
        break;
    }
}

static void on_sub_click(lv_event_t *e)
{
    s_restore_recent = -1;
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    s_right_focused = true;
    s_sub_idx = idx;
    execute_sub_item(idx);
}

/* The list uses flex order. Keep rows and headers for the next category. */
static lv_obj_t *s_empty_hint;
static int s_drawn_left = -1;
static int s_drawn_right = -1;

static void set_label(lv_obj_t *label, const char *text)
{
    if (strcmp(lv_label_get_text(label), text)) lv_label_set_text(label, text);
}

static void place_child(lv_obj_t *obj, int index)
{
    if (lv_obj_get_index(obj) != index) lv_obj_move_to_index(obj, index);
    lv_obj_set_hidden(obj, false);
}

static lv_obj_t *create_caption(bool header)
{
    const g3k_fonts_t *f = g3k_fonts_get();
    lv_obj_t *h = lv_obj_create(s_right_list);
    lv_obj_remove_flag(h, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(h, LV_PCT(100), header ? RIGHT_SEC_HDR_H : RIGHT_ROW_H);
    lv_obj_set_style_bg_color(h, header ? G3K_COL_SURFACE_ALT : G3K_COL_SURFACE, 0);
    lv_obj_set_style_bg_opa(h, LV_OPA_COVER, 0);
    lv_obj_set_style_border_side(h, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_color(h, G3K_COL_BORDER, 0);
    lv_obj_set_style_border_width(h, 1, 0);
    lv_obj_set_style_radius(h, 0, 0);
    lv_obj_set_style_pad_hor(h, 16, 0);
    lv_obj_set_style_pad_ver(h, 0, 0);

    lv_obj_t *lbl = lv_label_create(h);
    lv_obj_set_style_text_font(lbl, header ? f->ui_xs : f->mono_sm, 0);
    lv_obj_set_style_text_color(lbl, header ? G3K_COL_TEXT_MUTED : G3K_COL_TEXT_DIM, 0);
    lv_obj_align(lbl, LV_ALIGN_LEFT_MID, 0, 0);
    return h;
}

static int add_section_hdr(int index, const char *title)
{
    if (s_sec_hdr_cnt >= MAX_SEC_HDRS) return -1;
    int idx = (int)s_sec_hdr_cnt++;
    sec_hdr_t *hdr = &s_sec_hdrs[idx];
    if (!hdr->obj) hdr->obj = create_caption(true);
    place_child(hdr->obj, index);
    set_label(lv_obj_get_child(hdr->obj, 0), title);
    snprintf(hdr->title, sizeof(hdr->title), "%s", title);
    return idx;
}

static void update_sticky_hdr(void)
{
    if (!s_right_list || !s_sticky_hdr || !s_sticky_lbl) return;
    if (s_sec_hdr_cnt == 0) {
        lv_obj_add_flag(s_sticky_hdr, LV_OBJ_FLAG_HIDDEN);
        return;
    }

    int32_t sy = lv_obj_get_scroll_y(s_right_list);
    if (sy <= 0) {
        lv_obj_add_flag(s_sticky_hdr, LV_OBJ_FLAG_HIDDEN);
        return;
    }

    int active = -1;
    for (size_t k = 0; k < s_sec_hdr_cnt; k++) {
        if (!s_sec_hdrs[k].obj) continue;
        int32_t hy = lv_obj_get_y(s_sec_hdrs[k].obj);
        if (hy <= sy) {
            active = (int)k;
        } else {
            break;
        }
    }

    if (active < 0) {
        lv_obj_add_flag(s_sticky_hdr, LV_OBJ_FLAG_HIDDEN);
        return;
    }

    int32_t sticky_y = 0;
    if ((size_t)(active + 1) < s_sec_hdr_cnt && s_sec_hdrs[active + 1].obj) {
        int32_t next_top = lv_obj_get_y(s_sec_hdrs[active + 1].obj) - sy;
        if (next_top < RIGHT_SEC_HDR_H) {
            sticky_y = next_top - RIGHT_SEC_HDR_H;
        }
    }

    if (strcmp(lv_label_get_text(s_sticky_lbl), s_sec_hdrs[active].title) != 0) {
        lv_label_set_text(s_sticky_lbl, s_sec_hdrs[active].title);
    }
    lv_obj_set_y(s_sticky_hdr, sticky_y);
    lv_obj_remove_flag(s_sticky_hdr, LV_OBJ_FLAG_HIDDEN);
}

static void on_right_list_scroll(lv_event_t *e)
{
    (void)e;
    update_sticky_hdr();
}

static void scroll_sub_row_into_view(int idx)
{
    if (!s_right_list || idx < 0 || (size_t)idx >= s_sub_count || !s_sub_rows[idx]) return;
    lv_obj_update_layout(s_right_list);

    int32_t vp_h = lv_obj_get_height(s_right_list);
    if (vp_h <= 0) return;

    int32_t sy = lv_obj_get_scroll_y(s_right_list);
    int32_t ry = lv_obj_get_y(s_sub_rows[idx]);
    int32_t rh = lv_obj_get_height(s_sub_rows[idx]);
    int32_t target_sy = sy;

    if (idx == 0) {
        /* First item in list: bring top section header cleanly back into view */
        target_sy = 0;
    } else if (s_sub_is_first[idx] && s_sub_sec_idx[idx] >= 0 &&
               (size_t)s_sub_sec_idx[idx] < s_sec_hdr_cnt &&
               s_sec_hdrs[s_sub_sec_idx[idx]].obj) {
        /* First item of a section: show its header + row together without clipping */
        int32_t hy = lv_obj_get_y(s_sec_hdrs[s_sub_sec_idx[idx]].obj);
        if (hy < sy) {
            target_sy = hy;
        } else if (ry + rh > sy + vp_h) {
            target_sy = ry + rh - vp_h;
        }
    } else {
        /* Non-first item: reserve top RIGHT_SEC_HDR_H px for the sticky header */
        int32_t top_guard = (s_sub_sec_idx[idx] >= 0) ? RIGHT_SEC_HDR_H : 0;
        if (ry < sy + top_guard) {
            target_sy = ry - top_guard;
        } else if (ry + rh > sy + vp_h) {
            target_sy = ry + rh - vp_h;
        }
    }

    if (target_sy < 0) target_sy = 0;
    if (target_sy != sy) {
        lv_obj_scroll_to_y(s_right_list, target_sy, LV_ANIM_OFF);
    }
    update_sticky_hdr();
}

static void create_sub_row(size_t i)
{
    const g3k_fonts_t *f = g3k_fonts_get();
    lv_group_t *grp = hal_input_get_group();
    lv_obj_t *row = lv_button_create(s_right_list);
    lv_obj_set_size(row, LV_PCT(100), RIGHT_ROW_H);
    lv_obj_set_style_bg_color(row, G3K_COL_FOCUS_BG, LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
    lv_obj_set_style_border_side(row, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_color(row, G3K_COL_BORDER, 0);
    lv_obj_set_style_border_width(row, 1, 0);
    lv_obj_set_style_radius(row, 0, 0);
    lv_obj_set_style_shadow_width(row, 0, 0);
    lv_obj_set_style_pad_hor(row, 18, 0);
    lv_obj_set_style_pad_ver(row, 0, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_add_event_cb(row, on_sub_click, LV_EVENT_CLICKED, (void *)(intptr_t)i);
    if (grp) lv_group_remove_obj(row);

    lv_obj_t *rl = lv_obj_create(row);
    lv_obj_remove_flag(rl, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(rl, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(rl, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_grow(rl, 1);
    lv_obj_set_style_bg_opa(rl, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(rl, 0, 0);
    lv_obj_set_style_pad_all(rl, 0, 0);
    lv_obj_set_flex_flow(rl, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(rl, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(rl, 14, 0);

    s_sub_rows[i] = row;
    s_sub_keys[i] = lv_label_create(rl);
    lv_obj_set_width(s_sub_keys[i], 20);
    lv_obj_set_style_text_align(s_sub_keys[i], LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s_sub_keys[i], f->mono_sm, 0);

    s_sub_lbls[i] = lv_label_create(rl);
    lv_label_set_long_mode(s_sub_lbls[i], LV_LABEL_LONG_CLIP);
    lv_obj_set_flex_grow(s_sub_lbls[i], 1);

    s_sub_rights[i] = lv_label_create(row);
    lv_obj_set_style_text_font(s_sub_rights[i], f->mono_sm, 0);
}

static void style_sub_row(int i)
{
    if (i < 0 || (size_t)i >= s_sub_count) return;
    const g3k_fonts_t *f = g3k_fonts_get();
    bool foc = s_right_focused && i == s_sub_idx;
    bool pending = s_sub_items[i].act == SUB_ACT_TODO_ITEM && s_sub_items[i].param != 0;
    lv_obj_set_style_bg_color(s_sub_rows[i], foc ? G3K_COL_FOCUS_BG : G3K_COL_SURFACE, 0);
    lv_obj_set_style_text_color(s_sub_keys[i], foc ? G3K_COL_FOCUS_MUTED :
                                (s_right_focused ? G3K_COL_TEXT_MUTED : G3K_COL_TEXT_DIM), 0);
    lv_obj_set_style_text_font(s_sub_lbls[i], foc ? f->ui_bold_sm : f->ui_sm, 0);
    lv_obj_set_style_text_color(s_sub_lbls[i], foc ? (pending ? G3K_COL_FOCUS_MUTED : G3K_COL_FOCUS_FG) :
                                (pending ? G3K_COL_TEXT_DIM : G3K_COL_TEXT), 0);
    lv_obj_set_style_text_color(s_sub_rights[i], foc ? G3K_COL_FOCUS_MUTED :
                                (pending ? G3K_COL_TEXT_DIM : G3K_COL_TEXT_MUTED), 0);
}

static void update_right_selection(void)
{
    int next = s_right_focused ? s_sub_idx : -1;
    if ((s_drawn_right < 0) != (next < 0)) {
        /* All shortcut colors change when focus crosses panes. */
        for (size_t i = 0; i < s_sub_count; i++) {
            lv_obj_set_style_text_color(s_sub_keys[i],
                s_right_focused ? G3K_COL_TEXT_MUTED : G3K_COL_TEXT_DIM, 0);
        }
    }
    if (s_drawn_right != next) {
        style_sub_row(s_drawn_right);
        style_sub_row(next);
        s_drawn_right = next;
    }
    if (next >= 0) scroll_sub_row_into_view(next);
    else update_sticky_hdr();
    update_launcher_hints();
}

static void render_right_pane(void)
{
    if (!s_right_list) return;
    s_sec_hdr_cnt = 0;
    lv_obj_scroll_to_y(s_right_list, 0, LV_ANIM_OFF);
    int pos = 0;
    g3k_app_id_t id = current_app_id();
    const char *section = NULL, *hint = NULL;
    if (id == G3K_APP_MARKDOWN && (!s_recent || !s_recent->count)) {
        section = "RECENT";
        hint = s_recent_loading ? "Loading recent files..." : "No recent files";
    } else if ((id == G3K_APP_SSH && !s_ssh_has_hosts) || (id == G3K_APP_TELNET && !s_tel_has_hosts)) {
        section = "HOSTS";
        hint = "No saved hosts";
    } else if (id == G3K_APP_TODO && !s_todo_has_items) {
        section = s_todo_sec_hdr;
        hint = g3k_caldav_is_busy() ? "Syncing..." : "No active tasks";
    } else if (id == G3K_APP_ELF_APPS && !s_elf_has_apps) {
        section = "INSTALLED";
        hint = "No ELF apps";
    }
    if (hint) {
        add_section_hdr(pos++, section);
        if (!s_empty_hint) s_empty_hint = create_caption(false);
        place_child(s_empty_hint, pos++);
        set_label(lv_obj_get_child(s_empty_hint, 0), hint);
    } else if (s_empty_hint) {
        lv_obj_set_hidden(s_empty_hint, true);
    }

    const char *prev_sec = NULL;
    int cur_sec_idx = -1;
    for (size_t i = 0; i < s_sub_count; i++) {
        const sub_item_t *it = &s_sub_items[i];
        const char *sec = it->section;
        bool is_first_in_sec = false;
        if (sec && (!prev_sec || strcmp(sec, prev_sec) != 0)) {
            cur_sec_idx = add_section_hdr(pos++, sec);
            prev_sec = sec;
            is_first_in_sec = true;
        }
        s_sub_sec_idx[i]  = (int8_t)cur_sec_idx;
        s_sub_is_first[i] = is_first_in_sec;
        if (!s_sub_rows[i]) create_sub_row(i);
        place_child(s_sub_rows[i], pos++);
        char key[2] = { it->shortcut ? it->shortcut : ' ', 0 };
        set_label(s_sub_keys[i], key);
        set_label(s_sub_lbls[i], it->label);
        set_label(s_sub_rights[i], it->right);
        lv_obj_set_hidden(s_sub_rights[i], !it->right[0]);
        style_sub_row(i);
    }
    for (size_t i = s_sub_count; i < MAX_SUB_ITEMS && s_sub_rows[i]; i++)
        lv_obj_set_hidden(s_sub_rows[i], true);
    for (size_t i = s_sec_hdr_cnt; i < MAX_SEC_HDRS && s_sec_hdrs[i].obj; i++)
        lv_obj_set_hidden(s_sec_hdrs[i].obj, true);
    s_drawn_right = s_right_focused ? s_sub_idx : -1;
    update_right_selection();
}

static void style_left_row(int i)
{
    if (i < 0 || (size_t)i >= s_vis_count) return;
    const g3k_fonts_t *f = g3k_fonts_get();
    bool is_cur = i == s_sel;
    bool foc    = is_cur && !s_right_focused;
    bool sel    = is_cur && s_right_focused;

    lv_obj_set_style_bg_color(s_rows[i], foc ? G3K_COL_FOCUS_BG : (sel ? G3K_COL_SEL_BG : G3K_COL_SURFACE), 0);
    lv_obj_set_style_text_color(s_keys[i], foc ? G3K_COL_FOCUS_MUTED : G3K_COL_TEXT_DIM, 0);
    lv_obj_set_style_text_color(s_titles[i], foc ? G3K_COL_FOCUS_FG : G3K_COL_TEXT, 0);
    lv_obj_set_style_text_font(s_titles[i], foc ? f->ui_bold_md : f->ui_md, 0);
}

static void update_left_selection(void)
{
    if (s_drawn_left != s_sel) style_left_row(s_drawn_left);
    style_left_row(s_sel);
    s_drawn_left = s_sel;
}

static recent_list_t *scan_recent_notes(void)
{
    recent_list_t *list = calloc(1, sizeof(*list));
    if (!list) return NULL;
    DIR *dir = opendir(G3K_DIR_NOTES);
    if (!dir) return list;

    /* Keep only the newest nine of the same 64-file scan window. */
    struct dirent *ent;
    for (int n = 0; n < 64 && (ent = readdir(dir)); ) {
        if (ent->d_name[0] == '.') continue;
        recent_file_t file = {0};
        int len = snprintf(file.full, sizeof(file.full), "%s/%s", G3K_DIR_NOTES, ent->d_name);
        if (len < 0 || (size_t)len >= sizeof(file.full)) continue;
        struct stat st;
        if (stat(file.full, &st) != 0 || !S_ISREG(st.st_mode)) continue;
        n++;
        file.mtime = st.st_mtime;
        snprintf(file.name, sizeof(file.name), "%.63s", ent->d_name);
        size_t i = 0;
        while (i < list->count && cmp_recent_desc(&file, &list->files[i]) >= 0) i++;
        if (i >= 9) continue;
        if (list->count < 9) list->count++;
        memmove(&list->files[i + 1], &list->files[i], (list->count - i - 1) * sizeof(file));
        list->files[i] = file;
    }
    closedir(dir);
    return list;
}

static void recent_worker(void *arg)
{
    recent_list_t *list = scan_recent_notes();
    bsp_display_lock(0);
    if ((uintptr_t)arg == s_recent_generation) {
        s_recent_loading = false;
        s_recent = list;
        s_recent_dirty = true;
        if (s_launcher_tmr) lv_timer_ready(s_launcher_tmr);
    } else {
        free(list);
    }
    bsp_display_unlock();
    vTaskDeleteWithCaps(NULL);
}

static void on_left_click(lv_event_t *e)
{
    s_restore_recent = -1;
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    if (idx < 0 || (size_t)idx >= s_vis_count) return;
    hal_audio_play(HAL_SFX_NAV);
    s_sel = idx;
    s_right_focused = false;
    s_sub_idx = 0;
    build_sub_items(current_app_id());
    update_left_selection();
    render_right_pane();
}

static bool move_ssh_host(int idx, int delta)
{
    bool moved = false;
    int dst = idx + delta;
    g3k_state_lock();
    g3k_state_t *st = g3k_state_get();
    if (idx >= 0 && dst >= 0 &&
        (size_t)idx < st->ssh_host_count && (size_t)dst < st->ssh_host_count) {
        g3k_ssh_host_t tmp = st->ssh_hosts[idx];
        st->ssh_hosts[idx] = st->ssh_hosts[dst];
        st->ssh_hosts[dst] = tmp;
        moved = true;
    }
    g3k_state_unlock();
    if (moved) {
        g3k_state_save_ssh();
        s_sub_idx += delta;
        build_sub_items(G3K_APP_SSH);
        render_right_pane();
        hal_audio_play(HAL_SFX_NAV);
    }
    return moved;
}

static bool move_telnet_host(int idx, int delta)
{
    bool moved = false;
    int dst = idx + delta;
    g3k_state_lock();
    g3k_state_t *st = g3k_state_get();
    if (idx >= 0 && dst >= 0 &&
        (size_t)idx < st->telnet_host_count && (size_t)dst < st->telnet_host_count) {
        g3k_telnet_host_t tmp = st->telnet_hosts[idx];
        st->telnet_hosts[idx] = st->telnet_hosts[dst];
        st->telnet_hosts[dst] = tmp;
        moved = true;
    }
    g3k_state_unlock();
    if (moved) {
        g3k_state_save_telnet();
        s_sub_idx += delta;
        build_sub_items(G3K_APP_TELNET);
        render_right_pane();
        hal_audio_play(HAL_SFX_NAV);
    }
    return moved;
}

static bool move_vid_stream(int idx, int delta)
{
    bool moved = false;
    int dst = idx + delta;
    g3k_state_lock();
    g3k_state_t *st = g3k_state_get();
    if (idx >= 0 && dst >= 0 &&
        (size_t)idx < st->stream_count && (size_t)dst < st->stream_count) {
        g3k_media_stream_t tmp = st->streams[idx];
        st->streams[idx] = st->streams[dst];
        st->streams[dst] = tmp;
        moved = true;
    }
    g3k_state_unlock();
    if (moved) {
        g3k_state_save_streams();
        s_sub_idx += delta;
        build_sub_items(G3K_APP_VIDEO);
        render_right_pane();
        hal_audio_play(HAL_SFX_NAV);
    }
    return moved;
}

static void ctx_ssh_edit_host(void *ud)
{
    open_ssh_host_modal((int)(intptr_t)ud);
}

static void ctx_ssh_del_host(void *ud)
{
    open_ssh_del_modal((int)(intptr_t)ud);
}

static void ctx_ssh_move_up(void *ud)   { move_ssh_host((int)(intptr_t)ud, -1); }
static void ctx_ssh_move_down(void *ud) { move_ssh_host((int)(intptr_t)ud, +1); }

static void ctx_tel_edit_host(void *ud) { open_telnet_host_modal((int)(intptr_t)ud); }
static void ctx_tel_del_host(void *ud)  { open_telnet_del_modal((int)(intptr_t)ud); }
static void ctx_tel_move_up(void *ud)   { move_telnet_host((int)(intptr_t)ud, -1); }
static void ctx_tel_move_down(void *ud) { move_telnet_host((int)(intptr_t)ud, +1); }

static void ctx_vid_edit_stream(void *ud)
{
    open_vid_stream_modal((int)(intptr_t)ud);
}

static void ctx_vid_del_stream(void *ud)
{
    open_vid_del_modal((int)(intptr_t)ud);
}

static void ctx_vid_move_up(void *ud)   { move_vid_stream((int)(intptr_t)ud, -1); }
static void ctx_vid_move_down(void *ud) { move_vid_stream((int)(intptr_t)ud, +1); }

static void open_home_ctx(void)
{
    if (s_right_focused && s_sub_idx >= 0 && (size_t)s_sub_idx < s_sub_count) {
        sub_act_t act = s_sub_items[s_sub_idx].act;
        void *idx_p = (void *)(intptr_t)s_sub_items[s_sub_idx].param;
        if (act == SUB_ACT_SSH_HOST) {
            const g3k_ctx_item_t items[] = {
                { "Edit Host",   "Space",  ctx_ssh_edit_host, idx_p, NULL },
                { "Move Up",     "Ctrl+[", ctx_ssh_move_up,   idx_p, NULL },
                { "Move Down",   "Ctrl+]", ctx_ssh_move_down, idx_p, NULL },
                { "Delete Host", "Del",    ctx_ssh_del_host,  idx_p, NULL },
            };
            ui_shell_open_ctx("HOST", items, 4);
            return;
        }
        if (act == SUB_ACT_TEL_HOST) {
            const g3k_ctx_item_t items[] = {
                { "Edit Host",   "Space",  ctx_tel_edit_host, idx_p, NULL },
                { "Move Up",     "Ctrl+[", ctx_tel_move_up,   idx_p, NULL },
                { "Move Down",   "Ctrl+]", ctx_tel_move_down, idx_p, NULL },
                { "Delete Host", "Del",    ctx_tel_del_host,  idx_p, NULL },
            };
            ui_shell_open_ctx("TELNET HOST", items, 4);
            return;
        }
        if (act == SUB_ACT_VID_STREAM) {
            const g3k_ctx_item_t items[] = {
                { "Edit Stream",   "Space",  ctx_vid_edit_stream, idx_p, NULL },
                { "Move Up",       "Ctrl+[", ctx_vid_move_up,     idx_p, NULL },
                { "Move Down",     "Ctrl+]", ctx_vid_move_down,   idx_p, NULL },
                { "Delete Stream", "Del",    ctx_vid_del_stream,  idx_p, NULL },
            };
            ui_shell_open_ctx("STREAM", items, 4);
            return;
        }
    }
    ui_shell_open_settings();
}

static bool launcher_key_cb(uint32_t lv_key, uint8_t mod, uint8_t hid, void *ctx)
{
    s_restore_recent = -1;
    (void)ctx;

    if (s_edit_scrim || s_host_scrim || s_tel_scrim || s_del_scrim || s_pub_scrim || s_vid_scrim || s_vdel_scrim) {
        return true;
    }

    if (HAL_IS_MENU_KEY(lv_key, mod, hid)) {
        open_home_ctx();
        return true;
    }

    if (!s_right_focused) {
        /* Left pane: positional 1..9, 0 selects the visible menu slot & hands focus right */
        int target = launcher_key_to_slot(lv_key);
        if (target >= 0) {
            s_sel = target;
            s_sub_idx = 0;
            build_sub_items(current_app_id());
            s_right_focused = (s_sub_count > 0);
            hal_audio_play(HAL_SFX_NAV);
            update_left_selection();
            render_right_pane();
            return true;
        }

        if (lv_key == LV_KEY_ESC) {
            if (s_vis_count > 0 && s_sel != 0) {
                s_sel = 0;
                s_sub_idx = 0;
                hal_audio_play(HAL_SFX_BACK);
                build_sub_items(current_app_id());
                update_left_selection();
                render_right_pane();
            }
            return true;
        }
        if (lv_key == LV_KEY_DOWN && s_vis_count > 0) {
            s_sel = (s_sel + 1) % (int)s_vis_count;
            s_sub_idx = 0;
            hal_audio_play(HAL_SFX_NAV);
            build_sub_items(current_app_id());
            update_left_selection();
            render_right_pane();
            return true;
        }
        if (lv_key == LV_KEY_UP && s_vis_count > 0) {
            s_sel = (s_sel - 1 + (int)s_vis_count) % (int)s_vis_count;
            s_sub_idx = 0;
            hal_audio_play(HAL_SFX_NAV);
            build_sub_items(current_app_id());
            update_left_selection();
            render_right_pane();
            return true;
        }
        if ((lv_key == LV_KEY_RIGHT || lv_key == LV_KEY_ENTER) && s_sub_count > 0) {
            s_right_focused = true;
            s_sub_idx = 0;
            hal_audio_play(HAL_SFX_NAV);
            update_left_selection();
            update_right_selection();
            return true;
        }
        if (lv_key == LV_KEY_ENTER && s_vis_count > 0) {
            hal_audio_play(HAL_SFX_CONFIRM);
            ui_shell_open_app(current_app_id());
            return true;
        }
    } else {
        if (lv_key == LV_KEY_LEFT || lv_key == LV_KEY_ESC || lv_key == LV_KEY_BACKSPACE) {
            s_right_focused = false;
            hal_audio_play(HAL_SFX_BACK);
            update_left_selection();
            update_right_selection();
            return true;
        }
        if (lv_key == LV_KEY_DOWN && s_sub_count > 0) {
            s_sub_idx = (s_sub_idx + 1) % (int)s_sub_count;
            hal_audio_play(HAL_SFX_NAV);
            update_right_selection();
            return true;
        }
        if (lv_key == LV_KEY_UP && s_sub_count > 0) {
            s_sub_idx = (s_sub_idx - 1 + (int)s_sub_count) % (int)s_sub_count;
            hal_audio_play(HAL_SFX_NAV);
            update_right_selection();
            return true;
        }
        bool ctrl = (mod & (HAL_MOD_LCTRL | HAL_MOD_RCTRL)) != 0;
        if (s_sub_idx >= 0 && (size_t)s_sub_idx < s_sub_count) {
            sub_act_t act = s_sub_items[s_sub_idx].act;
            int param = s_sub_items[s_sub_idx].param;
            if (act == SUB_ACT_SSH_HOST) {
                if (ctrl && (lv_key == '[' || hid == 0x2F)) { move_ssh_host(param, -1); return true; }
                if (ctrl && (lv_key == ']' || hid == 0x30)) { move_ssh_host(param, +1); return true; }
                if (lv_key == LV_KEY_DEL) { open_ssh_del_modal(param); return true; }
                if (lv_key == ' ' || lv_key == 0x05) { open_ssh_host_modal(param); return true; }
            } else if (act == SUB_ACT_TEL_HOST) {
                if (ctrl && (lv_key == '[' || hid == 0x2F)) { move_telnet_host(param, -1); return true; }
                if (ctrl && (lv_key == ']' || hid == 0x30)) { move_telnet_host(param, +1); return true; }
                if (lv_key == LV_KEY_DEL) { open_telnet_del_modal(param); return true; }
                if (lv_key == ' ' || lv_key == 0x05) { open_telnet_host_modal(param); return true; }
            } else if (act == SUB_ACT_VID_STREAM) {
                if (ctrl && (lv_key == '[' || hid == 0x2F)) { move_vid_stream(param, -1); return true; }
                if (ctrl && (lv_key == ']' || hid == 0x30)) { move_vid_stream(param, +1); return true; }
                if (lv_key == LV_KEY_DEL) { open_vid_del_modal(param); return true; }
                if (lv_key == ' ' || lv_key == 0x05) { open_vid_stream_modal(param); return true; }
            } else if (act == SUB_ACT_TODO_ITEM) {
                if (lv_key == ' ' && s_sub_items[s_sub_idx].path[0] &&
                    !g3k_caldav_is_task_pending(s_sub_items[s_sub_idx].path)) {
                    if (g3k_caldav_toggle_task_async(s_sub_items[s_sub_idx].path) == ESP_OK) {
                        hal_audio_play(HAL_SFX_CONFIRM);
                    } else {
                        hal_audio_play(HAL_SFX_ERROR);
                    }
                    return true;
                }
            }
        }
        if (!ctrl && lv_key == '[') {
            if (adjust_sub_item(s_sub_idx, -1)) return true;
        }
        if (!ctrl && lv_key == ']') {
            if (adjust_sub_item(s_sub_idx, 1)) return true;
        }
        if (lv_key == LV_KEY_ENTER) {
            execute_sub_item(s_sub_idx);
            return true;
        }

        /* Right-pane direct shortcut keys: q..o for hosts/streams/recent, N for New, 1..9/0 for actions */
        if (!ctrl && lv_key >= 0x20 && lv_key <= 0x7E) {
            char ch = (char)tolower((int)lv_key);
            for (size_t i = 0; i < s_sub_count; i++) {
                if (s_sub_items[i].shortcut && tolower((unsigned char)s_sub_items[i].shortcut) == ch) {
                    s_sub_idx = (int)i;
                    execute_sub_item((int)i);
                    return true;
                }
            }
        }
    }
    return false;
}

static void launcher_poll_cb(lv_timer_t *t)
{
    (void)t;
    if (!s_right_list || s_vis_count == 0 || s_sel < 0 || (size_t)s_sel >= s_vis_count) return;
    if (current_app_id() == G3K_APP_MARKDOWN && s_recent_dirty) {
        /* Never change the action under a finger between press and release. */
        for (size_t i = 0; i < s_sub_count; i++)
            if (lv_obj_is_pressed(s_sub_rows[i])) return;

        s_recent_dirty = false;
        if (s_recent && s_recent->count) {
            /* Keep a newly focused FILE action selected as RECENT rows appear above it. */
            if (s_right_focused) {
                if (s_restore_recent >= 0 && (size_t)s_restore_recent < s_recent->count)
                    s_sub_idx = s_restore_recent;
                else
                    s_sub_idx += (int)s_recent->count;
            }
            build_sub_items(G3K_APP_MARKDOWN);
        }
        s_restore_recent = -1;
        render_right_pane();
    }
    if (current_app_id() != G3K_APP_TODO) return;
    uint32_t g = g3k_caldav_generation();
    if (g != s_todo_gen) {
        s_todo_gen = g;
        s_todo_poll_rebuild = true;
        build_sub_items(G3K_APP_TODO);
        s_todo_poll_rebuild = false;
        render_right_pane();
    }
}

void ui_launcher_create(lv_obj_t *parent)
{
    const g3k_fonts_t *f = g3k_fonts_get();
    lv_group_t *grp = hal_input_get_group();
    s_last_hint_mode = -1;
    build_visible_items();
    if (s_sel < 0 || (size_t)s_sel >= s_vis_count) s_sel = 0;

    lv_obj_t *split = g3k_ui_pane(parent, G3K_COL_BG);
    lv_obj_set_size(split, LV_PCT(100), LV_PCT(100));
    lv_obj_remove_flag(split, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(split, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(split, 0, 0);

    /* ---------- Left Column: Main Menu (440px, dynamic visible slots) ---------- */
    lv_obj_t *left = g3k_ui_pane(split, G3K_COL_SURFACE);
    lv_obj_set_size(left, 440, LV_PCT(100));
    lv_obj_remove_flag(left, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_border_side(left, LV_BORDER_SIDE_RIGHT, 0);
    lv_obj_set_style_border_color(left, G3K_COL_BORDER, 0);
    lv_obj_set_style_border_width(left, 1, 0);
    lv_obj_set_flex_flow(left, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(left, 0, 0);

    lv_obj_t *menu = g3k_ui_pane(left, G3K_COL_SURFACE);
    lv_obj_set_size(menu, LV_PCT(100), LV_PCT(100));
    lv_obj_set_flex_grow(menu, 1);
    lv_obj_remove_flag(menu, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(menu, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(menu, 0, 0);

    for (size_t i = 0; i < s_vis_count; i++) {
        const launcher_item_t *it = &s_vis_items[i];

        if (it->id == G3K_APP_SETTINGS) {
            lv_obj_t *sp = lv_obj_create(menu);
            lv_obj_remove_flag(sp, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_set_size(sp, LV_PCT(100), 1);
            lv_obj_set_flex_grow(sp, 1);
            lv_obj_set_style_bg_opa(sp, LV_OPA_TRANSP, 0);
            lv_obj_set_style_border_width(sp, 0, 0);
            lv_obj_set_style_pad_all(sp, 0, 0);
        }

        lv_obj_t *row = lv_button_create(menu);
        lv_obj_set_size(row, LV_PCT(100), RIGHT_ROW_H);
        lv_obj_set_style_bg_color(row, G3K_COL_SURFACE, 0);
        lv_obj_set_style_bg_color(row, G3K_COL_FOCUS_BG, LV_STATE_PRESSED);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
        lv_obj_set_style_border_side(row, it->id == G3K_APP_SETTINGS ? LV_BORDER_SIDE_TOP : LV_BORDER_SIDE_BOTTOM, 0);
        lv_obj_set_style_border_color(row, G3K_COL_BORDER, 0);
        lv_obj_set_style_border_width(row, 1, 0);
        lv_obj_set_style_radius(row, 0, 0);
        lv_obj_set_style_shadow_width(row, 0, 0);
        lv_obj_set_style_pad_hor(row, 20, 0);
        lv_obj_set_style_pad_ver(row, 0, 0);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_add_event_cb(row, on_left_click, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        if (grp) lv_group_remove_obj(row);

        lv_obj_t *rl = lv_obj_create(row);
        lv_obj_remove_flag(rl, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(rl, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_size(rl, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
        lv_obj_set_style_bg_opa(rl, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(rl, 0, 0);
        lv_obj_set_style_pad_all(rl, 0, 0);
        lv_obj_set_flex_flow(rl, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(rl, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(rl, 16, 0);

        char kbuf[2] = { launcher_slot_key(i), '\0' };
        lv_obj_t *key = lv_label_create(rl);
        lv_label_set_text(key, kbuf);
        lv_obj_set_width(key, 18);
        lv_obj_set_style_text_align(key, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_font(key, f->mono_md, 0);
        lv_obj_set_style_text_color(key, G3K_COL_TEXT_DIM, 0);

        lv_obj_t *title = lv_label_create(rl);
        lv_label_set_text(title, it->title);
        lv_obj_set_style_text_font(title, f->ui_md, 0);
        lv_obj_set_style_text_color(title, G3K_COL_TEXT, 0);

        s_rows[i]   = row;
        s_keys[i]   = key;
        s_titles[i] = title;
    }

    /* ---------- Right Column: Direct Actions / Items (with Sticky Section Header) ---------- */
    s_right_wrap = g3k_ui_pane(split, G3K_COL_BG);
    lv_obj_set_flex_grow(s_right_wrap, 1);
    lv_obj_set_height(s_right_wrap, LV_PCT(100));
    lv_obj_remove_flag(s_right_wrap, LV_OBJ_FLAG_SCROLLABLE);

    s_right_list = g3k_ui_pane(s_right_wrap, G3K_COL_BG);
    lv_obj_set_size(s_right_list, LV_PCT(100), LV_PCT(100));
    lv_obj_align(s_right_list, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_set_flex_flow(s_right_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_right_list, 0, 0);
    lv_obj_set_scroll_dir(s_right_list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(s_right_list, LV_SCROLLBAR_MODE_AUTO);
    lv_obj_add_event_cb(s_right_list, on_right_list_scroll, LV_EVENT_SCROLL, NULL);

    s_sticky_hdr = lv_obj_create(s_right_wrap);
    lv_obj_remove_flag(s_sticky_hdr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(s_sticky_hdr, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(s_sticky_hdr, LV_PCT(100), RIGHT_SEC_HDR_H);
    lv_obj_set_pos(s_sticky_hdr, 0, 0);
    lv_obj_set_style_bg_color(s_sticky_hdr, G3K_COL_SURFACE_ALT, 0);
    lv_obj_set_style_bg_opa(s_sticky_hdr, LV_OPA_COVER, 0);
    lv_obj_set_style_border_side(s_sticky_hdr, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_color(s_sticky_hdr, G3K_COL_BORDER, 0);
    lv_obj_set_style_border_width(s_sticky_hdr, 1, 0);
    lv_obj_set_style_radius(s_sticky_hdr, 0, 0);
    lv_obj_set_style_pad_hor(s_sticky_hdr, 16, 0);
    lv_obj_set_style_pad_ver(s_sticky_hdr, 0, 0);
    lv_obj_add_flag(s_sticky_hdr, LV_OBJ_FLAG_HIDDEN);

    s_sticky_lbl = lv_label_create(s_sticky_hdr);
    lv_label_set_text(s_sticky_lbl, "");
    lv_obj_set_style_text_font(s_sticky_lbl, f->ui_xs, 0);
    lv_obj_set_style_text_color(s_sticky_lbl, G3K_COL_TEXT_MUTED, 0);
    lv_obj_align(s_sticky_lbl, LV_ALIGN_LEFT_MID, 0, 0);

    build_sub_items(current_app_id());
    if (s_sub_count == 0) {
        s_right_focused = false;
        s_sub_idx = 0;
    } else if (s_sub_idx < 0) {
        s_sub_idx = 0;
    } else if (s_sub_idx >= (int)s_sub_count) {
        s_sub_idx = (int)s_sub_count - 1;
    }
    update_left_selection();
    render_right_pane();

    ui_shell_set_app_key_cb(launcher_key_cb, NULL);
    if (!s_launcher_tmr) {
        s_launcher_tmr = lv_timer_create(launcher_poll_cb, 500, NULL);
    }
}

void ui_launcher_destroy(void)
{
    /* Translate the selection back to the three immediate actions while reloading. */
    if (!s_recent_loading && !s_recent_dirty) s_restore_recent = -1;
    if (current_app_id() == G3K_APP_MARKDOWN && s_right_focused && s_recent && !s_recent_dirty) {
        if (s_sub_idx < (int)s_recent->count) {
            s_restore_recent = s_sub_idx;
            s_sub_idx = 0;
        } else {
            s_sub_idx -= (int)s_recent->count;
        }
    }
    s_recent_generation++;
    s_recent_dirty = false;
    s_recent_loading = false;
    free(s_recent);
    s_recent = NULL;
    s_empty_hint = NULL;
    s_drawn_left = s_drawn_right = -1;
    if (s_launcher_tmr) { lv_timer_delete(s_launcher_tmr); s_launcher_tmr = NULL; }
    close_edit_modal();
    close_ssh_host_modal();
    close_telnet_host_modal();
    close_ssh_del_modal();
    close_ssh_pub_modal();
    close_vid_stream_modal();
    close_vid_del_modal();
    for (size_t i = 0; i < LAUNCHER_MAX; i++) {
        s_rows[i] = s_keys[i] = s_titles[i] = NULL;
    }
    memset(s_sub_rows,    0, sizeof(s_sub_rows));
    memset(s_sub_keys,    0, sizeof(s_sub_keys));
    memset(s_sub_lbls,    0, sizeof(s_sub_lbls));
    memset(s_sub_rights,  0, sizeof(s_sub_rights));
    memset(s_sec_hdrs,    0, sizeof(s_sec_hdrs));
    s_right_wrap  = NULL;
    s_right_list  = NULL;
    s_sticky_hdr  = NULL;
    s_sticky_lbl  = NULL;
    s_sec_hdr_cnt = 0;
    s_sub_count   = 0;
    s_last_hint_mode = -1;
}
