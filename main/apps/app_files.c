#include "apps/app_files.h"
#include "ui/ui_shell.h"
#include "core/fonts.h"
#include "core/theme.h"
#include "core/nextcloud.h"
#include "hal/hal_sdcard.h"
#include "hal/hal_power.h"
#include "hal/hal_input.h"
#include "hal/hal_audio.h"
#include "app_config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <dirent.h>
#include <unistd.h>
#include <errno.h>
#include <sys/stat.h>
#include "bsp/esp-bsp.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/idf_additions.h"
#include "esp_heap_caps.h"
#include "driver/jpeg_decode.h"
#include "jpeg_decoder.h"
#include "miniz.h"

#define FM_MAX_ENTRIES   256
#define FM_PEEK_MAX      48
#define FM_PATH_MAX      512
#define FM_NAME_MAX      256
#define FM_MEM_SLOTS     24
#define FM_PREVIEW_BYTES 4096
#define FM_MAX_DEL_DEPTH 12
#define FM_LIST_W        490

typedef struct {
    char   name[FM_NAME_MAX];
    bool   is_dir;
    bool   is_up;
    bool   name_truncated;
    size_t size;
} fm_entry_t;

typedef struct {
    char dir[FM_PATH_MAX];
    char name[FM_NAME_MAX];
} fm_mem_t;

typedef enum {
    FM_MODAL_NONE = 0,
    FM_MODAL_MKDIR,
    FM_MODAL_RENAME,
    FM_MODAL_DELETE,
} fm_modal_kind_t;

/* Navigation state (persists across theme/font refresh via s_next_dir) */
static char s_cwd[FM_PATH_MAX]      = G3K_DIR_ROOT;
static char s_next_dir[FM_PATH_MAX] = "";
static bool s_root_mode             = false;

static fm_entry_t *s_entries        = NULL;
static size_t      s_entry_count    = 0;
static int         s_selected       = 0;

static fm_mem_t   *s_mem            = NULL;
static int         s_mem_head       = 0;

/* Clickable breadcrumb targets */
static char        s_crumb_paths[6][FM_PATH_MAX];

/* Widgets */
static lv_obj_t   *s_crumb_bar      = NULL;
static lv_obj_t   *s_lbl_count      = NULL;
static lv_obj_t   *s_btn_scope      = NULL;
static lv_obj_t   *s_lbl_scope      = NULL;
static lv_obj_t   *s_list           = NULL;
static lv_obj_t   *s_preview        = NULL;
static lv_obj_t   *s_preview_sc     = NULL;
static lv_timer_t *s_poll_tmr       = NULL;
static lv_timer_t *s_prev_tmr       = NULL;
static bool        s_last_sd_mnt    = false;

/* Decoded image preview buffer */
static uint8_t        *s_img_buf    = NULL;
static lv_image_dsc_t  s_img_dsc;

typedef struct {
    char path[FM_PATH_MAX];
    size_t size;
    bool png;
    bool cancelled;  /* Only read or written under the LVGL lock */
    uint32_t orig_w, orig_h, width, height;
    uint8_t *pixels;
} fm_image_job_t;

static fm_image_job_t *s_active_image;
static fm_image_job_t *s_pending_image;

/* Modal state (New Folder / Rename / Delete) */
static lv_obj_t       *s_modal_scrim = NULL;
static lv_obj_t       *s_modal_ta    = NULL;
static lv_obj_t       *s_modal_err   = NULL;
static lv_obj_t       *s_modal_list  = NULL;
static fm_modal_kind_t s_modal_kind  = FM_MODAL_NONE;
static int             s_del_idx     = 0; /* 0 = Cancel, 1 = Delete */
static char            s_del_target_path[FM_PATH_MAX] = "";
static bool            s_del_target_is_dir = false;
static int             s_del_target_idx    = -1;

/* Serializes background image preview fopen/fread/fclose against unlink/rename
 * without ever holding bsp_display_lock during SD file reads (deadlock-free). */
static SemaphoreHandle_t s_img_io_mtx = NULL;
static void ensure_img_io_mtx(void)
{
    if (!s_img_io_mtx) s_img_io_mtx = xSemaphoreCreateMutex();
}

static void cancel_image_preview(void);
static void rebuild_list_rows(void);
static void schedule_preview(void);
static void refresh_dir(const char *focus_name);
static void render_preview(void);
static void update_hints(void);
static void close_modal(void);

/* ==================== ALLOC / PATH HELPERS ==================== */
static void *fm_alloc(size_t sz)
{
    void *p = heap_caps_calloc(1, sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p) p = calloc(1, sz);
    return p;
}

static bool is_inside_g3k(const char *p)
{
    if (!p) return false;
    size_t n = strlen(G3K_DIR_ROOT);
    return (strcmp(p, G3K_DIR_ROOT) == 0) ||
           (strncmp(p, G3K_DIR_ROOT "/", n + 1) == 0);
}

static const char *scope_root(void)
{
    return s_root_mode ? G3K_SD_MOUNT : G3K_DIR_ROOT;
}

static bool has_parent_dir(void)
{
    return strcmp(s_cwd, scope_root()) != 0;
}

static void get_parent_dir(const char *path, char *out, size_t sz)
{
    const char *root = scope_root();
    if (!path || strcmp(path, root) == 0) {
        snprintf(out, sz, "%s", root);
        return;
    }
    snprintf(out, sz, "%s", path);
    char *slash = strrchr(out, '/');
    if (slash && slash > out) *slash = '\0';
    if (strlen(out) < strlen(root)) snprintf(out, sz, "%s", root);
}

static bool path_join(char *out, size_t sz, const char *dir, const char *name)
{
    if (!out || sz == 0) return false;
    out[0] = '\0';
    if (!dir || !name || !name[0]) return false;
    size_t dlen = strlen(dir);
    size_t nlen = strlen(name);
    bool has_slash = (dlen > 0 && dir[dlen - 1] == '/');
    size_t need = dlen + (has_slash ? 0 : 1) + nlen;
    if (need >= sz) return false;
    memcpy(out, dir, dlen);
    size_t pos = dlen;
    if (!has_slash) out[pos++] = '/';
    memcpy(out + pos, name, nlen);
    out[pos + nlen] = '\0';
    return true;
}

static void fmt_display_name(const char *src, char *out, size_t sz)
{
    if (!out || sz == 0) return;
    if (!src) { out[0] = '\0'; return; }
    size_t slen = strlen(src);
    if (slen < sz) {
        memcpy(out, src, slen + 1);
        return;
    }
    if (sz <= 4) {
        out[0] = '\0';
        return;
    }
    size_t cut = sz - 4; /* room for "..." + NUL */
    while (cut > 0 && (((unsigned char)src[cut] & 0xC0) == 0x80)) {
        cut--;
    }
    memcpy(out, src, cut);
    memcpy(out + cut, "...", 4);
}

static const char *path_basename(const char *path)
{
    if (!path) return "";
    const char *s = strrchr(path, '/');
    return (s && s[1]) ? (s + 1) : path;
}

static bool has_ext(const char *name, const char *ext)
{
    const char *dot = strrchr(name, '.');
    return dot && (strcasecmp(dot, ext) == 0);
}

static bool is_editable_ext(const char *name)
{
    return has_ext(name, ".md")   || has_ext(name, ".txt")  ||
           has_ext(name, ".log")  || has_ext(name, ".csv")  ||
           has_ext(name, ".json") || has_ext(name, ".ini")  ||
           has_ext(name, ".cfg")  || has_ext(name, ".conf");
}

static bool is_private_key_name(const char *name)
{
    return strcasecmp(name, "id_ecdsa") == 0 ||
           strcasecmp(name, "id_rsa") == 0   ||
           strcasecmp(name, "id_ed25519") == 0;
}

static void fmt_size(size_t sz, char *out, size_t n)
{
    if (sz >= 1024 * 1024) snprintf(out, n, "%.1f MB", sz / (1024.0 * 1024.0));
    else if (sz >= 1024)   snprintf(out, n, "%.1f KB", sz / 1024.0);
    else                   snprintf(out, n, "%u B", (unsigned)sz);
}

static void fmt_display_path(const char *full, char *out, size_t sz)
{
    size_t mlen = strlen(G3K_SD_MOUNT);
    if (strncmp(full, G3K_SD_MOUNT, mlen) == 0) {
        const char *rel = full + mlen;
        snprintf(out, sz, "%s", rel[0] ? rel : "/");
    } else {
        snprintf(out, sz, "%s", full);
    }
}

static bool selected_full_path(char *out, size_t sz)
{
    if (!out || sz == 0) return false;
    out[0] = '\0';
    if (!s_entries || s_selected < 0 || (size_t)s_selected >= s_entry_count ||
        s_entries[s_selected].is_up || s_entries[s_selected].name_truncated) {
        return false;
    }
    return path_join(out, sz, s_cwd, s_entries[s_selected].name);
}

/* ==================== CURSOR MEMORY ==================== */
static void mem_save(const char *dir, const char *name)
{
    if (!s_mem || !dir || !dir[0] || !name || !name[0]) return;
    for (int i = 0; i < FM_MEM_SLOTS; i++) {
        if (strcmp(s_mem[i].dir, dir) == 0) {
            snprintf(s_mem[i].name, sizeof(s_mem[i].name), "%s", name);
            return;
        }
    }
    int slot = s_mem_head % FM_MEM_SLOTS;
    s_mem_head = (s_mem_head + 1) % FM_MEM_SLOTS;
    snprintf(s_mem[slot].dir,  sizeof(s_mem[slot].dir),  "%s", dir);
    snprintf(s_mem[slot].name, sizeof(s_mem[slot].name), "%s", name);
}

static const char *mem_lookup(const char *dir)
{
    if (!s_mem || !dir) return NULL;
    for (int i = 0; i < FM_MEM_SLOTS; i++) {
        if (strcmp(s_mem[i].dir, dir) == 0 && s_mem[i].name[0]) {
            return s_mem[i].name;
        }
    }
    return NULL;
}

static void save_current_cursor(void)
{
    if (s_entries && s_selected >= 0 && (size_t)s_selected < s_entry_count &&
        !s_entries[s_selected].is_up) {
        mem_save(s_cwd, s_entries[s_selected].name);
    }
}

/* ==================== PUBLIC LAUNCH HELPER ==================== */
void app_files_set_next_dir(const char *dir)
{
    if (dir && dir[0]) snprintf(s_next_dir, sizeof(s_next_dir), "%s", dir);
    else s_next_dir[0] = '\0';
}

/* ==================== NAVIGATION ==================== */
static void navigate_to(const char *dir, const char *focus_name)
{
    if (!dir || !dir[0]) return;
    save_current_cursor();
    snprintf(s_cwd, sizeof(s_cwd), "%s", dir);
    const char *want = (focus_name && focus_name[0]) ? focus_name : mem_lookup(s_cwd);
    refresh_dir(want);
    render_preview();
    update_hints();
}

