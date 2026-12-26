#include "apps/app_files.h"
#include "ui/ui_shell.h"
#include "core/fonts.h"
#include "core/theme.h"
#include "core/nextcloud.h"
#include "hal/hal_sdcard.h"
#include "hal/hal_input.h"
#include "hal/hal_audio.h"
#include "app_config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <dirent.h>
#include <unistd.h>
#include <sys/stat.h>
#include "esp_heap_caps.h"
#include "jpeg_decoder.h"

#define FM_MAX_ENTRIES 128

typedef struct {
    char   name[96];
    bool   is_dir;
    size_t size;
} fm_entry_t;

static char s_cwd[256] = G3K_SD_MOUNT;
static char s_next_dir[256] = "";

void app_files_set_next_dir(const char *dir)
{
    if (dir && dir[0]) snprintf(s_next_dir, sizeof(s_next_dir), "%s", dir);
    else s_next_dir[0] = '\0';
}
static fm_entry_t s_entries[FM_MAX_ENTRIES];
static size_t s_entry_count = 0;
static int s_selected = 0;

static lv_obj_t *s_lbl_path = NULL;
static lv_obj_t *s_list     = NULL;
static lv_obj_t *s_preview  = NULL;
static lv_obj_t *s_mkdir_ta = NULL;
static uint8_t  *s_img_buf  = NULL;
static lv_image_dsc_t s_img_dsc;

static void refresh_dir(void);
static void render_preview(void);

static bool has_ext(const char *name, const char *ext)
{
    const char *dot = strrchr(name, '.');
    return dot && (strcasecmp(dot, ext) == 0);
}

static void fmt_size(size_t sz, char *out, size_t n)
{
    if (sz >= 1024 * 1024) snprintf(out, n, "%.1f MB", sz / (1024.0 * 1024.0));
    else if (sz >= 1024)   snprintf(out, n, "%.1f KB", sz / 1024.0);
    else                   snprintf(out, n, "%u B", (unsigned)sz);
}

static void selected_full_path(char *out, size_t n)
{
    if (s_selected < 0 || (size_t)s_selected >= s_entry_count) { out[0] = '\0'; return; }
    snprintf(out, n, "%s/%s", s_cwd, s_entries[s_selected].name);
}

static void do_open_selected(void)
{
    if (s_selected < 0 || (size_t)s_selected >= s_entry_count) return;
    if (s_entries[s_selected].is_dir) {
        char next[360];
        snprintf(next, sizeof(next), "%.255s/%.95s", s_cwd, s_entries[s_selected].name);
        snprintf(s_cwd, sizeof(s_cwd), "%.*s", (int)sizeof(s_cwd) - 1, next);
        s_selected = 0;
        refresh_dir();
        render_preview();
        return;
    }
    const char *nm = s_entries[s_selected].name;
    if (has_ext(nm, ".md") || has_ext(nm, ".txt") || has_ext(nm, ".log") || has_ext(nm, ".csv")) {
        char full[360];
        selected_full_path(full, sizeof(full));
        if (full[0]) ui_shell_open_markdown_file(full);
    }
}

static void do_up_dir(void)
{
    if (strcmp(s_cwd, G3K_SD_MOUNT) == 0) return;
    char *slash = strrchr(s_cwd, '/');
    if (slash && slash > s_cwd) *slash = '\0';
    if (strlen(s_cwd) < strlen(G3K_SD_MOUNT)) strcpy(s_cwd, G3K_SD_MOUNT);
    s_selected = 0;
    refresh_dir();
    render_preview();
}

static void do_upload_nc(void)
{
    if (s_selected < 0 || (size_t)s_selected >= s_entry_count || s_entries[s_selected].is_dir) return;
    char full[360];
    selected_full_path(full, sizeof(full));
    if (full[0]) {
        g3k_nextcloud_upload_file_async(full);
        ui_shell_toast("Uploading...");
    }
}

