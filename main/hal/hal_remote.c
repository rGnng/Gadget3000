#include "hal/hal_remote.h"
#include "hal/hal_input.h"
#include "hal/hal_power.h"
#include "hal/hal_audio.h"
#include "core/sys_state.h"
#include "ui/ui_shell.h"

#include <stdio.h>
#include <string.h>
#include "bsp/esp-bsp.h"
#include "esp_timer.h"
#include "esp_log.h"

static const char *TAG = "hal_remote";

#define REPEAT_DELAY_US   380000LL
#define REPEAT_PERIOD_US  110000LL

/* Previous report state for edge detection */
static uint8_t  s_prev_kbd[6]      = {0};
static uint16_t s_prev_cons[2]     = {0};
static uint8_t  s_prev_mouse_btn   = 0;

/* Software key-repeat state */
static esp_timer_handle_t s_rep_timer = NULL;
static uint8_t  s_rep_kind   = 0; /* 0=none, 1=kbd, 2=consumer */
static uint8_t  s_rep_mod    = 0;
static uint16_t s_rep_code   = 0;

/* Async UI action payload (dispatched safely on LVGL thread) */
typedef enum {
    REM_UI_NONE = 0,
    REM_UI_VOL_DELTA,
    REM_UI_MUTE_TOGGLE,
    REM_UI_OPEN_APP,
    REM_UI_SEARCH_KEY,
} rem_ui_act_t;

typedef struct {
    rem_ui_act_t act;
    int          param;
} rem_ui_msg_t;

static void rem_ui_async_cb(void *arg)
{
    rem_ui_msg_t *m = (rem_ui_msg_t *)arg;
    if (!m) return;
    rem_ui_act_t act = m->act;
    int param = m->param;
    free(m);

    if (act == REM_UI_VOL_DELTA) {
        g3k_state_lock();
        int v = g3k_state_get()->settings.sound_volume + param;
        if (v < 0) v = 0;
        if (v > 100) v = 100;
        g3k_state_get()->settings.sound_volume = v;
        if (v > 0) g3k_state_get()->settings.sound_enabled = true;
        bool en = g3k_state_get()->settings.sound_enabled;
        g3k_state_unlock();
        hal_audio_apply_settings(en, v);
        hal_audio_play(HAL_SFX_NAV);
        g3k_state_save_settings();
        char msg[24];
        snprintf(msg, sizeof(msg), "Volume %d%%", v);
        ui_shell_toast(msg);
    } else if (act == REM_UI_MUTE_TOGGLE) {
        g3k_state_lock();
        bool en = !g3k_state_get()->settings.sound_enabled;
        g3k_state_get()->settings.sound_enabled = en;
        int v = g3k_state_get()->settings.sound_volume;
        g3k_state_unlock();
        hal_audio_apply_settings(en, v);
        if (en) hal_audio_play(HAL_SFX_NAV);
        g3k_state_save_settings();
        ui_shell_toast(en ? "Sound On" : "Muted");
    } else if (act == REM_UI_OPEN_APP) {
        g3k_app_id_t target = (g3k_app_id_t)param;
        if (ui_shell_current_app() == target) {
            if (target == G3K_APP_VIDEO) {
                hal_input_push_hid_key(0, 0x09); /* 'f' toggle fullscreen */
            }
        } else {
            hal_audio_play(HAL_SFX_CONFIRM);
            ui_shell_open_app(target);
        }
    } else if (act == REM_UI_SEARCH_KEY) {
        if (ui_shell_current_app() == G3K_APP_FILES) {
            hal_input_push_hid_key(0, 0x38); /* '/' toggle /Gadget3000 <-> / */
        } else {
            hal_input_push_hid_key(HAL_MOD_LALT, 0x1D); /* Alt+Z menu/settings */
        }
    }
}

static void post_ui_action(rem_ui_act_t act, int param)
{
    rem_ui_msg_t *m = (rem_ui_msg_t *)malloc(sizeof(rem_ui_msg_t));
    if (!m) return;
    m->act   = act;
    m->param = param;
    if (bsp_display_lock(50)) {
        lv_async_call(rem_ui_async_cb, m);
        bsp_display_unlock();
    } else {
        free(m);
    }
}

static void push_hid(uint8_t mod, uint8_t hid, bool is_repeat)
{
    if (is_repeat) hal_input_push_hid_repeat(mod, hid);
    else           hal_input_push_hid_key(mod, hid);
}

static bool is_consumer_repeatable(uint16_t usage)
{
    switch (usage) {
    case 0x0042: /* Up */
    case 0x0043: /* Down */
    case 0x0044: /* Left */
    case 0x0045: /* Right */
    case 0x00E9: /* Vol+ */
    case 0x00EA: /* Vol- */
    case 0x009C: /* Ch+ (PgUp) */
    case 0x009D: /* Ch- (PgDn) */
        return true;
    default:
        return false;
    }
}