static void do_up_dir(void)
{
    if (!has_parent_dir()) return;
    char child[FM_NAME_MAX];
    snprintf(child, sizeof(child), "%.*s", (int)sizeof(child) - 1, path_basename(s_cwd));
    char par[FM_PATH_MAX];
    get_parent_dir(s_cwd, par, sizeof(par));
    navigate_to(par, child);
}

static void toggle_scope(void)
{
    s_root_mode = !s_root_mode;
    if (s_root_mode) {
        /* Switch into / SD Root, focusing Gadget3000 so user knows where they came from */
        navigate_to(G3K_SD_MOUNT, "Gadget3000");
    } else {
        /* Return to /Gadget3000 scope */
        if (is_inside_g3k(s_cwd)) {
            refresh_dir(NULL);
            render_preview();
            update_hints();
        } else {
            navigate_to(G3K_DIR_ROOT, NULL);
        }
    }
}

static void jump_to_g3k_root(void)
{
    s_root_mode = false;
    navigate_to(G3K_DIR_ROOT, NULL);
}

static void do_open_selected(void)
{
    if (!s_entries || s_selected < 0 || (size_t)s_selected >= s_entry_count) return;
    const fm_entry_t *ent = &s_entries[s_selected];
    if (ent->is_up) {
        hal_audio_play(HAL_SFX_BACK);
        do_up_dir();
        return;
    }
    if (ent->is_dir) {
        char next[FM_PATH_MAX];
        if (!selected_full_path(next, sizeof(next))) {
            hal_audio_play(HAL_SFX_ERROR);
            ui_shell_toast("Path too long");
            return;
        }
        hal_audio_play(HAL_SFX_CONFIRM);
        navigate_to(next, NULL);
        return;
    }
    if (is_editable_ext(ent->name)) {
        char full[FM_PATH_MAX];
        if (!selected_full_path(full, sizeof(full))) {
            hal_audio_play(HAL_SFX_ERROR);
            ui_shell_toast("Path too long");
            return;
        }
        hal_audio_play(HAL_SFX_CONFIRM);
        ui_shell_open_markdown_file(full);
    }
}

/* ==================== RECURSIVE SAFE DELETE ==================== */
static int delete_recursive(const char *path, int depth)
{
    if (depth > FM_MAX_DEL_DEPTH) return -1;
    struct stat st;
    if (stat(path, &st) != 0) return -1;
    if (!S_ISDIR(st.st_mode)) {
        return unlink(path);
    }

    DIR *d = opendir(path);
    if (!d) return -1;
    char *child = fm_alloc(FM_PATH_MAX);
    if (!child) { closedir(d); return -1; }

    struct dirent *ent;
    int rc = 0;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        if (!path_join(child, FM_PATH_MAX, path, ent->d_name) ||
            delete_recursive(child, depth + 1) != 0) {
            rc = -1;
            break;
        }
    }
    free(child);
    closedir(d);
    if (rc != 0) return -1;
    return rmdir(path);
}

/* ==================== MODALS (MKDIR / RENAME / DELETE) ==================== */
static void close_modal(void)
{
    if (s_modal_scrim) {
        ui_shell_clear_custom_input(s_modal_scrim);
        lv_obj_delete(s_modal_scrim);
        s_modal_scrim = NULL;
        s_modal_ta    = NULL;
        s_modal_err   = NULL;
        s_modal_list  = NULL;
    }
    s_modal_kind = FM_MODAL_NONE;
    update_hints();
}

static void set_modal_err(const char *msg)
{
    if (s_modal_err) lv_label_set_text(s_modal_err, msg ? msg : "");
}

static bool valid_entry_name(const char *s)
{
    if (!s || !s[0]) return false;
    if (strcmp(s, ".") == 0 || strcmp(s, "..") == 0) return false;
    if (strchr(s, '/') || strchr(s, '\\')) return false;
    return true;
}

static void confirm_text_modal(void)
{
    if (!s_modal_ta) { close_modal(); return; }
    const char *raw = lv_textarea_get_text(s_modal_ta);
    if (!raw) raw = "";
    while (*raw == ' ') raw++;
    size_t rlen = strlen(raw);
    while (rlen > 0 && raw[rlen - 1] == ' ') rlen--;
    if (rlen >= FM_NAME_MAX) {
        hal_audio_play(HAL_SFX_ERROR);
        set_modal_err("Name too long");
        return;
    }
    char name[FM_NAME_MAX];
    memcpy(name, raw, rlen);
    name[rlen] = '\0';

    if (!valid_entry_name(name)) {
        hal_audio_play(HAL_SFX_ERROR);
        set_modal_err("Invalid name");
        return;
    }

    fm_modal_kind_t kind = s_modal_kind;

    if (kind == FM_MODAL_MKDIR) {
        char full[FM_PATH_MAX];
        if (!path_join(full, sizeof(full), s_cwd, name)) {
            hal_audio_play(HAL_SFX_ERROR);
            set_modal_err("Path too long");
            return;
        }
        errno = 0;
        if (mkdir(full, 0775) == 0) {
            close_modal();
            hal_audio_play(HAL_SFX_CONFIRM);
            if (is_inside_g3k(full)) g3k_nextcloud_notify_dirty();
            refresh_dir(name);
            render_preview();
        } else {
            int merr = errno;
            hal_audio_play(HAL_SFX_ERROR);
            set_modal_err(merr == EEXIST ? "Already exists" : "Create failed");
        }
    } else if (kind == FM_MODAL_RENAME) {
        if (!s_entries || s_selected < 0 || (size_t)s_selected >= s_entry_count ||
            s_entries[s_selected].is_up) {
            close_modal();
            return;
        }
        char oldp[FM_PATH_MAX], newp[FM_PATH_MAX];
        if (!selected_full_path(oldp, sizeof(oldp)) ||
            !path_join(newp, sizeof(newp), s_cwd, name)) {
            hal_audio_play(HAL_SFX_ERROR);
            set_modal_err("Path too long");
            return;
        }
        if (strcmp(oldp, newp) == 0) {
            close_modal();
            return;
        }
        cancel_image_preview();
        if (s_prev_tmr) { lv_timer_delete(s_prev_tmr); s_prev_tmr = NULL; }
        ensure_img_io_mtx();
        if (s_img_io_mtx && xSemaphoreTake(s_img_io_mtx, pdMS_TO_TICKS(2000)) != pdTRUE) {
            hal_audio_play(HAL_SFX_ERROR);
            set_modal_err("File busy");
            return;
        }
        int rrc = -1;
        int rerr = EIO;
        if (hal_sdcard_io_begin()) {
            errno = 0;
            rrc = rename(oldp, newp);
            rerr = errno;
            hal_sdcard_io_end();
        } else {
            rerr = ENODEV;
        }
        if (s_img_io_mtx) xSemaphoreGive(s_img_io_mtx);
        if (rrc == 0) {
            close_modal();
            hal_audio_play(HAL_SFX_CONFIRM);
            if (is_inside_g3k(newp)) g3k_nextcloud_notify_dirty();
            refresh_dir(name);
            schedule_preview();
        } else {
            hal_audio_play(HAL_SFX_ERROR);
            set_modal_err(rerr == EEXIST ? "Already exists" :
                          (rerr == EBUSY || rerr == EACCES) ? "File busy" : "Rename failed");
        }
    }
}

static void confirm_delete_modal(void)
{
    if (s_del_idx != 1) {
        hal_audio_play(HAL_SFX_BACK);
        close_modal();
        return;
    }

    char full[FM_PATH_MAX];
    snprintf(full, sizeof(full), "%s", s_del_target_path);
    bool is_dir = s_del_target_is_dir;
    int  tidx   = s_del_target_idx;
    s_del_target_path[0] = '\0';
    s_del_target_idx     = -1;
    close_modal();

    if (!full[0]) {
        return;
    }
    if (strcmp(full, G3K_SD_MOUNT) == 0 || strcmp(full, G3K_DIR_ROOT) == 0) {
        hal_audio_play(HAL_SFX_ERROR);
        ui_shell_toast("Protected folder");
        return;
    }

    /* Cancel any pending/active preview and wait for in-flight image file read
     * to close its handle before unlinking (never waits on LVGL lock). */
    cancel_image_preview();
    if (s_prev_tmr) { lv_timer_delete(s_prev_tmr); s_prev_tmr = NULL; }
    ensure_img_io_mtx();
    if (s_img_io_mtx && xSemaphoreTake(s_img_io_mtx, pdMS_TO_TICKS(2000)) != pdTRUE) {
        hal_audio_play(HAL_SFX_ERROR);
        ui_shell_toast("File busy");
        return;
    }

    int rc = -1;
    int derr = EIO;
    if (hal_sdcard_io_begin()) {
        errno = 0;
        rc = is_dir ? delete_recursive(full, 0) : unlink(full);
        derr = errno;
        hal_sdcard_io_end();
    } else {
        derr = ENODEV;
    }
    if (s_img_io_mtx) xSemaphoreGive(s_img_io_mtx);

    if (rc == 0) {
        if (is_inside_g3k(full)) g3k_nextcloud_notify_dirty();
        hal_audio_play(HAL_SFX_CONFIRM);
        bool was_full = (s_entry_count >= FM_MAX_ENTRIES);
        if (!was_full && s_entries && tidx >= 0 && (size_t)tidx < s_entry_count && !s_entries[tidx].is_up) {
            /* Update list in-place from RAM to avoid a full SD directory rescan per delete */
            if ((size_t)(tidx + 1) < s_entry_count) {
                memmove(&s_entries[tidx], &s_entries[tidx + 1],
                        (s_entry_count - (size_t)tidx - 1) * sizeof(fm_entry_t));
            }
            s_entry_count--;
            if (s_entry_count == 0) {
                s_selected = -1;
            } else if (tidx >= (int)s_entry_count) {
                s_selected = (int)s_entry_count - 1;
            } else {
                s_selected = tidx;
            }
            rebuild_list_rows();
        } else {
            if (s_selected > 0) s_selected--;
            refresh_dir(NULL);
        }
        /* Clear stale preview immediately and debounce next preview by 150ms */
        if (s_preview) {
            s_preview_sc = NULL;
            lv_obj_clean(s_preview);
            free(s_img_buf);
            s_img_buf = NULL;
        }
        schedule_preview();
    } else {
        hal_audio_play(HAL_SFX_ERROR);
        ui_shell_toast((derr == EBUSY || derr == EACCES) ? "File busy"
                       : (derr == ENODEV ? "No SD card" : "Delete failed"));
    }
}

static void render_del_modal_rows(void);

static void on_del_row_click(lv_event_t *e)
{
    s_del_idx = (int)(intptr_t)lv_event_get_user_data(e);
    confirm_delete_modal();
}