static void do_delete(void)
{
    if (s_selected < 0 || (size_t)s_selected >= s_entry_count) return;
    char full[360];
    selected_full_path(full, sizeof(full));
    int rc = s_entries[s_selected].is_dir ? rmdir(full) : unlink(full);
    if (rc == 0) {
        ui_shell_toast("Deleted");
        if (s_selected > 0) s_selected--;
        refresh_dir();
        render_preview();
    } else {
        ui_shell_toast("Delete failed");
    }
}

static void on_up_dir(lv_event_t *e)    { (void)e; do_up_dir(); }
static void on_open_md(lv_event_t *e)   { (void)e; do_open_selected(); }
static void on_upload_nc(lv_event_t *e) { (void)e; do_upload_nc(); }
static void on_delete(lv_event_t *e)    { (void)e; do_delete(); }

static void ctx_open(void *ud)    { (void)ud; do_open_selected(); }
static void ctx_up(void *ud)      { (void)ud; do_up_dir(); }
static void ctx_mkdir(void *ud)   { (void)ud; if (s_mkdir_ta) ui_shell_focus_input(s_mkdir_ta); }
static void ctx_upload(void *ud)  { (void)ud; do_upload_nc(); }
static void ctx_refresh(void *ud) { (void)ud; refresh_dir(); render_preview(); }
static void ctx_del(void *ud)     { (void)ud; do_delete(); }

static void open_files_ctx(void)
{
    const g3k_ctx_item_t items[] = {
        { "Open / Edit",         "Enter", ctx_open,    NULL },
        { "Parent Folder",       "Left",  ctx_up,      NULL },
        { "New Folder",          "",      ctx_mkdir,   NULL },
        { "Upload to Nextcloud", "DAV",   ctx_upload,  NULL },
        { "Refresh",             "",      ctx_refresh, NULL },
        { "Delete",              "",      ctx_del,     NULL },
    };
    ui_shell_open_ctx("FILE MANAGER", items, sizeof(items) / sizeof(items[0]));
}

static void on_ctx_btn(lv_event_t *e) { (void)e; open_files_ctx(); }

