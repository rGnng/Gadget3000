"""Include the launcher UI and notes branch without pulling in other apps' actions."""
from pathlib import Path

source = (Path(__file__).resolve().parents[2] / "main/ui/ui_launcher.c").read_text()


def include(start, end):
    i = source.index(start)
    print(source[i:source.index(end, i)])


include("typedef struct {\n    g3k_app_id_t id;", "#define L_BLE_UUID_FFE1")
include("typedef enum {\n    SUB_ACT_MD_NEW_TABLE", "typedef enum {\n    EDIT_FIELD_NONE")
include("typedef struct {\n    const char *section;", "    case G3K_APP_SERIAL: {")
print("default: break; } }")
include("static lv_obj_t *s_empty_hint;", "static void on_left_click(")
include("static void launcher_poll_cb(", "    ui_shell_set_app_key_cb(launcher_key_cb,")
print("}")
include("void ui_launcher_destroy(void)", "    close_edit_modal();")
print(source[source.rindex("    for (size_t i = 0; i < LAUNCHER_MAX; i++) {"):])
