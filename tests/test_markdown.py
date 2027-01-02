"""Host checks for Markdown appearance changes, save failures and sync retargeting."""
from pathlib import Path
import subprocess
import tempfile

main = Path(__file__).resolve().parents[1] / "main"
md = (main / "apps/app_markdown.c").read_text()
settings = (main / "apps/app_settings.c").read_text()
ui = (main / "ui/ui_shell.c").read_text()


def section(s, start, end):
    i = s.index(start)
    return s[i:s.index(end, i)]


program = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <ctype.h>
typedef int g3k_theme_id_t, unsaved_act_t;
enum { G3K_APP_MARKDOWN, G3K_THEME_GRAY, G3K_THEME_AQUA, MD_MODE_TEXT,
       MD_MODE_TABLE, UNSAVED_ACT_NONE };
static struct { struct { int theme,font_delta; } settings; } state;
static int theme=G3K_THEME_GRAY, delta=9, s_cur_app=G3K_APP_MARKDOWN;
static int s_mode, s_fn_after_act=UNSAVED_ACT_NONE, s_workspace=1, s_editor=1;
static char s_cur_path[520],s_cur_dir[512],s_cur_fname[256],s_confirm_overwrite[520];
static const char *s_fn_ta="B", *s_doc_buf="table edits";
static bool s_doc_dirty,s_doc_truncated,s_is_new_file,fail_sync,s_fn_save_now=true;
#define g3k_state_get() (&state)
#define g3k_state_lock()
#define g3k_state_unlock()
#define g3k_state_save_settings()
#define ui_shell_current_app() s_cur_app
#define ui_shell_toast(...)
#define set_fn_err(...)
#define render_panel()
#define ui_shell_refresh_theme() assert(false)
#define ui_shell_refresh_fonts() assert(false)
static int g3k_fonts_get_delta(void) { return delta; }
static void g3k_fonts_set_delta(int d) { delta=d; }
static int g3k_theme_get(void) { return theme; }
static void g3k_theme_set(int t) { theme=t; }
#define apply_shell_styles()
#define g3k_fonts_release_old()
#define G3K_DIR_NOTES "."
#define G3K_SD_MOUNT "./card"
#define hal_audio_play(...)
#define hal_sdcard_is_mounted() true
#define hal_sdcard_ensure_default_dirs()
#define ESP_LOGI(...)
#define ESP_LOGE(...)
#define g3k_nextcloud_notify_dirty()
#define sync_doc_from_active_view() true
#define ui_editor_write_file(ed,f,n) (fputs("text edits",f)>=0)
#define ui_editor_clear_dirty(...)
#define update_top_header()
#define lv_textarea_get_text(t) (t)
#define make_default_stem(...) assert(false)
#define strip_md_ext(s)
#define trim_inplace(s)
#define close_fn_dialog(x) (s_confirm_overwrite[0]=0)
#define exec_deferred_unsaved_act(x) assert(false)
#define restore_editor_focus()
#define fsync(fd) (fail_sync ? -1 : fsync(fd))
""" + section(settings, "static void cycle_theme(", "static void set_brightness_val(") + r"""
static void after_document_close(void) {
""" + section(ui, "    if (s_cur_app == G3K_APP_MARKDOWN) {\n        /* Only replace", "    s_cur_app = app_id;") + r"""
}
""" + section(md, "static bool path_fits_editor(", "static bool load_file_path(") + section(
    md, "static bool write_document(", "static void do_new(void);"
) + section(md, "static void confirm_fn_dialog(", "static void fn_dialog_commit_cb(") + section(
    md, "bool app_markdown_has_path(", "static bool md_exit_guard_cb("
) + r"""
static void check(const char *name,const char *expected) {
    char buf[64]={0};
    FILE *f=fopen(name,"rb");
    assert(f && fread(buf,1,sizeof buf,f)==strlen(expected) && !strcmp(buf,expected));
    fclose(f);
}
int main(void) {
    state.settings.theme=theme;
    state.settings.font_delta=delta;
    for(int table=0;table<=1;table++) {
        s_mode=table?MD_MODE_TABLE:MD_MODE_TEXT;
        commit_opened_path("./A.md");
        s_doc_dirty=true;
        int prior=theme, size=delta;
        cycle_theme();
        cycle_font_size();
        assert(theme==prior && delta==size && s_doc_dirty);
        FILE *f=fopen("B.md","wb");
        assert(f && fputs("keep",f)>=0 && !fclose(f));
        confirm_fn_dialog();
        assert(s_confirm_overwrite[0]);
        fail_sync=true;
        confirm_fn_dialog();
        assert(s_doc_dirty && !strcmp(s_cur_path,"./A.md"));
        fail_sync=false;
        assert(write_document(NULL));
        check("B.md","keep");
        check("A.md",table?"table edits":"text edits");
        s_doc_dirty=true;
        app_markdown_retarget("./A.md","./A_conflict_date.md");
        assert(s_doc_dirty && write_document(NULL));
        check("A_conflict_date.md",table?"table edits":"text edits");
        after_document_close();
        assert(theme!=prior && delta!=size);
    }
    puts("Text and table edits survived settings changes, failed Save As and conflict retargeting");
}
"""
with tempfile.TemporaryDirectory() as folder:
    subprocess.run(["cc", "-std=gnu11", "-Werror=implicit-function-declaration",
                    "-x", "c", "-", "-o", "check"], input=program, cwd=folder, text=True, check=True)
    subprocess.run(["./check"], cwd=folder, check=True)

# Exercise both refresh loops without requiring an LVGL display.
editor = (main / "ui/ui_editor.c").read_text()
fences = r"""
#include <assert.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stddef.h>
typedef struct { const char *buf; } line_t;
typedef struct {
    line_t *lines;
    size_t top_line, line_cnt;
    int32_t vis_rows;
    bool md_render;
} ui_editor_t;
static int draws, checks;
#define sync_gutter_width(...)
#define update_cursor_pos(...)
""" + section(editor, "static bool is_fence_line(", "static bool is_hr_line(") + r"""
static void render_row(ui_editor_t *ed, int32_t slot, const bool *state) {
    assert(state && *state==(ed->md_render && is_line_in_code_fence(ed,ed->top_line+slot)));
    draws++;
}
static bool count_fence(const char *s) { checks++; return is_fence_line(s); }
#define is_fence_line count_fence
""" + section(editor, "static void refresh_from_slot(", "/* ---------- Editing Operations") + r'''
int main(void) {
    line_t lines[]={{"prefix"},{"  ~~~"},{"code"},{"~~~"},{"paragraph"},{"   \x60\x60\x60"},{"code"}};
    ui_editor_t ed={lines,2,7,6,true};
    ui_editor_refresh_all(&ed);
    assert(draws==6 && checks==5);
    draws=checks=0;
    lines[1].buf="changed";
    refresh_from_slot(&ed,2);
    assert(draws==4 && checks==3);
    ed.md_render=false;
    draws=checks=0;
    ui_editor_refresh_all(&ed);
    assert(draws==6 && !checks);
    puts("Full and partial Markdown redraws matched per-line code fence checks");
}
'''
with tempfile.TemporaryDirectory() as folder:
    subprocess.run(["cc", "-std=gnu11", "-x", "c", "-", "-o", "check"],
                   input=fences, cwd=folder, text=True, check=True)
    subprocess.run(["./check"], cwd=folder, check=True)