static void render_preview(void)
{
    if (!s_preview) return;
    const g3k_fonts_t *f = g3k_fonts_get();
    lv_group_t *g = hal_input_get_group();
    lv_obj_clean(s_preview);
    free(s_img_buf); s_img_buf = NULL;

    if (s_selected < 0 || (size_t)s_selected >= s_entry_count) {
        g3k_ui_pane_hdr(s_preview, "INSPECTOR", "", NULL);
        return;
    }
    const fm_entry_t *ent = &s_entries[s_selected];
    char full[360], meta[48];
    selected_full_path(full, sizeof(full));
    if (ent->is_dir) snprintf(meta, sizeof(meta), "DIR");
    else fmt_size(ent->size, meta, sizeof(meta));

    g3k_ui_pane_hdr(s_preview, ent->name, meta, NULL);

    /* Compact square action strip */
    lv_obj_t *acts = g3k_ui_subbar(s_preview);
    if (ent->is_dir) {
        g3k_ui_tab_btn(acts, "Open", true, on_open_md, NULL);
    } else if (has_ext(ent->name, ".md") || has_ext(ent->name, ".txt") || has_ext(ent->name, ".log")) {
        g3k_ui_tab_btn(acts, "Edit", true, on_open_md, NULL);
    }
    if (!ent->is_dir) {
        g3k_ui_tab_btn(acts, "Cloud", false, on_upload_nc, NULL);
    }
    g3k_ui_tab_btn(acts, "Delete", false, on_delete, NULL);

    if (ent->is_dir) return;

    /* Text preview */
    if (has_ext(ent->name, ".md") || has_ext(ent->name, ".txt") ||
        has_ext(ent->name, ".log") || has_ext(ent->name, ".csv") ||
        has_ext(ent->name, ".json")) {
        FILE *fp = fopen(full, "rb");
        if (fp) {
            char buf[2048];
            size_t rd = fread(buf, 1, sizeof(buf) - 1, fp);
            buf[rd] = '\0';
            fclose(fp);

            lv_obj_t *ta = lv_textarea_create(s_preview);
            lv_obj_set_size(ta, LV_PCT(100), LV_PCT(100));
            lv_obj_set_flex_grow(ta, 1);
            lv_obj_set_style_bg_color(ta, G3K_COL_TERM_BG, 0);
            lv_obj_set_style_bg_opa(ta, LV_OPA_COVER, 0);
            lv_obj_set_style_border_width(ta, 0, 0);
            lv_obj_set_style_radius(ta, 0, 0);
            lv_obj_set_style_text_font(ta, f->mono_sm, 0);
            lv_obj_set_style_text_color(ta, G3K_COL_TERM_FG, 0);
            lv_obj_set_style_pad_all(ta, 14, 0);
            lv_textarea_set_text(ta, buf);
            lv_obj_remove_flag(ta, LV_OBJ_FLAG_CLICK_FOCUSABLE);
            if (g) lv_group_remove_obj(ta);
        }
    } else if (has_ext(ent->name, ".jpg") || has_ext(ent->name, ".jpeg")) {
        FILE *fp = fopen(full, "rb");
        if (fp) {
            fseek(fp, 0, SEEK_END);
            long fsz = ftell(fp);
            fseek(fp, 0, SEEK_SET);
            if (fsz > 0 && fsz < 512 * 1024) {
                uint8_t *jpg = heap_caps_malloc((size_t)fsz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                if (jpg) {
                    fread(jpg, 1, (size_t)fsz, fp);
                    esp_jpeg_image_cfg_t jcfg = {
                        .indata = jpg,
                        .indata_size = (uint32_t)fsz,
                        .out_format = JPEG_IMAGE_FORMAT_RGB565,
                        .out_scale = JPEG_IMAGE_SCALE_1_2,
                    };
                    esp_jpeg_image_output_t info = {0};
                    if (esp_jpeg_get_image_info(&jcfg, &info) == ESP_OK && info.output_len > 0) {
                        s_img_buf = heap_caps_malloc(info.output_len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                        if (s_img_buf) {
                            jcfg.outbuf = s_img_buf;
                            jcfg.outbuf_size = (uint32_t)info.output_len;
                            if (esp_jpeg_decode(&jcfg, &info) == ESP_OK) {
                                memset(&s_img_dsc, 0, sizeof(s_img_dsc));
                                s_img_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
                                s_img_dsc.header.cf = LV_COLOR_FORMAT_RGB565;
                                s_img_dsc.header.w = info.width;
                                s_img_dsc.header.h = info.height;
                                s_img_dsc.header.stride = info.width * 2;
                                s_img_dsc.data_size = (uint32_t)(info.width * info.height * 2);
                                s_img_dsc.data = s_img_buf;
                                lv_obj_t *im = lv_image_create(s_preview);
                                lv_image_set_src(im, &s_img_dsc);
                                lv_obj_center(im);
                            }
                        }
                    }
                    free(jpg);
                }
            }
            fclose(fp);
        }
    }
}

static void on_entry_click(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    if (idx < 0 || (size_t)idx >= s_entry_count) return;
    if (s_entries[idx].is_dir && s_selected == idx) {
        do_open_selected();
        return;
    }
    s_selected = idx;
    refresh_dir();
    render_preview();
}

static int cmp_entries(const void *a, const void *b)
{
    const fm_entry_t *ea = (const fm_entry_t *)a;
    const fm_entry_t *eb = (const fm_entry_t *)b;
    if (ea->is_dir != eb->is_dir) return ea->is_dir ? -1 : 1;
    return strcasecmp(ea->name, eb->name);
}

static void refresh_dir(void)
{
    if (!s_list) return;
    const g3k_fonts_t *f = g3k_fonts_get();
    lv_group_t *g = hal_input_get_group();
    lv_label_set_text(s_lbl_path, s_cwd);
    lv_obj_clean(s_list);
    s_entry_count = 0;

    if (!hal_sdcard_is_mounted()) {
        lv_obj_t *l = lv_label_create(s_list);
        lv_label_set_text(l, "No SD card");
        lv_obj_set_style_text_font(l, f->mono_sm, 0);
        lv_obj_set_style_text_color(l, G3K_COL_TEXT_MUTED, 0);
        lv_obj_set_style_pad_all(l, 16, 0);
        s_selected = -1;
        return;
    }

    DIR *d = opendir(s_cwd);
    if (!d) return;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL && s_entry_count < FM_MAX_ENTRIES) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        char full[540];
        snprintf(full, sizeof(full), "%.255s/%.255s", s_cwd, ent->d_name);
        struct stat st;
        if (stat(full, &st) != 0) continue;

        fm_entry_t *it = &s_entries[s_entry_count++];
        snprintf(it->name, sizeof(it->name), "%.*s", (int)sizeof(it->name) - 1, ent->d_name);
        it->is_dir = S_ISDIR(st.st_mode);
        it->size = (size_t)st.st_size;
    }
    closedir(d);

    qsort(s_entries, s_entry_count, sizeof(fm_entry_t), cmp_entries);
    if (s_entry_count == 0) s_selected = -1;
    else if (s_selected < 0 || (size_t)s_selected >= s_entry_count) s_selected = 0;

    for (size_t i = 0; i < s_entry_count; i++) {
        bool foc = ((int)i == s_selected);
        char name[112], sz[24];
        if (s_entries[i].is_dir) {
            snprintf(name, sizeof(name), "/ %.95s", s_entries[i].name);
            snprintf(sz, sizeof(sz), "DIR");
        } else {
            snprintf(name, sizeof(name), "%.95s", s_entries[i].name);
            fmt_size(s_entries[i].size, sz, sizeof(sz));
        }
        lv_obj_t *row = g3k_ui_menu_row(s_list, name, sz, foc, false, 46,
                                        on_entry_click, (void *)(intptr_t)i);
        if (g) lv_group_remove_obj(row);
        if (foc) lv_obj_scroll_to_view(row, LV_ANIM_OFF);
    }
}

