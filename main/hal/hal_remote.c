#include "hal/hal_remote.h"
#include "hal/hal_input.h"
#include "hal/hal_power.h"

#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/portmacro.h"
#include "esp_timer.h"
#include "esp_log.h"

static const char *TAG = "hal_remote";

#define REPEAT_DELAY_US    380000LL
#define REPEAT_PERIOD_US   110000LL
#define BACK_LONG_HOLD_US  650000LL

/* Previous report state for edge detection */
static uint8_t  s_prev_kbd[6]    = {0};
static uint16_t s_prev_cons[2]   = {0};
static uint8_t  s_prev_mouse_btn = 0;

/* Software key-repeat state */
static esp_timer_handle_t s_rep_timer = NULL;
static uint8_t  s_rep_kind = 0; /* 0=none, 1=kbd, 2=consumer */
static uint16_t s_rep_code = 0;

/* Back button short-press (Esc) vs long-press (Alt+Q) state */
static portMUX_TYPE       s_back_mux        = portMUX_INITIALIZER_UNLOCKED;
static esp_timer_handle_t s_back_timer      = NULL;
static uint8_t            s_back_kind       = 0; /* 0=none, 1=kbd(0x29), 2=consumer(0x0224) */
static bool               s_back_long_fired = false;

static void back_press_begin(uint8_t kind)
{
    if (hal_power_wake_if_asleep()) return;
    portENTER_CRITICAL(&s_back_mux);
    s_back_kind       = kind;
    s_back_long_fired = false;
    portEXIT_CRITICAL(&s_back_mux);
    if (s_back_timer) {
        esp_timer_stop(s_back_timer);
        esp_timer_start_once(s_back_timer, BACK_LONG_HOLD_US);
    }
}

static void back_press_end(uint8_t kind)
{
    bool send_short_esc = false;
    portENTER_CRITICAL(&s_back_mux);
    if (s_back_kind == kind) {
        send_short_esc    = !s_back_long_fired;
        s_back_kind       = 0;
        s_back_long_fired = false;
    }
    portEXIT_CRITICAL(&s_back_mux);
    if (s_back_timer) {
        esp_timer_stop(s_back_timer);
    }
    if (send_short_esc) {
        hal_input_push_remote_key(LV_KEY_ESC, 0, 0x29);
    }
}

static void back_timer_cb(void *arg)
{
    (void)arg;
    bool fire = false;
    portENTER_CRITICAL(&s_back_mux);
    if (s_back_kind != 0 && !s_back_long_fired) {
        s_back_long_fired = true;
        fire = true;
    }
    portEXIT_CRITICAL(&s_back_mux);
    if (fire) {
        hal_input_push_remote_key('q', HAL_MOD_LALT, 0x14); /* Long-press Back -> Alt+Q */
    }
}

static void push_rem(uint32_t lv_key, uint8_t mod, uint8_t hid, bool is_repeat)
{
    if (is_repeat) hal_input_push_remote_repeat(lv_key, mod, hid);
    else           hal_input_push_remote_key(lv_key, mod, hid);
}

static bool is_kbd_repeatable(uint8_t kc)
{
    switch (kc) {
    case 0x4F: /* Right */
    case 0x50: /* Left */
    case 0x51: /* Down */
    case 0x52: /* Up */
    case 0x4B: /* PgUp / Ch+ */
    case 0x4E: /* PgDn / Ch- */
    case 0x80: /* Vol+ */
    case 0x81: /* Vol- */
        return true;
    default:
        return false;
    }
}

static bool is_consumer_repeatable(uint16_t usage)
{
    switch (usage) {
    case 0x0042: /* Up */
    case 0x0043: /* Down */
    case 0x0044: /* Left */
    case 0x0045: /* Right */
    case 0x009C: /* Ch+ (PgUp) */
    case 0x009D: /* Ch- (PgDn) */
    case 0x00E9: /* Vol+ (passthrough to ELF) */
    case 0x00EA: /* Vol- (passthrough to ELF) */
        return true;
    default:
        return false;
    }
}

static void dispatch_kbd_code(uint8_t kc, bool is_repeat)
{
    if (hal_power_wake_if_asleep()) return;

    switch (kc) {
    case 0x52: push_rem(LV_KEY_UP,        0,            0x52, is_repeat); break; /* Up */
    case 0x51: push_rem(LV_KEY_DOWN,      0,            0x51, is_repeat); break; /* Down */
    case 0x50: push_rem(LV_KEY_LEFT,      0,            0x50, is_repeat); break; /* Left */
    case 0x4F: push_rem(LV_KEY_RIGHT,     0,            0x4F, is_repeat); break; /* Right */
    case 0x28:
    case 0x58: if (!is_repeat) push_rem(LV_KEY_ENTER, 0,            0x28, false); break; /* OK -> Enter */
    case 0x29: if (!is_repeat) back_press_begin(1); break; /* Back -> short Esc / long Alt+Q */
    case 0x65: if (!is_repeat) push_rem('z',          HAL_MOD_LALT, 0x1D, false); break; /* Menu -> Alt+Z */
    case 0x4B: push_rem(HAL_KEY_PGUP,     0,            0x4B, is_repeat); break; /* Ch+ -> PgUp */
    case 0x4E: push_rem(HAL_KEY_PGDN,     0,            0x4E, is_repeat); break; /* Ch- -> PgDn */
    case 0x80: push_rem(HAL_KEY_VOL_UP,   0,            0x80, is_repeat); break; /* Vol+ -> ELF passthrough */
    case 0x81: push_rem(HAL_KEY_VOL_DOWN, 0,            0x81, is_repeat); break; /* Vol- -> ELF passthrough */
    case 0x7F: if (!is_repeat) push_rem(HAL_KEY_MUTE, 0,            0x7F, false); break; /* Mute -> ELF passthrough */
    default:
        ESP_LOGD(TAG, "Ignored remote KBD code: 0x%02X", (unsigned)kc);
        break;
    }
}