static void render_del_modal_rows(void)
{
    if (!s_modal_list) return;
    lv_obj_clean(s_modal_list);
    lv_group_t *g = hal_input_get_group();
    static const char *const labels[2] = { "Cancel",  "Delete"  };
    static const char *const rights[2] = { "N / Esc", "Y / Del" };
    for (int i = 0; i < 2; i++) {
        lv_obj_t *row = g3k_ui_menu_row(s_modal_list, labels[i], rights[i], i == s_del_idx, false, 48,
                                        on_del_row_click, (void *)(intptr_t)i);
        if (g) lv_group_remove_obj(row);
    }
}

static bool text_modal_key_cb(uint32_t lv_key, uint8_t mod, uint8_t hid, void *ctx)
{
    (void)hid; (void)ctx;
    if (!s_modal_ta) return true;
    bool ctrl = (mod & (HAL_MOD_LCTRL | HAL_MOD_RCTRL)) != 0;
    bool alt  = (mod & (HAL_MOD_LALT  | HAL_MOD_RALT))  != 0;
    bool gui  = (mod & (HAL_MOD_LGUI  | HAL_MOD_RGUI))  != 0;

    if (lv_key == LV_KEY_ESC)       { hal_audio_play(HAL_SFX_BACK); close_modal(); return true; }
    if (lv_key == LV_KEY_ENTER)     { confirm_text_modal(); return true; }
    if (lv_key == LV_KEY_BACKSPACE) { set_modal_err(""); lv_textarea_delete_char(s_modal_ta); return true; }
    if (lv_key == LV_KEY_DEL)       { set_modal_err(""); lv_textarea_delete_char_forward(s_modal_ta); return true; }
    if (lv_key == LV_KEY_LEFT)      { lv_textarea_cursor_left(s_modal_ta); return true; }
    if (lv_key == LV_KEY_RIGHT)     { lv_textarea_cursor_right(s_modal_ta); return true; }
    if (lv_key == LV_KEY_HOME)      { lv_textarea_set_cursor_pos(s_modal_ta, 0); return true; }
    if (lv_key == LV_KEY_END)       { lv_textarea_set_cursor_pos(s_modal_ta, LV_TEXTAREA_CURSOR_LAST); return true; }
    if (ctrl && (lv_key == 'u' || lv_key == 'U' || lv_key == 0x15)) {
        set_modal_err("");
        lv_textarea_set_text(s_modal_ta, "");
        return true;
    }
    if (!ctrl && !alt && !gui && lv_key >= 0x20 && lv_key < 0x7F) {
        set_modal_err("");
        lv_textarea_add_char(s_modal_ta, lv_key);
        return true;
    }
    return true;
}

static void text_modal_commit_cb(const char *utf8, void *ctx)
{
    (void)ctx;
    if (s_modal_ta && utf8 && utf8[0]) {
        set_modal_err("");
        lv_textarea_add_text(s_modal_ta, utf8);
    }
}

static bool del_modal_key_cb(uint32_t lv_key, uint8_t mod, uint8_t hid, void *ctx)
{
    (void)mod; (void)hid; (void)ctx;
    bool is_rep = hal_input_is_key_repeat();
    if (lv_key == LV_KEY_ESC || lv_key == 'n' || lv_key == 'N') {
        if (is_rep) return true;
        hal_audio_play(HAL_SFX_BACK);
        close_modal();
        return true;
    }
    if (lv_key == LV_KEY_DEL || lv_key == 'y' || lv_key == 'Y' || lv_key == 'd' || lv_key == 'D') {
        /* Require a fresh deliberate press so holding Del never confirms deletion */
        if (is_rep) return true;
        s_del_idx = 1;
        confirm_delete_modal();
        return true;
    }
    if (lv_key == LV_KEY_UP || lv_key == LV_KEY_DOWN ||
        lv_key == LV_KEY_NEXT || lv_key == LV_KEY_PREV) {
        s_del_idx ^= 1;
        hal_audio_play(HAL_SFX_NAV);
        render_del_modal_rows();
        return true;
    }
    if (lv_key == LV_KEY_ENTER) {
        if (is_rep) return true;
        confirm_delete_modal();
        return true;
    }
    return true;
}

static void on_modal_scrim_click(lv_event_t *e)
{
    if (lv_event_get_target(e) == s_modal_scrim) {
        hal_audio_play(HAL_SFX_BACK);
        close_modal();
    }
}

static void on_modal_cancel_btn(lv_event_t *e) { (void)e; hal_audio_play(HAL_SFX_BACK); close_modal(); }
static void on_modal_ok_btn(lv_event_t *e)     { (void)e; confirm_text_modal(); }