static void on_mkdir(lv_event_t *e)
{
    (void)e;
    if (!hal_sdcard_is_mounted() || !s_mkdir_ta) return;
    const char *name = lv_textarea_get_text(s_mkdir_ta);
    if (!name || !name[0]) return;
    char full[360];
    snprintf(full, sizeof(full), "%s/%s", s_cwd, name);
    if (mkdir(full, 0775) == 0) {
        lv_textarea_set_text(s_mkdir_ta, "");
        ui_shell_blur_input();
        refresh_dir();
        render_preview();
    } else {
        ui_shell_toast("Create failed");
    }
}

static bool files_key_cb(uint32_t lv_key, uint8_t mod, uint8_t hid, void *ctx)
{
    (void)mod; (void)hid; (void)ctx;
    if (HAL_IS_MENU_KEY(lv_key, mod, hid)) { open_files_ctx(); return true; }
    if (lv_key == LV_KEY_LEFT || lv_key == LV_KEY_BACKSPACE) { hal_audio_play(HAL_SFX_BACK); do_up_dir(); return true; }
    if (s_entry_count > 0) {
        if (lv_key == LV_KEY_DOWN)  { hal_audio_play(HAL_SFX_NAV); s_selected = (s_selected + 1) % (int)s_entry_count; refresh_dir(); render_preview(); return true; }
        if (lv_key == LV_KEY_UP)    { hal_audio_play(HAL_SFX_NAV); s_selected = (s_selected - 1 + (int)s_entry_count) % (int)s_entry_count; refresh_dir(); render_preview(); return true; }
        if (lv_key == LV_KEY_ENTER) { hal_audio_play(HAL_SFX_CONFIRM); do_open_selected(); return true; }
    }
    return false;
}