static bool is_kbd_repeatable(uint8_t kc)
{
    switch (kc) {
    case 0x2A: /* Backspace / Del */
    case 0x4C: /* Forward Delete */
    case 0x4F: /* Right */
    case 0x50: /* Left */
    case 0x51: /* Down */
    case 0x52: /* Up */
    case 0x4B: /* PgUp */
    case 0x4E: /* PgDn */
        return true;
    default:
        return false;
    }
}

static void dispatch_consumer_usage(uint16_t usage, bool is_repeat)
{
    /* Power / Power 2 toggles Sleep <-> Wake directly */
    if (usage == 0x0030) {
        if (is_repeat) return;
        if (hal_power_get_state() == HAL_PWR_SLEEP) {
            hal_power_note_activity();
        } else {
            hal_power_sleep_manual();
        }
        return;
    }

    /* Any other key wakes from Sleep (swallowing the wake press) */
    if (hal_power_wake_if_asleep()) return;

    switch (usage) {
    case 0x0042: push_hid(0, 0x52, is_repeat); break; /* Up */
    case 0x0043: push_hid(0, 0x51, is_repeat); break; /* Down */
    case 0x0044: push_hid(0, 0x50, is_repeat); break; /* Left */
    case 0x0045: push_hid(0, 0x4F, is_repeat); break; /* Right */
    case 0x0041: hal_input_push_hid_key(0, 0x28); break; /* OK -> Enter */
    case 0x0224: hal_input_push_hid_key(0, 0x29); break; /* Back -> Esc */
    case 0x0223: hal_input_push_hid_key(HAL_MOD_LALT, 0x14); break; /* Home -> Alt+Q */
    case 0x0040: hal_input_push_hid_key(HAL_MOD_LALT, 0x1D); break; /* Menu -> Alt+Z */
    case 0x009C: push_hid(0, 0x4B, is_repeat); break; /* Ch+ -> PgUp */
    case 0x009D: push_hid(0, 0x4E, is_repeat); break; /* Ch- -> PgDn */
    case 0x00CD: hal_input_push_hid_key(0, 0x2C); break; /* Play/Pause -> Space */
    case 0x00B5: hal_input_push_hid_key(0, 0x2B); break; /* Next -> Tab */
    case 0x00B6: hal_input_push_hid_key(HAL_MOD_LSHIFT, 0x2B); break; /* Prev -> Shift+Tab */
    case 0x00E9: post_ui_action(REM_UI_VOL_DELTA, +10); break; /* Vol+ */
    case 0x00EA: post_ui_action(REM_UI_VOL_DELTA, -10); break; /* Vol- */
    case 0x00E2: if (!is_repeat) post_ui_action(REM_UI_MUTE_TOGGLE, 0); break; /* Mute */
    case 0x0196: if (!is_repeat) post_ui_action(REM_UI_OPEN_APP, G3K_APP_VIDEO); break; /* Browser -> Media */
    case 0x0183: if (!is_repeat) post_ui_action(REM_UI_OPEN_APP, G3K_APP_FILES); break; /* Music -> Files */
    case 0x0221: if (!is_repeat) post_ui_action(REM_UI_SEARCH_KEY, 0); break; /* Search */
    case 0x00CF: /* Voice key: intentionally ignored (ATVV disabled) */ break;
    default:
        ESP_LOGI(TAG, "Unmapped Consumer Usage: 0x%04X", (unsigned)usage);
        break;
    }
}

static void stop_repeat(void)
{
    s_rep_kind = 0;
    s_rep_code = 0;
    if (s_rep_timer) {
        esp_timer_stop(s_rep_timer);
    }
}

static void arm_repeat(uint8_t kind, uint8_t mod, uint16_t code)
{
    s_rep_kind = kind;
    s_rep_mod  = mod;
    s_rep_code = code;
    if (s_rep_timer) {
        esp_timer_stop(s_rep_timer);
        esp_timer_start_once(s_rep_timer, REPEAT_DELAY_US);
    }
}

static void rep_timer_cb(void *arg)
{
    (void)arg;
    if (s_rep_kind == 1 && s_rep_code != 0) {
        hal_input_push_hid_repeat(s_rep_mod, (uint8_t)s_rep_code);
        esp_timer_start_once(s_rep_timer, REPEAT_PERIOD_US);
    } else if (s_rep_kind == 2 && s_rep_code != 0) {
        dispatch_consumer_usage(s_rep_code, true);
        esp_timer_start_once(s_rep_timer, REPEAT_PERIOD_US);
    }
}

void hal_remote_init(void)
{
    if (!s_rep_timer) {
        const esp_timer_create_args_t args = {
            .callback = rep_timer_cb,
            .arg = NULL,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "rem_rep",
        };
        esp_timer_create(&args, &s_rep_timer);
    }
}