static lv_obj_t *create_modal_box(const char *title, int32_t width)
{
    close_modal();
    ui_shell_blur_input();
    hal_audio_play(HAL_SFX_MENU);

    s_modal_scrim = lv_obj_create(lv_layer_top());
    lv_obj_set_size(s_modal_scrim, G3K_SCREEN_W, G3K_CONTENT_H);
    lv_obj_align(s_modal_scrim, LV_ALIGN_TOP_LEFT, 0, G3K_STATUS_BAR_H);
    lv_obj_remove_flag(s_modal_scrim, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(s_modal_scrim, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_modal_scrim, LV_OPA_60, 0);
    lv_obj_set_style_border_width(s_modal_scrim, 0, 0);
    lv_obj_set_style_radius(s_modal_scrim, 0, 0);
    lv_obj_set_style_pad_all(s_modal_scrim, 0, 0);
    lv_obj_add_event_cb(s_modal_scrim, on_modal_scrim_click, LV_EVENT_CLICKED, NULL);

    lv_obj_t *dlg = lv_obj_create(s_modal_scrim);
    lv_obj_set_size(dlg, width, LV_SIZE_CONTENT);
    lv_obj_center(dlg);
    lv_obj_remove_flag(dlg, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(dlg, G3K_COL_CTX_BG, 0);
    lv_obj_set_style_bg_opa(dlg, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(dlg, G3K_COL_CTX_BORDER, 0);
    lv_obj_set_style_border_width(dlg, 1, 0);
    lv_obj_set_style_radius(dlg, 0, 0);
    lv_obj_set_style_pad_all(dlg, 0, 0);
    lv_obj_set_flex_flow(dlg, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(dlg, 0, 0);

    g3k_ui_pane_hdr(dlg, title, "", NULL);
    return dlg;
}

static void open_text_modal(fm_modal_kind_t kind)
{
    if (!hal_sdcard_is_mounted()) { ui_shell_toast("No SD card"); return; }
    const char *init = "";
    const char *title = "NEW FOLDER";
    const char *ph = "Folder name";
    if (kind == FM_MODAL_RENAME) {
        if (!s_entries || s_selected < 0 || (size_t)s_selected >= s_entry_count ||
            s_entries[s_selected].is_up) return;
        char check[FM_PATH_MAX];
        if (!selected_full_path(check, sizeof(check))) {
            hal_audio_play(HAL_SFX_ERROR);
            ui_shell_toast("Path too long");
            return;
        }
        init  = s_entries[s_selected].name;
        title = "RENAME";
        ph    = "New name";
    }

    const g3k_fonts_t *f = g3k_fonts_get();
    lv_obj_t *dlg = create_modal_box(title, 560);
    s_modal_kind = kind;

    lv_obj_t *body = lv_obj_create(dlg);
    lv_obj_remove_flag(body, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(body, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(body, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(body, 0, 0);
    lv_obj_set_style_pad_all(body, 18, 0);
    lv_obj_set_flex_flow(body, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(body, 14, 0);

    s_modal_ta = g3k_ui_input(body, ph, false);
    lv_obj_set_width(s_modal_ta, LV_PCT(100));
    lv_obj_set_style_text_font(s_modal_ta, f->mono_md, 0);
    lv_textarea_set_text(s_modal_ta, init);
    lv_textarea_set_cursor_pos(s_modal_ta, LV_TEXTAREA_CURSOR_LAST);
    lv_obj_add_state(s_modal_ta, LV_STATE_FOCUSED);

    lv_obj_t *btns = lv_obj_create(body);
    lv_obj_remove_flag(btns, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(btns, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(btns, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(btns, 0, 0);
    lv_obj_set_style_pad_all(btns, 0, 0);
    lv_obj_set_flex_flow(btns, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(btns, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(btns, 10, 0);

    /* Inline error slot on left of footer row: zero extra height, zero jitter, zero scrollbar */
    s_modal_err = lv_label_create(btns);
    lv_obj_remove_flag(s_modal_err, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_grow(s_modal_err, 1);
    lv_obj_set_height(s_modal_err, LV_SIZE_CONTENT);
    lv_label_set_long_mode(s_modal_err, LV_LABEL_LONG_CLIP);
    lv_label_set_text(s_modal_err, "");
    lv_obj_set_style_text_font(s_modal_err, f->mono_sm, 0);
    lv_obj_set_style_text_color(s_modal_err, G3K_COL_DANGER, 0);

    g3k_ui_btn_outline(btns, "Cancel", on_modal_cancel_btn, NULL);
    g3k_ui_btn(btns, kind == FM_MODAL_MKDIR ? "Create" : "Rename", G3K_COL_FOCUS_BG, on_modal_ok_btn, NULL);

    ui_shell_set_custom_input(text_modal_key_cb, text_modal_commit_cb, s_modal_scrim);

    const g3k_hint_t h[] = {
        { "Enter", "Confirm" },
        { "Esc",   "Cancel" },
    };
    ui_shell_set_hints(h, sizeof(h) / sizeof(h[0]));
}

static void open_delete_modal(void)
{
    if (!hal_sdcard_is_mounted()) { ui_shell_toast("No SD card"); return; }
    if (!s_entries || s_selected < 0 || (size_t)s_selected >= s_entry_count ||
        s_entries[s_selected].is_up) return;

    char full[FM_PATH_MAX];
    if (!selected_full_path(full, sizeof(full))) {
        hal_audio_play(HAL_SFX_ERROR);
        ui_shell_toast("Path too long");
        return;
    }
    if (strcmp(full, G3K_SD_MOUNT) == 0 || strcmp(full, G3K_DIR_ROOT) == 0) {
        hal_audio_play(HAL_SFX_ERROR);
        ui_shell_toast("Protected folder");
        return;
    }

    /* Pin the exact confirmed target and cancel any queued preview of it */
    snprintf(s_del_target_path, sizeof(s_del_target_path), "%s", full);
    s_del_target_is_dir = s_entries[s_selected].is_dir;
    s_del_target_idx    = s_selected;
    cancel_image_preview();
    if (s_prev_tmr) { lv_timer_delete(s_prev_tmr); s_prev_tmr = NULL; }

    const g3k_fonts_t *f = g3k_fonts_get();
    lv_obj_t *dlg = create_modal_box(s_del_target_is_dir ? "DELETE FOLDER" : "DELETE FILE", 460);
    s_modal_kind = FM_MODAL_DELETE;
    s_del_idx = 0;

    lv_obj_t *info = lv_obj_create(dlg);
    lv_obj_remove_flag(info, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(info, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(info, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_side(info, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_color(info, G3K_COL_BORDER, 0);
    lv_obj_set_style_border_width(info, 1, 0);
    lv_obj_set_style_pad_all(info, 16, 0);

    lv_obj_t *lbl = lv_label_create(info);
    lv_label_set_text(lbl, s_entries[s_selected].name);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(lbl, LV_PCT(100));
    lv_obj_set_style_text_font(lbl, f->mono_md, 0);
    lv_obj_set_style_text_color(lbl, G3K_COL_TEXT, 0);

    s_modal_list = lv_obj_create(dlg);
    lv_obj_remove_flag(s_modal_list, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(s_modal_list, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(s_modal_list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_modal_list, 0, 0);
    lv_obj_set_style_pad_all(s_modal_list, 0, 0);
    lv_obj_set_flex_flow(s_modal_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_modal_list, 0, 0);

    render_del_modal_rows();
    ui_shell_set_custom_input(del_modal_key_cb, NULL, s_modal_scrim);

    const g3k_hint_t h[] = {
        { "Enter", "Confirm" },
        { "Esc",   "Cancel" },
    };
    ui_shell_set_hints(h, sizeof(h) / sizeof(h[0]));
}

/* ==================== CONTEXT MENU (Alt+Z) ==================== */
static void ctx_open(void *ud)    { (void)ud; do_open_selected(); }
static void ctx_mkdir(void *ud)   { (void)ud; open_text_modal(FM_MODAL_MKDIR); }
static void ctx_rename(void *ud)  { (void)ud; open_text_modal(FM_MODAL_RENAME); }
static void ctx_delete(void *ud)  { (void)ud; open_delete_modal(); }
static void ctx_scope(void *ud)   { (void)ud; toggle_scope(); }
static void ctx_refresh(void *ud) { (void)ud; save_current_cursor(); refresh_dir(mem_lookup(s_cwd)); render_preview(); }

static void open_files_ctx(void)
{
    const g3k_ctx_item_t items[] = {
        { "Open",                                      "Enter", ctx_open,    NULL, NULL },
        { "New Folder",                                "N",     ctx_mkdir,   NULL, NULL },
        { "Rename",                                    "R",     ctx_rename,  NULL, NULL },
        { "Delete",                                    "Del",   ctx_delete,  NULL, NULL },
        { s_root_mode ? "Go to /Gadget3000" : "SD Root", "/",   ctx_scope,   NULL, NULL },
        { "Refresh",                                   "",      ctx_refresh, NULL, NULL },
    };
    ui_shell_open_ctx("FILE MANAGER", items, sizeof(items) / sizeof(items[0]));
}

/* ==================== PATHBAR & BREADCRUMBS ==================== */
static void on_crumb_click(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    if (idx < 0 || idx >= 6 || !s_crumb_paths[idx][0]) return;
    hal_audio_play(HAL_SFX_NAV);
    navigate_to(s_crumb_paths[idx], NULL);
}

static void on_scope_click(lv_event_t *e)
{
    (void)e;
    hal_audio_play(HAL_SFX_NAV);
    toggle_scope();
}

static void render_pathbar(void)
{
    if (!s_crumb_bar) return;
    const g3k_fonts_t *f = g3k_fonts_get();
    lv_group_t *g = hal_input_get_group();
    lv_obj_clean(s_crumb_bar);

    /* "SD:" prefix */
    lv_obj_t *pfx = lv_label_create(s_crumb_bar);
    lv_label_set_text(pfx, "SD:");
    lv_obj_set_style_text_font(pfx, f->mono_sm, 0);
    lv_obj_set_style_text_color(pfx, G3K_COL_TEXT_DIM, 0);

    /* Build ancestor segment list */
    typedef struct {
        char label[48];
        char path[FM_PATH_MAX];
    } seg_t;

    seg_t *segs = fm_alloc(sizeof(seg_t) * 16);
    int nsegs = 0;
    if (segs) {
        if (s_root_mode) {
            snprintf(segs[nsegs].label, sizeof(segs[nsegs].label), "/");
            snprintf(segs[nsegs].path,  sizeof(segs[nsegs].path),  "%s", G3K_SD_MOUNT);
            nsegs++;
        }

        const char *rel = s_cwd + strlen(G3K_SD_MOUNT);
        if (*rel == '/') rel++;

        char acc[FM_PATH_MAX];
        snprintf(acc, sizeof(acc), "%s", G3K_SD_MOUNT);

        while (*rel && nsegs < 16) {
            const char *sl = strchr(rel, '/');
            size_t len = sl ? (size_t)(sl - rel) : strlen(rel);
            if (len > 0) {
                char part[FM_NAME_MAX];
                if (len >= sizeof(part)) len = sizeof(part) - 1;
                memcpy(part, rel, len);
                part[len] = '\0';

                char next_acc[FM_PATH_MAX];
                if (!path_join(next_acc, sizeof(next_acc), acc, part)) break;
                snprintf(acc, sizeof(acc), "%s", next_acc);

                if (s_root_mode || strlen(acc) >= strlen(G3K_DIR_ROOT)) {
                    snprintf(segs[nsegs].label, sizeof(segs[nsegs].label), "%.44s", part);
                    snprintf(segs[nsegs].path,  sizeof(segs[nsegs].path),  "%s", acc);
                    nsegs++;
                }
            }
            if (!sl) break;
            rel = sl + 1;
        }

        /* Collapse middle segments when depth > 4: [0], "...", [n-2], [n-1] */
        int vis_idx[6];
        bool vis_ellip[6] = {0};
        int nvis = 0;
        if (nsegs <= 4) {
            for (int i = 0; i < nsegs; i++) vis_idx[nvis++] = i;
        } else {
            vis_idx[nvis] = 0; nvis++;
            vis_idx[nvis] = nsegs - 3; vis_ellip[nvis] = true; nvis++;
            vis_idx[nvis] = nsegs - 2; nvis++;
            vis_idx[nvis] = nsegs - 1; nvis++;
        }

        for (int i = 0; i < nvis && i < 6; i++) {
            bool is_last = (i == nvis - 1);
            if (i > 0 && !(i == 1 && strcmp(segs[vis_idx[0]].label, "/") == 0)) {
                lv_obj_t *sep = lv_label_create(s_crumb_bar);
                lv_label_set_text(sep, "/");
                lv_obj_set_style_text_font(sep, f->mono_sm, 0);
                lv_obj_set_style_text_color(sep, G3K_COL_TEXT_DIM, 0);
            }
            const seg_t *sg = &segs[vis_idx[i]];
            snprintf(s_crumb_paths[i], sizeof(s_crumb_paths[i]), "%s", sg->path);

            lv_obj_t *btn = lv_button_create(s_crumb_bar);
            lv_obj_set_size(btn, LV_SIZE_CONTENT, 26);
            lv_obj_set_style_radius(btn, 0, 0);
            lv_obj_set_style_shadow_width(btn, 0, 0);
            lv_obj_set_style_border_width(btn, 0, 0);
            lv_obj_set_style_bg_opa(btn, LV_OPA_TRANSP, 0);
            lv_obj_set_style_bg_color(btn, G3K_COL_SEL_BG, LV_STATE_PRESSED);
            lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, LV_STATE_PRESSED);
            lv_obj_set_style_pad_hor(btn, 4, 0);
            lv_obj_set_style_pad_ver(btn, 0, 0);
            if (!is_last) {
                lv_obj_add_event_cb(btn, on_crumb_click, LV_EVENT_CLICKED, (void *)(intptr_t)i);
            }
            if (g) lv_group_remove_obj(btn);

            lv_obj_t *lbl = lv_label_create(btn);
            lv_label_set_text(lbl, vis_ellip[i] ? "..." : sg->label);
            lv_obj_set_style_text_font(lbl, f->mono_sm, 0);
            lv_obj_set_style_text_color(lbl, is_last ? G3K_COL_TEXT : G3K_COL_TEXT_MUTED, 0);
            lv_obj_center(lbl);
        }
        free(segs);
    }

    /* Update Scope pill */
    if (s_btn_scope && s_lbl_scope) {
        lv_label_set_text(s_lbl_scope, s_root_mode ? "/ Root" : "/Gadget3000");
        lv_obj_set_style_border_color(s_btn_scope, s_root_mode ? G3K_COL_WARN : G3K_COL_BORDER_STRONG, 0);
        lv_obj_set_style_text_color(s_lbl_scope, s_root_mode ? G3K_COL_WARN : G3K_COL_TEXT, 0);
    }
}

static void update_right_status(void)
{
    if (!hal_sdcard_is_mounted()) {
        if (s_lbl_count) lv_label_set_text(s_lbl_count, "");
        ui_shell_set_status_right("");
        return;
    }
    bool has_up = (s_entries && s_entry_count > 0 && s_entries[0].is_up);
    size_t real_cnt = has_up ? (s_entry_count - 1) : s_entry_count;

    if (s_lbl_count) {
        char cstr[24];
        snprintf(cstr, sizeof(cstr), "%u %s", (unsigned)real_cnt, real_cnt == 1 ? "item" : "items");
        lv_label_set_text(s_lbl_count, cstr);
    }
    char rstat[32];
    if (real_cnt > 0 && s_selected >= (has_up ? 1 : 0)) {
        int real_idx = s_selected - (has_up ? 1 : 0) + 1;
        snprintf(rstat, sizeof(rstat), "%d/%u", real_idx, (unsigned)real_cnt);
    } else {
        rstat[0] = '\0';
    }
    ui_shell_set_status_right(rstat);
}

/* ==================== PREVIEW PANE (V2 LARGE PREVIEW) ==================== */
static int cmp_entries(const void *a, const void *b)
{
    const fm_entry_t *ea = (const fm_entry_t *)a;
    const fm_entry_t *eb = (const fm_entry_t *)b;
    if (ea->is_up != eb->is_up) return ea->is_up ? -1 : 1;
    if (ea->is_dir != eb->is_dir) return ea->is_dir ? -1 : 1;
    return strcasecmp(ea->name, eb->name);
}

static lv_obj_t *make_preview_msg(lv_obj_t *parent, const char *txt, lv_color_t col)
{
    const g3k_fonts_t *f = g3k_fonts_get();
    lv_obj_t *lbl = lv_label_create(parent);
    lv_label_set_text(lbl, txt);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(lbl, LV_PCT(100));
    lv_obj_set_style_text_font(lbl, f->mono_sm, 0);
    lv_obj_set_style_text_color(lbl, col, 0);
    lv_obj_set_style_pad_all(lbl, 18, 0);
    return lbl;
}

static void render_dir_peek(const char *dir_path)
{
    const g3k_fonts_t *f = g3k_fonts_get();
    DIR *d = opendir(dir_path);
    if (!d) {
        make_preview_msg(s_preview, "Cannot open folder", G3K_COL_TEXT_DIM);
        return;
    }

    fm_entry_t *kids = fm_alloc(sizeof(fm_entry_t) * FM_PEEK_MAX);
    if (!kids) { closedir(d); return; }

    size_t n = 0;
    bool truncated = false;
    struct dirent *ent;
    char *child = fm_alloc(FM_PATH_MAX);

    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        if (n >= FM_PEEK_MAX) { truncated = true; break; }

        fm_entry_t *it = &kids[n++];
        size_t nlen = strlen(ent->d_name);
        it->name_truncated = (nlen >= sizeof(it->name));
        snprintf(it->name, sizeof(it->name), "%.*s", (int)sizeof(it->name) - 1, ent->d_name);
        it->is_up = false;
        if (ent->d_type == DT_DIR) {
            it->is_dir = true;
            it->size   = 0;
        } else if (child && !it->name_truncated && path_join(child, FM_PATH_MAX, dir_path, ent->d_name)) {
            struct stat st;
            if (stat(child, &st) == 0) {
                it->is_dir = S_ISDIR(st.st_mode);
                it->size   = (size_t)st.st_size;
            }
        }
    }
    free(child);
    closedir(d);

    if (n == 0) {
        free(kids);
        make_preview_msg(s_preview, "Empty folder", G3K_COL_TEXT_DIM);
        return;
    }

    qsort(kids, n, sizeof(fm_entry_t), cmp_entries);

    lv_obj_t *sc = g3k_ui_pane(s_preview, G3K_COL_BG);
    s_preview_sc = sc;
    lv_obj_set_size(sc, LV_PCT(100), LV_PCT(100));
    lv_obj_set_flex_grow(sc, 1);
    lv_obj_set_flex_flow(sc, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(sc, 0, 0);

    for (size_t i = 0; i < n; i++) {
        lv_obj_t *row = lv_obj_create(sc);
        lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_size(row, LV_PCT(100), 40);
        lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_side(row, LV_BORDER_SIDE_BOTTOM, 0);
        lv_obj_set_style_border_color(row, G3K_COL_BORDER, 0);
        lv_obj_set_style_border_width(row, 1, 0);
        lv_obj_set_style_radius(row, 0, 0);
        lv_obj_set_style_pad_hor(row, 18, 0);
        lv_obj_set_style_pad_ver(row, 0, 0);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(row, 12, 0);

        char nm[140], sz[24];
        if (kids[i].is_dir) {
            snprintf(nm, sizeof(nm), "/ %s", kids[i].name);
            snprintf(sz, sizeof(sz), "DIR");
        } else {
            snprintf(nm, sizeof(nm), "%s", kids[i].name);
            fmt_size(kids[i].size, sz, sizeof(sz));
        }

        lv_obj_t *ll = lv_label_create(row);
        lv_label_set_text(ll, nm);
        lv_label_set_long_mode(ll, LV_LABEL_LONG_CLIP);
        lv_obj_set_flex_grow(ll, 1);
        lv_obj_set_style_text_font(ll, f->ui_sm, 0);
        lv_obj_set_style_text_color(ll, kids[i].is_dir ? G3K_COL_TEXT : G3K_COL_TEXT_MUTED, 0);

        lv_obj_t *rl = lv_label_create(row);
        lv_label_set_text(rl, sz);
        lv_obj_set_style_text_font(rl, f->mono_sm, 0);
        lv_obj_set_style_text_color(rl, G3K_COL_TEXT_DIM, 0);
    }

    if (truncated) {
        make_preview_msg(sc, "... more items", G3K_COL_TEXT_DIM);
    }
    free(kids);
}

static bool looks_like_text(const uint8_t *buf, size_t n)
{
    if (n == 0) return true;
    size_t sample = n < 256 ? n : 256;
    size_t bad = 0;
    for (size_t i = 0; i < sample; i++) {
        uint8_t c = buf[i];
        if (c == 0) return false;
        if (c < 0x20 && c != '\n' && c != '\r' && c != '\t') bad++;
    }
    return (bad * 10 < sample);
}

/* The P4 decoder writes whole MCUs. Strip padding before handing RGB565 to LVGL.
 * Bound the temporary full-size frame even for a highly compressed input. */
static bool decode_jpeg_hw(fm_image_job_t *job, const uint8_t *jpg, unsigned scale)
{
    jpeg_decode_picture_info_t info = {0};
    if (jpeg_decoder_get_info(jpg, job->size, &info) != ESP_OK ||
        info.width != job->orig_w || info.height != job->orig_h) return false;
    if (info.sample_method != JPEG_DOWN_SAMPLING_YUV444 &&
        info.sample_method != JPEG_DOWN_SAMPLING_YUV422 &&
        info.sample_method != JPEG_DOWN_SAMPLING_YUV420) return false;

    uint32_t mw = info.sample_method == JPEG_DOWN_SAMPLING_YUV444 ? 8 : 16;
    uint32_t mh = info.sample_method == JPEG_DOWN_SAMPLING_YUV420 ? 16 : 8;
    uint32_t stride = (info.width + mw - 1) & ~(mw - 1);
    uint32_t rows = (info.height + mh - 1) & ~(mh - 1);
    uint64_t bytes = (uint64_t)stride * rows * sizeof(uint16_t);
    uint32_t w = info.width / scale, h = info.height / scale;
    if (!w || !h || bytes > 4 * 1024 * 1024) return false;

    jpeg_decode_memory_alloc_cfg_t mem = { .buffer_direction = JPEG_DEC_ALLOC_OUTPUT_BUFFER };
    size_t capacity = 0;
    uint8_t *frame = jpeg_alloc_decoder_mem((size_t)bytes, &mem, &capacity);
    if (!frame) return false;
    jpeg_decode_engine_cfg_t engine_cfg = { .timeout_ms = 200 };
    jpeg_decoder_handle_t engine = NULL;
    if (jpeg_new_decoder_engine(&engine_cfg, &engine) != ESP_OK) {
        free(frame);
        return false;
    }
    jpeg_decode_cfg_t cfg = {
        .output_format = JPEG_DECODE_OUT_FORMAT_RGB565,
        .rgb_order = JPEG_DEC_RGB_ELEMENT_ORDER_BGR,  /* Native little-endian RGB565 */
        .conv_std = JPEG_YUV_RGB_CONV_STD_BT601,
    };
    uint32_t written = 0;
    esp_err_t err = jpeg_decoder_process(engine, &cfg, jpg, job->size, frame, capacity, &written);
    jpeg_del_decoder_engine(engine);
    if (err != ESP_OK || written != bytes) {
        free(frame);
        return false;
    }

    if (scale == 1) {
        if (stride != w) {
            for (uint32_t y = 1; y < h; y++)
                memmove(frame + y * w * 2, frame + y * stride * 2, w * 2);
        }
        job->pixels = frame;
    } else {
        /* Sample the center of each block, keeping only the small preview. */
        uint16_t *dst = fm_alloc(w * h * sizeof(*dst));
        if (!dst) {
            free(frame);
            return false;
        }
        for (uint32_t y = 0; y < h; y++) {
            const uint16_t *src = (const uint16_t *)frame + (y * scale + scale / 2) * stride;
            for (uint32_t x = 0; x < w; x++) dst[y * w + x] = src[x * scale + scale / 2];
        }
        free(frame);
        job->pixels = (uint8_t *)dst;
    }
    job->width = w;
    job->height = h;
    return true;
}

/* Decode into job-owned storage without touching LVGL or the directory listing. */
static const char *decode_jpeg(fm_image_job_t *job, uint8_t *jpg, bool dma_ready)
{
    esp_jpeg_image_cfg_t jcfg = {
        .indata      = jpg,
        .indata_size = (uint32_t)job->size,
        .out_format  = JPEG_IMAGE_FORMAT_RGB565,
        .out_scale   = JPEG_IMAGE_SCALE_0,
    };
    esp_jpeg_image_output_t info = {0};
    if (esp_jpeg_get_image_info(&jcfg, &info) != ESP_OK || !info.width || !info.height) {
        return "Invalid JPEG";
    }

    job->orig_w = info.width;
    job->orig_h = info.height;
    if (info.width > 1480 || info.height > 1080) jcfg.out_scale = JPEG_IMAGE_SCALE_1_4;
    else if (info.width > 740 || info.height > 540) jcfg.out_scale = JPEG_IMAGE_SCALE_1_2;
    unsigned scale = 1u << jcfg.out_scale;
    if (dma_ready && decode_jpeg_hw(job, jpg, scale)) return NULL;
    if (esp_jpeg_get_image_info(&jcfg, &info) != ESP_OK || !info.output_len) return "Invalid JPEG";
    job->pixels = fm_alloc(info.output_len);
    if (!job->pixels) return "Out of memory";
    jcfg.outbuf = job->pixels;
    jcfg.outbuf_size = info.output_len;
    if (esp_jpeg_decode(&jcfg, &info) != ESP_OK) return "JPEG decode failed";
    job->width = info.width;
    job->height = info.height;
    return NULL;
}

static uint32_t png_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint8_t png_paeth(int a, int b, int c)
{
    int p = a + b - c;
    int pa = abs(p - a), pb = abs(p - b), pc = abs(p - c);
    if (pa <= pb && pa <= pc) return (uint8_t)a;
    return (pb <= pc) ? (uint8_t)b : (uint8_t)c;
}

static const char *decode_png(fm_image_job_t *job, uint8_t *buf)
{
    static const uint8_t sig[8] = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
    size_t rd = job->size;
    if (rd < 33 || memcmp(buf, sig, sizeof(sig)) != 0) return "Invalid PNG";

    uint32_t orig_w = 0, orig_h = 0;
    uint8_t bpp = 0, ctype = 0, interlace = 0;
    size_t idat_len = 0;
    size_t pos = 8;
    while (pos + 12 <= rd) {
        uint32_t clen = png_be32(buf + pos);
        const uint8_t *tag = buf + pos + 4;
        if (clen > rd - pos - 12) return "Invalid PNG";
        const uint8_t *cdata = buf + pos + 8;
        if (memcmp(tag, "IHDR", 4) == 0 && clen >= 13) {
            orig_w    = png_be32(cdata);
            orig_h    = png_be32(cdata + 4);
            bpp       = cdata[8];
            ctype     = cdata[9];
            interlace = cdata[12];
        } else if (memcmp(tag, "IDAT", 4) == 0) {
            /* Compact consumed chunks in place instead of making a second file copy. */
            memmove(buf + idat_len, cdata, clen);
            idat_len += clen;
        } else if (memcmp(tag, "IEND", 4) == 0) {
            break;
        }
        pos += 12 + (size_t)clen;
    }

    int chans = (ctype == 2) ? 3 : ((ctype == 6) ? 4 : 0);
    if (orig_w == 0 || orig_h == 0 || orig_w > 1920 || orig_h > 1920 ||
        bpp != 8 || chans == 0 || interlace != 0 || idat_len == 0) {
        return "Unsupported PNG format";
    }

    size_t stride = (size_t)orig_w * (size_t)chans;
    size_t need_raw = (size_t)orig_h * (1 + stride);
    uint8_t *raw = heap_caps_malloc(need_raw, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!raw) return "Out of memory";
    if (tinfl_decompress_mem_to_mem(raw, need_raw, buf, idat_len,
                                    TINFL_FLAG_PARSE_ZLIB_HEADER) != need_raw) {
        free(raw);
        return "PNG decode failed";
    }

    /* Unfilter PNG scanlines in-place (filters 0..4) */
    for (uint32_t y = 0; y < orig_h; y++) {
        uint8_t *row  = raw + (size_t)y * (1 + stride);
        uint8_t  filt = row[0];
        uint8_t *cur  = row + 1;
        uint8_t *prev = (y > 0) ? (raw + (size_t)(y - 1) * (1 + stride) + 1) : NULL;
        if (filt == 1) {
            for (size_t x = (size_t)chans; x < stride; x++) cur[x] = (uint8_t)(cur[x] + cur[x - chans]);
        } else if (filt == 2 && prev) {
            for (size_t x = 0; x < stride; x++) cur[x] = (uint8_t)(cur[x] + prev[x]);
        } else if (filt == 3) {
            for (size_t x = 0; x < stride; x++) {
                int a = (x >= (size_t)chans) ? cur[x - chans] : 0;
                int b = prev ? prev[x] : 0;
                cur[x] = (uint8_t)(cur[x] + ((a + b) >> 1));
            }
        } else if (filt == 4) {
            for (size_t x = 0; x < stride; x++) {
                int a = (x >= (size_t)chans) ? cur[x - chans] : 0;
                int b = prev ? prev[x] : 0;
                int c = (prev && x >= (size_t)chans) ? prev[x - chans] : 0;
                cur[x] = (uint8_t)(cur[x] + png_paeth(a, b, c));
            }
        }
    }

    uint32_t scale = (orig_w > 1480 || orig_h > 1080) ? 4 :
                     ((orig_w > 740 || orig_h > 540) ? 2 : 1);
    uint32_t dw = orig_w / scale;
    uint32_t dh = orig_h / scale;
    if (dw == 0 || dh == 0) { free(raw); return "Invalid PNG size"; }

    job->pixels = fm_alloc((size_t)dw * (size_t)dh * 2);
    if (!job->pixels) { free(raw); return "Out of memory"; }

    uint16_t *dst = (uint16_t *)job->pixels;
    for (uint32_t y = 0; y < dh; y++) {
        const uint8_t *src_row = raw + (size_t)(y * scale) * (1 + stride) + 1;
        for (uint32_t x = 0; x < dw; x++) {
            const uint8_t *px = src_row + (size_t)(x * scale) * (size_t)chans;
            dst[(size_t)y * dw + x] = (uint16_t)(((px[0] & 0xF8u) << 8) |
                                                 ((px[1] & 0xFCu) << 3) |
                                                 (px[2] >> 3));
        }
    }
    free(raw);

    job->orig_w = orig_w;
    job->orig_h = orig_h;
    job->width = dw;
    job->height = dh;
    return NULL;
}

static const char *decode_image(fm_image_job_t *job)
{
    if (!job->size || job->size > (job->png ? 2u : 1u) * 1024 * 1024) {
        return "Image too large to preview";
    }
    uint8_t *buf = NULL;
    if (!job->png) {
        jpeg_decode_memory_alloc_cfg_t mem = { .buffer_direction = JPEG_DEC_ALLOC_INPUT_BUFFER };
        size_t capacity;
        buf = jpeg_alloc_decoder_mem(job->size, &mem, &capacity);
    }
    bool dma_ready = buf != NULL;
    if (!buf) buf = heap_caps_malloc(job->size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) return "Out of memory";

    /* Hold s_img_io_mtx only across fopen/fread/fclose so unlink/rename waits for
     * the handle to close without ever blocking on JPEG/PNG decode or LVGL lock. */
    ensure_img_io_mtx();
    if (s_img_io_mtx && xSemaphoreTake(s_img_io_mtx, pdMS_TO_TICKS(1500)) != pdTRUE) {
        free(buf);
        return "File busy";
    }
    size_t rd = 0;
    bool open_ok = false;
    if (!job->cancelled && hal_sdcard_io_begin()) {
        FILE *fp = fopen(job->path, "rb");
        if (fp) {
            open_ok = true;
            rd = fread(buf, 1, job->size, fp);
            fclose(fp);
        }
        hal_sdcard_io_end();
    }
    if (s_img_io_mtx) xSemaphoreGive(s_img_io_mtx);

    if (job->cancelled) {
        free(buf);
        return "Cancelled";
    }
    const char *error = "Cannot read file";
    if (open_ok && rd == job->size) error = job->png ? decode_png(job, buf) : decode_jpeg(job, buf, dma_ready);
    free(buf);
    return error;
}

static void show_image(fm_image_job_t *job)
{
    const g3k_fonts_t *f = g3k_fonts_get();
    uint32_t dw = job->width, dh = job->height;
    s_img_buf = job->pixels;
    job->pixels = NULL;
    memset(&s_img_dsc, 0, sizeof(s_img_dsc));
    s_img_dsc.header.magic  = LV_IMAGE_HEADER_MAGIC;
    s_img_dsc.header.cf     = LV_COLOR_FORMAT_RGB565;
    s_img_dsc.header.w      = dw;
    s_img_dsc.header.h      = dh;
    s_img_dsc.header.stride = dw * 2;
    s_img_dsc.data_size     = dw * dh * 2;
    s_img_dsc.data          = s_img_buf;

    lv_obj_t *box = lv_obj_create(s_preview);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(box, LV_PCT(100), LV_PCT(100));
    lv_obj_set_flex_grow(box, 1);
    lv_obj_set_style_bg_opa(box, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(box, 0, 0);
    lv_obj_set_style_pad_all(box, 16, 0);
    lv_obj_set_flex_flow(box, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(box, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(box, 12, 0);

    lv_obj_t *im = lv_image_create(box);
    lv_image_set_src(im, &s_img_dsc);

    char cap[64], szs[24];
    fmt_size(job->size, szs, sizeof(szs));
    snprintf(cap, sizeof(cap), "%u x %u  %s", (unsigned)job->orig_w, (unsigned)job->orig_h, szs);
    lv_obj_t *cl = lv_label_create(box);
    lv_label_set_text(cl, cap);
    lv_obj_set_style_text_font(cl, f->mono_sm, 0);
    lv_obj_set_style_text_color(cl, G3K_COL_TEXT_MUTED, 0);
}

/* The LVGL lock serializes navigation, publication and teardown. Only the
 * worker frees an active job. The UI owns the single queued replacement. */
static void cancel_image_preview(void)
{
    if (s_active_image) s_active_image->cancelled = true;
    free(s_pending_image);
    s_pending_image = NULL;
}

static void image_worker(void *arg)
{
    fm_image_job_t *job = arg;
    while (job) {
        const char *error = decode_image(job);
        bsp_display_lock(0);
        if (!job->cancelled && s_preview) {
            lv_obj_clean(s_preview);
            if (error) make_preview_msg(s_preview, error, G3K_COL_TEXT_MUTED);
            else show_image(job);
        }
        s_active_image = s_pending_image;
        s_pending_image = NULL;
        fm_image_job_t *next = s_active_image;
        bsp_display_unlock();
        free(job->pixels);
        free(job);
        job = next;
    }
    vTaskDeleteWithCaps(NULL);
}

static void request_image_preview(const char *path, size_t size, bool png)
{
    fm_image_job_t *job = fm_alloc(sizeof(*job));
    if (!job) {
        make_preview_msg(s_preview, "Out of memory", G3K_COL_TEXT_MUTED);
        return;
    }
    snprintf(job->path, sizeof(job->path), "%s", path);
    job->size = size;
    job->png = png;
    if (s_active_image) {
        s_pending_image = job;
    } else {
        s_active_image = job;
        if (xTaskCreatePinnedToCoreWithCaps(image_worker, "fm_image", 16384, job, 3, NULL, 1,
                                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
            s_active_image = NULL;
            free(job);
            make_preview_msg(s_preview, "Cannot start preview", G3K_COL_TEXT_MUTED);
            return;
        }
    }
    make_preview_msg(s_preview, "Loading image...", G3K_COL_TEXT_DIM);
}

static void render_file_preview(const fm_entry_t *ent, const char *full)
{
    const g3k_fonts_t *f = g3k_fonts_get();
    if (is_private_key_name(ent->name)) {
        make_preview_msg(s_preview, "Private key hidden", G3K_COL_TEXT_MUTED);
        return;
    }
    if (has_ext(ent->name, ".jpg") || has_ext(ent->name, ".jpeg")) {
        request_image_preview(full, ent->size, false);
        return;
    }
    if (has_ext(ent->name, ".png")) {
        request_image_preview(full, ent->size, true);
        return;
    }

    FILE *fp = fopen(full, "rb");
    if (!fp) {
        make_preview_msg(s_preview, "Cannot read file", G3K_COL_TEXT_MUTED);
        return;
    }

    uint8_t *raw = fm_alloc(FM_PREVIEW_BYTES + 32);
    if (!raw) { fclose(fp); return; }
    size_t rd = fread(raw, 1, FM_PREVIEW_BYTES, fp);
    fclose(fp);

    lv_obj_t *sc = g3k_ui_pane(s_preview, G3K_COL_BG);
    s_preview_sc = sc;
    lv_obj_set_size(sc, LV_PCT(100), LV_PCT(100));
    lv_obj_set_flex_grow(sc, 1);
    lv_obj_set_style_pad_all(sc, 18, 0);

    lv_obj_t *lbl = lv_label_create(sc);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(lbl, LV_PCT(100));
    lv_obj_set_style_text_font(lbl, f->mono_sm, 0);
    lv_obj_set_style_text_line_space(lbl, 4, 0);

    if (looks_like_text(raw, rd)) {
        /* Trim any incomplete UTF-8 multi-byte sequence if truncated mid-character */
        if (ent->size > FM_PREVIEW_BYTES && rd > 0) {
            size_t cut = rd;
            size_t back = 0;
            while (cut > 0 && back < 4 && (raw[cut - 1] & 0xC0) == 0x80) {
                cut--;
                back++;
            }
            if (cut > 0 && (raw[cut - 1] & 0x80) != 0) {
                uint8_t lead = raw[cut - 1];
                size_t need = (lead >= 0xF0) ? 4 : (lead >= 0xE0) ? 3 : 2;
                if (back + 1 < need) cut--;
            }
            rd = cut;
        }
        /* Strip \r for clean LVGL rendering */
        size_t w = 0;
        for (size_t i = 0; i < rd; i++) {
            if (raw[i] == '\r') continue;
            raw[w++] = raw[i];
        }
        raw[w] = '\0';
        if (w == 0) {
            lv_label_set_text(lbl, "Empty file");
            lv_obj_set_style_text_color(lbl, G3K_COL_TEXT_DIM, 0);
        } else {
            if (ent->size > FM_PREVIEW_BYTES) {
                char szs[24];
                fmt_size(ent->size, szs, sizeof(szs));
                char *out = fm_alloc(w + 64);
                if (out) {
                    memcpy(out, raw, w);
                    snprintf(out + w, 64, "\n\n--- Truncated (4 KB / %s) ---", szs);
                    lv_label_set_text(lbl, out);
                    free(out);
                } else {
                    lv_label_set_text(lbl, (const char *)raw);
                }
            } else {
                lv_label_set_text(lbl, (const char *)raw);
            }
            lv_obj_set_style_text_color(lbl, G3K_COL_TEXT, 0);
        }
    } else {
        /* Compact hex + ASCII header dump for binary files */
        char *hex = fm_alloc(2048);
        if (hex) {
            char szs[24];
            fmt_size(ent->size, szs, sizeof(szs));
            size_t pos = (size_t)snprintf(hex, 2048, "Binary file  %s\n\n", szs);
            size_t show = rd < 192 ? rd : 192;
            for (size_t off = 0; off < show && pos < 1950; off += 16) {
                pos += (size_t)snprintf(hex + pos, 2048 - pos, "%04X  ", (unsigned)off);
                for (size_t j = 0; j < 16; j++) {
                    if (off + j < show) pos += (size_t)snprintf(hex + pos, 2048 - pos, "%02X ", raw[off + j]);
                    else                pos += (size_t)snprintf(hex + pos, 2048 - pos, "   ");
                }
                pos += (size_t)snprintf(hex + pos, 2048 - pos, " ");
                for (size_t j = 0; j < 16 && off + j < show; j++) {
                    uint8_t c = raw[off + j];
                    hex[pos++] = (c >= 0x20 && c < 0x7F) ? (char)c : '.';
                }
                hex[pos++] = '\n';
            }
            hex[pos] = '\0';
            lv_label_set_text(lbl, hex);
            lv_obj_set_style_text_color(lbl, G3K_COL_TEXT_MUTED, 0);
            free(hex);
        }
    }
    lv_obj_scroll_to_y(sc, 0, LV_ANIM_OFF);
    free(raw);
}

static void render_preview(void)
{
    cancel_image_preview();
    if (s_prev_tmr) {
        lv_timer_delete(s_prev_tmr);
        s_prev_tmr = NULL;
    }
    if (!s_preview) return;
    s_preview_sc = NULL;
    lv_obj_clean(s_preview);
    free(s_img_buf);
    s_img_buf = NULL;

    if (!hal_sdcard_is_mounted()) {
        return;
    }
    if (!s_entries || s_selected < 0 || (size_t)s_selected >= s_entry_count) {
        make_preview_msg(s_preview, "Empty folder", G3K_COL_TEXT_DIM);
        return;
    }

    const fm_entry_t *ent = &s_entries[s_selected];
    if (ent->is_up) {
        char par[FM_PATH_MAX], disp[FM_PATH_MAX];
        get_parent_dir(s_cwd, par, sizeof(par));
        fmt_display_path(par, disp, sizeof(disp));
        make_preview_msg(s_preview, disp, G3K_COL_TEXT_DIM);
        return;
    }

    char full[FM_PATH_MAX];
    if (!selected_full_path(full, sizeof(full))) {
        make_preview_msg(s_preview, "Path too long", G3K_COL_TEXT_DIM);
        return;
    }
    if (ent->is_dir) {
        render_dir_peek(full);
    } else {
        render_file_preview(ent, full);
    }
}

static void preview_debounce_cb(lv_timer_t *t)
{
    (void)t;
    s_prev_tmr = NULL;
    render_preview();
}

static void schedule_preview(void)
{
    cancel_image_preview();
    if (s_prev_tmr) {
        lv_timer_reset(s_prev_tmr);
    } else {
        s_prev_tmr = lv_timer_create(preview_debounce_cb, 150, NULL);
        lv_timer_set_repeat_count(s_prev_tmr, 1);
    }
}

/* ==================== FAST ROW SELECTION & DIRECTORY LIST ==================== */
static void style_list_row(int idx, bool foc)
{
    if (!s_list || idx < 0 || (uint32_t)idx >= lv_obj_get_child_count(s_list)) return;
    lv_obj_t *row = lv_obj_get_child(s_list, idx);
    if (!row) return;
    const g3k_fonts_t *f = g3k_fonts_get();
    lv_obj_set_style_bg_color(row, foc ? G3K_COL_FOCUS_BG : G3K_COL_SURFACE, 0);
    uint32_t cc = lv_obj_get_child_count(row);
    if (cc >= 1) {
        lv_obj_t *ll = lv_obj_get_child(row, 0);
        lv_obj_set_style_text_font(ll, foc ? f->ui_bold_sm : f->ui_sm, 0);
        lv_obj_set_style_text_color(ll, foc ? G3K_COL_FOCUS_FG : G3K_COL_TEXT, 0);
    }
    if (cc >= 2) {
        lv_obj_t *rl = lv_obj_get_child(row, (int32_t)(cc - 1));
        lv_obj_set_style_text_color(rl, foc ? G3K_COL_FOCUS_MUTED : G3K_COL_TEXT_MUTED, 0);
    }
    if (foc) lv_obj_scroll_to_view(row, LV_ANIM_OFF);
}

static void move_selection(int new_idx, bool instant_preview)
{
    if (s_entry_count == 0) return;
    if (new_idx < 0) new_idx = (int)s_entry_count - 1;
    if ((size_t)new_idx >= s_entry_count) new_idx = 0;
    if (new_idx == s_selected) return;

    int old_idx = s_selected;
    s_selected = new_idx;
    style_list_row(old_idx, false);
    style_list_row(new_idx, true);
    update_right_status();

    if (instant_preview) render_preview();
    else                 schedule_preview();
}

static void on_entry_click(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    if (!s_entries || idx < 0 || (size_t)idx >= s_entry_count) return;
    if (s_selected == idx && (s_entries[idx].is_dir || s_entries[idx].is_up)) {
        hal_audio_play(HAL_SFX_CONFIRM);
        do_open_selected();
        return;
    }
    hal_audio_play(HAL_SFX_NAV);
    move_selection(idx, true);
}

static void rebuild_list_rows(void)
{
    if (!s_list || !s_entries) return;
    lv_group_t *g = hal_input_get_group();
    lv_obj_clean(s_list);
    for (size_t i = 0; i < s_entry_count; i++) {
        bool foc = ((int)i == s_selected);
        char disp[80], name[88], sz[24];
        if (s_entries[i].is_up) {
            snprintf(name, sizeof(name), "^ ..");
            snprintf(sz, sizeof(sz), "UP");
        } else if (s_entries[i].is_dir) {
            fmt_display_name(s_entries[i].name, disp, sizeof(disp));
            snprintf(name, sizeof(name), "/ %s", disp);
            snprintf(sz, sizeof(sz), "DIR");
        } else {
            fmt_display_name(s_entries[i].name, disp, sizeof(disp));
            snprintf(name, sizeof(name), "%s", disp);
            fmt_size(s_entries[i].size, sz, sizeof(sz));
        }
        lv_obj_t *row = g3k_ui_menu_row(s_list, name, sz, foc, false, 44,
                                        on_entry_click, (void *)(intptr_t)i);
        if (g) lv_group_remove_obj(row);
        if (foc) lv_obj_scroll_to_view(row, LV_ANIM_OFF);
    }
    update_right_status();
}

static void refresh_dir(const char *focus_name)
{
    if (!s_list || !s_entries) return;
    const g3k_fonts_t *f = g3k_fonts_get();

    render_pathbar();
    lv_obj_clean(s_list);
    s_entry_count = 0;

    if (!hal_sdcard_is_mounted()) {
        s_selected = -1;
        lv_obj_t *l = lv_label_create(s_list);
        lv_label_set_text(l, "No SD card");
        lv_obj_set_style_text_font(l, f->mono_sm, 0);
        lv_obj_set_style_text_color(l, G3K_COL_TEXT_MUTED, 0);
        lv_obj_set_style_pad_all(l, 16, 0);
        update_right_status();
        return;
    }

    if (has_parent_dir()) {
        fm_entry_t *up = &s_entries[s_entry_count++];
        snprintf(up->name, sizeof(up->name), "..");
        up->is_dir = true;
        up->is_up  = true;
        up->size   = 0;
    }

    DIR *d = opendir(s_cwd);
    if (d) {
        char *full = fm_alloc(FM_PATH_MAX);
        struct dirent *ent;
        while ((ent = readdir(d)) != NULL && s_entry_count < FM_MAX_ENTRIES) {
            if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;

            fm_entry_t *it = &s_entries[s_entry_count++];
            size_t nlen = strlen(ent->d_name);
            it->name_truncated = (nlen >= sizeof(it->name));
            if (it->name_truncated) {
                fmt_display_name(ent->d_name, it->name, sizeof(it->name));
            } else {
                memcpy(it->name, ent->d_name, nlen + 1);
            }
            it->is_up = false;

            if (ent->d_type == DT_DIR) {
                it->is_dir = true;
                it->size   = 0;
            } else if (full && !it->name_truncated && path_join(full, FM_PATH_MAX, s_cwd, ent->d_name)) {
                struct stat st;
                if (stat(full, &st) == 0) {
                    it->is_dir = S_ISDIR(st.st_mode);
                    it->size   = (size_t)st.st_size;
                } else {
                    it->is_dir = false;
                    it->size   = 0;
                }
            } else {
                it->is_dir = false;
                it->size   = 0;
            }
        }
        free(full);
        closedir(d);
    }

    qsort(s_entries, s_entry_count, sizeof(fm_entry_t), cmp_entries);

    /* Resolve initial selection (focus_name > first real item > 0) */
    if (s_entry_count == 0) {
        s_selected = -1;
    } else {
        int found = -1;
        if (focus_name && focus_name[0]) {
            for (size_t i = 0; i < s_entry_count; i++) {
                if (strcmp(s_entries[i].name, focus_name) == 0) {
                    found = (int)i;
                    break;
                }
            }
        }
        if (found >= 0) {
            s_selected = found;
        } else if (s_selected < 0 || (size_t)s_selected >= s_entry_count) {
            s_selected = (s_entry_count > 1 && s_entries[0].is_up) ? 1 : 0;
        }
    }

    rebuild_list_rows();
}

/* ==================== HINTS & KEYBOARD ==================== */
static void update_hints(void)
{
    const g3k_hint_t hints[] = {
        { "Enter", "Open" },
        { "Left",  "Up" },
        { "/",     s_root_mode ? "Gadget3000" : "Root" },
        { "Alt+Z", "Menu" },
        { "Esc",   "Home" },
    };
    ui_shell_set_hints(hints, sizeof(hints) / sizeof(hints[0]));
}

static bool files_key_cb(uint32_t lv_key, uint8_t mod, uint8_t hid, void *ctx)
{
    (void)ctx;
    if (s_modal_scrim) return true;
    if (HAL_IS_MENU_KEY(lv_key, mod, hid)) { open_files_ctx(); return true; }

    bool ctrl = (mod & (HAL_MOD_LCTRL | HAL_MOD_RCTRL)) != 0;
    bool alt  = (mod & (HAL_MOD_LALT  | HAL_MOD_RALT))  != 0;
    if (ctrl || alt) return false;

    if (lv_key == LV_KEY_LEFT || lv_key == LV_KEY_BACKSPACE) {
        if (has_parent_dir()) {
            hal_audio_play(HAL_SFX_BACK);
            do_up_dir();
        }
        return true;
    }
    if (lv_key == '/') {
        hal_audio_play(HAL_SFX_NAV);
        toggle_scope();
        return true;
    }
    if (lv_key == 'g' || lv_key == 'G') {
        hal_audio_play(HAL_SFX_NAV);
        jump_to_g3k_root();
        return true;
    }
    if (lv_key == 'n' || lv_key == 'N') {
        if (hal_input_is_key_repeat()) return true;
        open_text_modal(FM_MODAL_MKDIR);
        return true;
    }
    if (lv_key == 'r' || lv_key == 'R') {
        if (hal_input_is_key_repeat()) return true;
        open_text_modal(FM_MODAL_RENAME);
        return true;
    }
    if (lv_key == LV_KEY_DEL) {
        if (hal_input_is_key_repeat()) return true;
        open_delete_modal();
        return true;
    }
    if (s_preview_sc && (lv_key == LV_KEY_NEXT || lv_key == LV_KEY_PREV ||
                         lv_key == HAL_KEY_PGDN || lv_key == HAL_KEY_PGUP)) {
        bool down = (lv_key == LV_KEY_NEXT || lv_key == HAL_KEY_PGDN);
        lv_obj_scroll_by(s_preview_sc, 0, down ? -240 : 240, LV_ANIM_OFF);
        return true;
    }

    if (s_entry_count > 0) {
        if (lv_key == LV_KEY_DOWN) {
            hal_audio_play(HAL_SFX_NAV);
            move_selection(s_selected + 1, false);
            return true;
        }
        if (lv_key == LV_KEY_UP) {
            hal_audio_play(HAL_SFX_NAV);
            move_selection(s_selected - 1, false);
            return true;
        }
        if (lv_key == LV_KEY_ENTER) {
            do_open_selected();
            return true;
        }
        if (lv_key == LV_KEY_RIGHT) {
            if (s_entries && s_selected >= 0 && (size_t)s_selected < s_entry_count &&
                s_entries[s_selected].is_dir && !s_entries[s_selected].is_up) {
                do_open_selected();
            }
            return true;
        }
    }
    return false;
}

static void sd_poll_cb(lv_timer_t *t)
{
    (void)t;
    if (hal_power_get_state() == HAL_PWR_SLEEP) return;
    bool mnt = hal_sdcard_is_mounted();
    if (mnt != s_last_sd_mnt) {
        s_last_sd_mnt = mnt;
        if (mnt) {
            hal_sdcard_ensure_default_dirs();
            struct stat st;
            if (stat(s_cwd, &st) != 0 || !S_ISDIR(st.st_mode)) {
                snprintf(s_cwd, sizeof(s_cwd), "%s", scope_root());
            }
        }
        refresh_dir(NULL);
        render_preview();
    }
}

/* ==================== LIFECYCLE ==================== */
void app_files_create(lv_obj_t *parent)
{
    const g3k_fonts_t *f = g3k_fonts_get();
    lv_group_t *g = hal_input_get_group();

    if (!s_entries) s_entries = fm_alloc(sizeof(fm_entry_t) * FM_MAX_ENTRIES);
    if (!s_mem)     s_mem     = fm_alloc(sizeof(fm_mem_t)   * FM_MEM_SLOTS);

    if (hal_sdcard_is_mounted()) {
        hal_sdcard_ensure_default_dirs();
    }
    s_last_sd_mnt = hal_sdcard_is_mounted();

    if (s_next_dir[0]) {
        snprintf(s_cwd, sizeof(s_cwd), "%s", s_next_dir);
        s_next_dir[0] = '\0';
        s_root_mode = !is_inside_g3k(s_cwd);
    } else if (!ui_shell_is_refreshing()) {
        snprintf(s_cwd, sizeof(s_cwd), "%s", G3K_DIR_ROOT);
        s_root_mode = false;
    }
    s_selected = 0;

    lv_obj_t *root = g3k_ui_pane(parent, G3K_COL_BG);
    lv_obj_set_size(root, LV_PCT(100), LV_PCT(100));
    lv_obj_remove_flag(root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(root, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(root, 0, 0);

    /* V2 Top Pathbar (36px): clickable breadcrumbs | count + scope pill */
    lv_obj_t *pbar = lv_obj_create(root);
    lv_obj_remove_flag(pbar, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(pbar, LV_PCT(100), 36);
    lv_obj_set_style_bg_color(pbar, G3K_COL_SURFACE_ALT, 0);
    lv_obj_set_style_bg_opa(pbar, LV_OPA_COVER, 0);
    lv_obj_set_style_border_side(pbar, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_color(pbar, G3K_COL_BORDER, 0);
    lv_obj_set_style_border_width(pbar, 1, 0);
    lv_obj_set_style_radius(pbar, 0, 0);
    lv_obj_set_style_pad_hor(pbar, 16, 0);
    lv_obj_set_style_pad_ver(pbar, 0, 0);
    lv_obj_set_flex_flow(pbar, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(pbar, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(pbar, 12, 0);

    s_crumb_bar = lv_obj_create(pbar);
    lv_obj_remove_flag(s_crumb_bar, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(s_crumb_bar, LV_SIZE_CONTENT, LV_PCT(100));
    lv_obj_set_flex_grow(s_crumb_bar, 1);
    lv_obj_set_style_bg_opa(s_crumb_bar, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_crumb_bar, 0, 0);
    lv_obj_set_style_pad_all(s_crumb_bar, 0, 0);
    lv_obj_set_flex_flow(s_crumb_bar, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(s_crumb_bar, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(s_crumb_bar, 4, 0);

    lv_obj_t *pright = lv_obj_create(pbar);
    lv_obj_remove_flag(pright, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(pright, LV_SIZE_CONTENT, LV_PCT(100));
    lv_obj_set_style_bg_opa(pright, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(pright, 0, 0);
    lv_obj_set_style_pad_all(pright, 0, 0);
    lv_obj_set_flex_flow(pright, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(pright, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(pright, 12, 0);

    s_lbl_count = lv_label_create(pright);
    lv_label_set_text(s_lbl_count, "");
    lv_obj_set_style_text_font(s_lbl_count, f->mono_sm, 0);
    lv_obj_set_style_text_color(s_lbl_count, G3K_COL_TEXT_MUTED, 0);

    s_btn_scope = lv_button_create(pright);
    lv_obj_set_size(s_btn_scope, LV_SIZE_CONTENT, 24);
    lv_obj_set_style_radius(s_btn_scope, 0, 0);
    lv_obj_set_style_shadow_width(s_btn_scope, 0, 0);
    lv_obj_set_style_bg_color(s_btn_scope, G3K_COL_SURFACE, 0);
    lv_obj_set_style_bg_opa(s_btn_scope, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(s_btn_scope, G3K_COL_SEL_BG, LV_STATE_PRESSED);
    lv_obj_set_style_border_color(s_btn_scope, G3K_COL_BORDER_STRONG, 0);
    lv_obj_set_style_border_width(s_btn_scope, 1, 0);
    lv_obj_set_style_pad_hor(s_btn_scope, 10, 0);
    lv_obj_set_style_pad_ver(s_btn_scope, 0, 0);
    lv_obj_add_event_cb(s_btn_scope, on_scope_click, LV_EVENT_CLICKED, NULL);
    if (g) lv_group_remove_obj(s_btn_scope);

    s_lbl_scope = lv_label_create(s_btn_scope);
    lv_label_set_text(s_lbl_scope, "/Gadget3000");
    lv_obj_set_style_text_font(s_lbl_scope, f->mono_sm, 0);
    lv_obj_set_style_text_color(s_lbl_scope, G3K_COL_TEXT, 0);
    lv_obj_center(s_lbl_scope);

    /* V2 Split Body: Left 490px list | Right 790px large preview */
    lv_obj_t *body = g3k_ui_pane(root, G3K_COL_BG);
    lv_obj_set_size(body, LV_PCT(100), LV_PCT(100));
    lv_obj_set_flex_grow(body, 1);
    lv_obj_remove_flag(body, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(body, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(body, 0, 0);

    s_list = g3k_ui_pane(body, G3K_COL_SURFACE);
    lv_obj_set_size(s_list, FM_LIST_W, LV_PCT(100));
    lv_obj_set_style_border_side(s_list, LV_BORDER_SIDE_RIGHT, 0);
    lv_obj_set_style_border_color(s_list, G3K_COL_BORDER, 0);
    lv_obj_set_style_border_width(s_list, 1, 0);
    lv_obj_set_flex_flow(s_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_list, 0, 0);

    s_preview = g3k_ui_pane(body, G3K_COL_BG);
    lv_obj_set_flex_grow(s_preview, 1);
    lv_obj_set_height(s_preview, LV_PCT(100));
    lv_obj_remove_flag(s_preview, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(s_preview, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_preview, 0, 0);

    update_hints();
    refresh_dir(NULL);
    render_preview();

    s_poll_tmr = lv_timer_create(sd_poll_cb, 1500, NULL);
    ui_shell_set_app_key_cb(files_key_cb, NULL);
}

void app_files_destroy(void)
{
    cancel_image_preview();
    close_modal();
    if (s_poll_tmr) { lv_timer_delete(s_poll_tmr); s_poll_tmr = NULL; }
    if (s_prev_tmr) { lv_timer_delete(s_prev_tmr); s_prev_tmr = NULL; }
    free(s_img_buf); s_img_buf = NULL;
    free(s_entries); s_entries = NULL;
    free(s_mem);     s_mem     = NULL;

    s_crumb_bar = s_lbl_count = s_btn_scope = s_lbl_scope = NULL;
    s_list = s_preview = s_preview_sc = NULL;
    s_entry_count = 0;
    s_selected = 0;
    s_mem_head = 0;
    if (!ui_shell_is_refreshing()) {
        snprintf(s_cwd, sizeof(s_cwd), "%s", G3K_DIR_ROOT);
        s_root_mode = false;
    }
}