void app_files_create(lv_obj_t *parent)
{
    const g3k_fonts_t *f = g3k_fonts_get();
    if (s_next_dir[0]) {
        snprintf(s_cwd, sizeof(s_cwd), "%s", s_next_dir);
        s_next_dir[0] = '\0';
    } else {
        strcpy(s_cwd, G3K_SD_MOUNT);
    }
    s_selected = 0;

    const g3k_hint_t hints[] = {
        { "Up/Down", "Select" },
        { "Enter",   "Open" },
        { "Left",    "Up Dir" },
        { "Alt+Z",   "Menu" },
        { "Esc",     "Exit" },
    };
    ui_shell_set_hints(hints, sizeof(hints) / sizeof(hints[0]));

    lv_obj_t *root = g3k_ui_pane(parent, G3K_COL_BG);
    lv_obj_set_size(root, LV_PCT(100), LV_PCT(100));
    lv_obj_remove_flag(root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(root, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(root, 0, 0);

    /* Square subbar */
    lv_obj_t *sb = g3k_ui_subbar(root);
    g3k_ui_tab_btn(sb, "..", false, on_up_dir, NULL);

    s_lbl_path = lv_label_create(sb);
    lv_label_set_text(s_lbl_path, s_cwd);
    lv_obj_set_style_text_font(s_lbl_path, f->mono_sm, 0);
    lv_obj_set_style_text_color(s_lbl_path, G3K_COL_TEXT, 0);
    lv_obj_set_flex_grow(s_lbl_path, 1);

    s_mkdir_ta = g3k_ui_input(sb, "New folder", false);
    lv_obj_set_size(s_mkdir_ta, 180, 30);
    lv_obj_add_event_cb(s_mkdir_ta, on_mkdir, LV_EVENT_READY, NULL);
    g3k_ui_tab_btn(sb, "+ Dir", false, on_mkdir, NULL);
    g3k_ui_tab_btn(sb, "Menu", false, on_ctx_btn, NULL);

    /* Edge-to-edge split body */
    lv_obj_t *body = g3k_ui_pane(root, G3K_COL_BG);
    lv_obj_set_size(body, LV_PCT(100), LV_PCT(100));
    lv_obj_set_flex_grow(body, 1);
    lv_obj_remove_flag(body, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(body, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(body, 0, 0);

    /* Left file list (460px) */
    s_list = g3k_ui_pane(body, G3K_COL_SURFACE);
    lv_obj_set_size(s_list, 460, LV_PCT(100));
    lv_obj_set_style_border_side(s_list, LV_BORDER_SIDE_RIGHT, 0);
    lv_obj_set_style_border_color(s_list, G3K_COL_BORDER, 0);
    lv_obj_set_style_border_width(s_list, 1, 0);
    lv_obj_set_flex_flow(s_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_list, 0, 0);

    /* Right inspector / preview */
    s_preview = g3k_ui_pane(body, G3K_COL_BG);
    lv_obj_set_flex_grow(s_preview, 1);
    lv_obj_set_height(s_preview, LV_PCT(100));
    lv_obj_remove_flag(s_preview, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(s_preview, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_preview, 0, 0);

    refresh_dir();
    render_preview();
    ui_shell_set_app_key_cb(files_key_cb, NULL);
}

void app_files_destroy(void)
{
    free(s_img_buf); s_img_buf = NULL;
    s_lbl_path = s_list = s_preview = s_mkdir_ta = NULL;
    strcpy(s_cwd, G3K_SD_MOUNT);
    s_entry_count = 0;
    s_selected = 0;
    memset(s_entries, 0, sizeof(s_entries));
}