void hal_remote_on_disconnect(void)
{
    stop_repeat();
    memset(s_prev_kbd, 0, sizeof(s_prev_kbd));
    memset(s_prev_cons, 0, sizeof(s_prev_cons));
    if (s_prev_mouse_btn & 1) {
        hal_input_push_mouse(0, 0, false, 0);
    }
    s_prev_mouse_btn = 0;
}

static void handle_kbd_report(const uint8_t *data, size_t len)
{
    if (len < 8) return;
    uint8_t mod = data[0];
    const uint8_t *keys = &data[2];

    uint8_t newest_rep = 0;
    for (int i = 0; i < 6; i++) {
        uint8_t kc = keys[i];
        if (kc == 0 || kc == 0x01) continue;
        bool was_down = false;
        for (int j = 0; j < 6; j++) {
            if (s_prev_kbd[j] == kc) { was_down = true; break; }
        }
        if (!was_down) {
            hal_input_push_hid_key(mod, kc);
            if (is_kbd_repeatable(kc)) newest_rep = kc;
        }
    }

    memcpy(s_prev_kbd, keys, 6);

    if (newest_rep) {
        arm_repeat(1, mod, newest_rep);
    } else if (s_rep_kind == 1) {
        bool still_held = false;
        for (int i = 0; i < 6; i++) {
            if (keys[i] == (uint8_t)s_rep_code) { still_held = true; break; }
        }
        if (!still_held) stop_repeat();
    }
}

static void handle_consumer_report(const uint8_t *data, size_t len)
{
    if (len < 2) return;
    uint16_t cur[2] = {0, 0};
    cur[0] = (uint16_t)(data[0] | ((uint16_t)data[1] << 8));
    if (len >= 4) {
        cur[1] = (uint16_t)(data[2] | ((uint16_t)data[3] << 8));
    }

    uint16_t newest_rep = 0;
    for (int i = 0; i < 2; i++) {
        uint16_t u = cur[i];
        if (u == 0) continue;
        if (u != s_prev_cons[0] && u != s_prev_cons[1]) {
            dispatch_consumer_usage(u, false);
            if (is_consumer_repeatable(u)) newest_rep = u;
        }
    }

    s_prev_cons[0] = cur[0];
    s_prev_cons[1] = cur[1];

    if (newest_rep) {
        arm_repeat(2, 0, newest_rep);
    } else if (s_rep_kind == 2) {
        if (cur[0] != s_rep_code && cur[1] != s_rep_code) {
            stop_repeat();
        }
    }
}

static void handle_mouse_report(const uint8_t *data, size_t len)
{
    if (len < 3) return;
    uint8_t btn   = data[0];
    int8_t  dx    = (int8_t)data[1];
    int8_t  dy    = (int8_t)data[2];
    int8_t  wheel = (len >= 4) ? (int8_t)data[3] : 0;

    if (hal_input_dispatch_raw_mouse(btn & 0x07, dx, dy, wheel)) {
        s_prev_mouse_btn = btn;
        return;
    }

    bool left_now  = (btn & 0x01) != 0;
    bool left_prev = (s_prev_mouse_btn & 0x01) != 0;
    bool right_rise = ((btn & 0x02) != 0) && ((s_prev_mouse_btn & 0x02) == 0);
    s_prev_mouse_btn = btn;

    if (dx != 0 || dy != 0 || wheel != 0) {
        /* Air Mouse movement: scale 2x for 1280x720 landscape screen */
        hal_input_push_mouse((int)dx * 2, (int)dy * 2, left_now, wheel);
        return;
    }

    if (right_rise) {
        hal_input_push_hid_key(0, 0x29); /* Right click -> Esc */
        return;
    }

    /* Smart Air Mouse OK fallback: if cursor is hidden (accidental Mouse button toggle),
     * map Left Button press to Enter/OK so navigation never breaks. */
    if (!hal_input_is_mouse_active()) {
        if (left_now && !left_prev) {
            hal_input_push_hid_key(0, 0x28); /* Enter */
        }
        return;
    }

    hal_input_push_mouse(0, 0, left_now, 0);
}

void hal_remote_on_hid_report(uint8_t report_id, const uint8_t *data, size_t len)
{
    if (!data || len == 0) return;
    ESP_LOGD(TAG, "HID report id=%u len=%u b0=%02X b1=%02X b2=%02X",
             (unsigned)report_id, (unsigned)len,
             data[0], len > 1 ? data[1] : 0, len > 2 ? data[2] : 0);

    switch (report_id) {
    case 1: handle_kbd_report(data, len); break;
    case 2: handle_consumer_report(data, len); break;
    case 3: handle_mouse_report(data, len); break;
    default:
        /* Heuristic fallback if peer lacks Report Reference descriptor */
        if (len == 8)      handle_kbd_report(data, len);
        else if (len == 5 || len == 2) handle_consumer_report(data, len);
        else if (len == 4 || len == 3) handle_mouse_report(data, len);
        break;
    }
}