static void dispatch_consumer_usage(uint16_t usage, bool is_repeat)
{
    /* Power button toggles Sleep <-> Wake */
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
    case 0x0042: push_rem(LV_KEY_UP,        0,            0x52, is_repeat); break; /* Up */
    case 0x0043: push_rem(LV_KEY_DOWN,      0,            0x51, is_repeat); break; /* Down */
    case 0x0044: push_rem(LV_KEY_LEFT,      0,            0x50, is_repeat); break; /* Left */
    case 0x0045: push_rem(LV_KEY_RIGHT,     0,            0x4F, is_repeat); break; /* Right */
    case 0x0041: if (!is_repeat) push_rem(LV_KEY_ENTER, 0,            0x28, false); break; /* OK -> Enter */
    case 0x0224: if (!is_repeat) back_press_begin(2); break; /* Back -> short Esc / long Alt+Q */
    case 0x0040: if (!is_repeat) push_rem('z',          HAL_MOD_LALT, 0x1D, false); break; /* Menu -> Alt+Z */
    case 0x009C: push_rem(HAL_KEY_PGUP,     0,            0x4B, is_repeat); break; /* Ch+ -> PgUp */
    case 0x009D: push_rem(HAL_KEY_PGDN,     0,            0x4E, is_repeat); break; /* Ch- -> PgDn */
    case 0x00E9: push_rem(HAL_KEY_VOL_UP,   0,            0x80, is_repeat); break; /* Vol+ -> ELF passthrough */
    case 0x00EA: push_rem(HAL_KEY_VOL_DOWN, 0,            0x81, is_repeat); break; /* Vol- -> ELF passthrough */
    case 0x00E2: if (!is_repeat) push_rem(HAL_KEY_MUTE, 0,            0x7F, false); break; /* Mute -> ELF passthrough */
    default:
        /* Home (0x0223), bottom 6 keys (Play/Next/Prev/Browser/Music/Search), Voice (0x00CF): intentionally unmapped */
        ESP_LOGD(TAG, "Ignored remote Consumer Usage: 0x%04X", (unsigned)usage);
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

static void arm_repeat(uint8_t kind, uint16_t code)
{
    s_rep_kind = kind;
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
        dispatch_kbd_code((uint8_t)s_rep_code, true);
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
    if (!s_back_timer) {
        const esp_timer_create_args_t args = {
            .callback = back_timer_cb,
            .arg = NULL,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "rem_back",
        };
        esp_timer_create(&args, &s_back_timer);
    }
}

void hal_remote_on_disconnect(void)
{
    stop_repeat();
    if (s_back_timer) esp_timer_stop(s_back_timer);
    portENTER_CRITICAL(&s_back_mux);
    s_back_kind       = 0;
    s_back_long_fired = false;
    portEXIT_CRITICAL(&s_back_mux);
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
            dispatch_kbd_code(kc, false);
            if (is_kbd_repeatable(kc)) newest_rep = kc;
        }
    }

    bool back_still_down = false;
    for (int i = 0; i < 6; i++) {
        if (keys[i] == 0x29) { back_still_down = true; break; }
    }
    if (!back_still_down) {
        back_press_end(1);
    }

    memcpy(s_prev_kbd, keys, 6);

    if (newest_rep) {
        arm_repeat(1, newest_rep);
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

    if (cur[0] != 0x0224 && cur[1] != 0x0224) {
        back_press_end(2);
    }

    s_prev_cons[0] = cur[0];
    s_prev_cons[1] = cur[1];

    if (newest_rep) {
        arm_repeat(2, newest_rep);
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

    bool left_now   = (btn & 0x01) != 0;
    bool left_prev  = (s_prev_mouse_btn & 0x01) != 0;
    bool right_rise = ((btn & 0x02) != 0) && ((s_prev_mouse_btn & 0x02) == 0);
    s_prev_mouse_btn = btn;

    if (dx != 0 || dy != 0 || wheel != 0) {
        /* Air Mouse movement: scale 2x for 1280x720 landscape screen */
        hal_input_push_mouse((int)dx * 2, (int)dy * 2, left_now, wheel);
        return;
    }

    if (right_rise) {
        hal_input_push_remote_key(LV_KEY_ESC, 0, 0x29); /* Right click -> Back/Esc */
        return;
    }

    /* Smart Air Mouse OK fallback when cursor is hidden */
    if (!hal_input_is_mouse_active()) {
        if (left_now && !left_prev) {
            hal_input_push_remote_key(LV_KEY_ENTER, 0, 0x28); /* Left click -> OK/Enter */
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
        if (len == 8)                  handle_kbd_report(data, len);
        else if (len == 5 || len == 2) handle_consumer_report(data, len);
        else if (len == 4 || len == 3) handle_mouse_report(data, len);
        break;
    }
}
