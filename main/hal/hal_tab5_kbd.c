#include "hal/hal_tab5_kbd.h"
#include "hal/hal_input.h"
#include "hal/hal_power.h"
#include "core/sys_state.h"
#include "core/nextcloud.h"
#include "core/caldav.h"
#include "app_config.h"

#include <math.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/i2c_master.h"
#include "driver/gpio.h"
#include "bsp/m5stack_tab5.h"
#include "esp_timer.h"
#include "esp_log.h"

static const char *TAG = "hal_tab5_kbd";

/* Tab5 Keyboard I2C Registers (M5STACK-A164 Protocol V1.0)
 * We use KEY_EVENT mode (0x00, reg 0x20) instead of HID mode (0x01, reg 0x30) because
 * M5Tab5-Keyboard-Internal-FW's convert_to_hid() omits `modifier_mask |` on all symbol
 * keys (including '[' and ']'), dropping Ctrl/Alt. Decoding the 5x14 raw matrix on host
 * preserves all Ctrl/Alt/Shift chords, enables one-handed sticky latches with Left-LED
 * indicators, and provides real key-up and auto-repeat. */
#define KBD_REG_INT_CFG    0x00 /* bit0: key_event_en, bit1: hid_en, bit2: char_en */
#define KBD_REG_INT_STA    0x01
#define KBD_REG_EVENT_NUM  0x02
#define KBD_REG_BRIGHTNESS 0x03
#define KBD_REG_MODE       0x10 /* 0:Key Event (Normal), 1:HID, 2:Character */
#define KBD_REG_RGB_MODE   0x11 /* 0:Bind (firmware), 1:Custom (host RGB) */
#define KBD_REG_KEY_EVENT  0x20 /* 1 byte: bit7=pressed, bit6..4=row(0..4), bit3..0=col(0..13), 0xFF=empty */
#define KBD_REG_RGB1_B     0x60 /* Left LED  (modifier latch/lock indicator) */
#define KBD_REG_RGB1_G     0x61
#define KBD_REG_RGB1_R     0x62
#define KBD_REG_RGB2_B     0x64 /* Right LED (sync/sleep/error status) */
#define KBD_REG_RGB2_G     0x65
#define KBD_REG_RGB2_R     0x66

#define KBD_ROWS 5
#define KBD_COLS 14

/* Key repeat & Aa double-tap timing */
#define KBD_REPEAT_DELAY_US   420000LL
#define KBD_REPEAT_PERIOD_US   55000LL
#define KBD_AA_DBL_GAP_US     350000LL

/* Use full brightness scale in Custom RGB mode so r/g/b control exact 8-bit WS2812E
 * PWM levels (0..20) for smooth low-glare indicators instead of coarse 0..5 quantization. */
#define KBD_LED_BRIGHTNESS_CUSTOM 100
#define KBD_LED_SLEEP_PEAK        8     /* Right LED: calm green breath peak while screen is off */
#define KBD_LED_SYNC_PEAK         10    /* Right LED: gentle blue breath peak during Nextcloud sync */
#define KBD_LED_ERR_LEVEL         12    /* Right LED: crisp red error flash level */
#define KBD_LED_SLEEP_PERIOD_MS   2400
#define KBD_LED_SYNC_PERIOD_MS    1400
#define KBD_LED_ERR_ON_MS         180
#define KBD_LED_ERR_PERIOD_MS     360
#define KBD_LED_ERR_FLASHES       3

typedef enum {
    LED_MODE_OFF = 0,
    LED_MODE_SLEEP_BREATH,
    LED_MODE_SYNC_BREATH,
    LED_MODE_ERR_FLASH,
} kbd_led_mode_t;

typedef struct {
    uint8_t base_mod;
    uint8_t base_hid;
    uint8_t sym_mod;
    uint8_t sym_hid;
    uint8_t has_sym;
} kbd_cell_t;

/* Exact 5x14 physical keymap matching M5Tab5-Keyboard-Internal-FW (user_keyboard_handle.c) */
static const kbd_cell_t s_keymap[KBD_ROWS][KBD_COLS] = {
    /* Row 0: esc 1 2 3 4 5 6 7 8 9 0 - + del */
    {
        { 0, 0x29, 0, 0x29, 0 },              /* esc */
        { 0, 0x1E, 0, 0x1E, 0 },              /* 1 */
        { 0, 0x1F, 0, 0x1F, 0 },              /* 2 */
        { 0, 0x20, 0, 0x20, 0 },              /* 3 */
        { 0, 0x21, 0, 0x21, 0 },              /* 4 */
        { 0, 0x22, 0, 0x22, 0 },              /* 5 */
        { 0, 0x23, 0, 0x23, 0 },              /* 6 */
        { 0, 0x24, 0, 0x24, 0 },              /* 7 */
        { 0, 0x25, 0, 0x25, 0 },              /* 8 */
        { 0, 0x26, 0, 0x26, 0 },              /* 9 */
        { 0, 0x27, 0, 0x27, 0 },              /* 0 */
        { 0, 0x2D, 0, 0x2D, 0 },              /* - */
        { HAL_MOD_LSHIFT, 0x2E, HAL_MOD_LSHIFT, 0x2E, 0 }, /* + */
        { 0, 0x4C, 0, 0x4C, 0 },              /* del */
    },
    /* Row 1: `~ !? @ # $ % ^ & *\/ (< )> [{ ]} \| */
    {
        { 0, 0x35, HAL_MOD_LSHIFT, 0x35, 1 },              /* ` / ~ */
        { HAL_MOD_LSHIFT, 0x1E, HAL_MOD_LSHIFT, 0x38, 1 }, /* ! / ? */
        { HAL_MOD_LSHIFT, 0x1F, HAL_MOD_LSHIFT, 0x1F, 0 }, /* @ */
        { HAL_MOD_LSHIFT, 0x20, HAL_MOD_LSHIFT, 0x20, 0 }, /* # */
        { HAL_MOD_LSHIFT, 0x21, HAL_MOD_LSHIFT, 0x21, 0 }, /* $ */
        { HAL_MOD_LSHIFT, 0x22, HAL_MOD_LSHIFT, 0x22, 0 }, /* % */
        { HAL_MOD_LSHIFT, 0x23, HAL_MOD_LSHIFT, 0x23, 0 }, /* ^ */
        { HAL_MOD_LSHIFT, 0x24, HAL_MOD_LSHIFT, 0x24, 0 }, /* & */
        { HAL_MOD_LSHIFT, 0x25, 0, 0x38, 1 },              /* * / / */
        { HAL_MOD_LSHIFT, 0x26, HAL_MOD_LSHIFT, 0x36, 1 }, /* ( / < */
        { HAL_MOD_LSHIFT, 0x27, HAL_MOD_LSHIFT, 0x37, 1 }, /* ) / > */
        { 0, 0x2F, HAL_MOD_LSHIFT, 0x2F, 1 },              /* [ / { */
        { 0, 0x30, HAL_MOD_LSHIFT, 0x30, 1 },              /* ] / } */
        { 0, 0x31, HAL_MOD_LSHIFT, 0x31, 1 },              /* \ / | */
    },
    /* Row 2: tab q w e r t y u i o p ;: '" backspace */
    {
        { 0, 0x2B, 0, 0x2B, 0 },              /* tab */
        { 0, 0x14, 0, 0x14, 0 },              /* q */
        { 0, 0x1A, 0, 0x1A, 0 },              /* w */
        { 0, 0x08, 0, 0x08, 0 },              /* e */
        { 0, 0x15, 0, 0x15, 0 },              /* r */
        { 0, 0x17, 0, 0x17, 0 },              /* t */
        { 0, 0x1C, 0, 0x1C, 0 },              /* y */
        { 0, 0x18, 0, 0x18, 0 },              /* u */
        { 0, 0x0C, 0, 0x0C, 0 },              /* i */
        { 0, 0x12, 0, 0x12, 0 },              /* o */
        { 0, 0x13, 0, 0x13, 0 },              /* p */
        { 0, 0x33, HAL_MOD_LSHIFT, 0x33, 1 }, /* ; / : */
        { 0, 0x34, HAL_MOD_LSHIFT, 0x34, 1 }, /* ' / " */
        { 0, 0x2A, 0, 0x2A, 0 },              /* backspace */
    },
    /* Row 3: sym Aa a s d f g h j k l up _= enter */
    {
        { 0, 0x00, 0, 0x00, 0 },              /* SYM (special) */
        { 0, 0x00, 0, 0x00, 0 },              /* Aa  (special) */
        { 0, 0x04, 0, 0x04, 0 },              /* a */
        { 0, 0x16, 0, 0x16, 0 },              /* s */
        { 0, 0x07, 0, 0x07, 0 },              /* d */
        { 0, 0x09, 0, 0x09, 0 },              /* f */
        { 0, 0x0A, 0, 0x0A, 0 },              /* g */
        { 0, 0x0B, 0, 0x0B, 0 },              /* h */
        { 0, 0x0D, 0, 0x0D, 0 },              /* j */
        { 0, 0x0E, 0, 0x0E, 0 },              /* k */
        { 0, 0x0F, 0, 0x0F, 0 },              /* l */
        { 0, 0x52, 0, 0x52, 0 },              /* up */
        { HAL_MOD_LSHIFT, 0x2D, 0, 0x2E, 1 }, /* _ / = */
        { 0, 0x28, 0, 0x28, 0 },              /* enter */
    },
    /* Row 4: ctrl alt z x c v b n m ., left down right space */
    {
        { 0, 0x00, 0, 0x00, 0 },              /* CTRL (special) */
        { 0, 0x00, 0, 0x00, 0 },              /* ALT  (special) */
        { 0, 0x1D, 0, 0x1D, 0 },              /* z */
        { 0, 0x1B, 0, 0x1B, 0 },              /* x */
        { 0, 0x06, 0, 0x06, 0 },              /* c */
        { 0, 0x19, 0, 0x19, 0 },              /* v */
        { 0, 0x05, 0, 0x05, 0 },              /* b */
        { 0, 0x11, 0, 0x11, 0 },              /* n */
        { 0, 0x10, 0, 0x10, 0 },              /* m */
        { 0, 0x37, 0, 0x36, 1 },              /* . / , */
        { 0, 0x50, 0, 0x50, 0 },              /* left */
        { 0, 0x51, 0, 0x51, 0 },              /* down */
        { 0, 0x4F, 0, 0x4F, 0 },              /* right */
        { 0, 0x2C, 0, 0x2C, 0 },              /* space */
    },
};

static i2c_master_bus_handle_t s_ext_bus = NULL;
static i2c_master_dev_handle_t s_kbd_dev = NULL;
static volatile bool     s_attached      = false;
static volatile uint32_t s_sync_err_seq  = 0;
static uint32_t          s_seen_err_seq  = 0;
static bool              s_err_pending   = false;
static kbd_led_mode_t    s_led_mode      = LED_MODE_OFF;
static int64_t           s_mode_start_us = 0;

/* Cached LED states for atomic 2-LED updates */
static uint8_t s_l_r = 0, s_l_g = 0, s_l_b = 0; /* Left LED  (LED0) */
static uint8_t s_r_r = 0, s_r_g = 0, s_r_b = 0; /* Right LED (LED1) */
static uint8_t s_led_bri    = 0xFF;
static bool    s_led_synced = false;

/* Host-side modifier hold & single mutually-exclusive sticky latch state:
 * Only ONE modifier can be latched at a time; tapping another modifier cleanly replaces it.
 * - Ctrl (Blue) / Alt (White) / Sym (Orange): hold for chord, tap once to latch, tap again to cancel
 * - Aa (Red): hold for Shift, tap once = latch (blink), double-tap = lock (solid),
 *             tap again while blinking (>350ms) or locked = off */
typedef enum {
    LATCH_NONE = 0,
    LATCH_CTRL,
    LATCH_ALT,
    LATCH_SYM,
    LATCH_AA_ONCE,
    LATCH_AA_LOCK,
} kbd_latch_t;

static kbd_latch_t s_latch          = LATCH_NONE;
static bool    s_ctrl_held          = false;
static bool    s_ctrl_used_chord    = false;
static bool    s_alt_held           = false;
static bool    s_alt_used_chord     = false;
static bool    s_sym_held           = false;
static bool    s_sym_used_chord     = false;
static bool    s_aa_held            = false;
static bool    s_aa_used_chord      = false;
static int64_t s_aa_press_us        = 0;
static int64_t s_aa_last_tap_us     = 0;

/* Track pressed keys per matrix cell for clean release & raw HID / auto-repeat */
static uint8_t s_cell_hid[KBD_ROWS][KBD_COLS];
static uint8_t s_raw_keys[6];
static uint8_t s_rep_mod         = 0;
static uint8_t s_rep_hid         = 0;
static int64_t s_rep_next_us     = 0;

static void reset_key_state(void)
{
    s_latch          = LATCH_NONE;
    s_ctrl_held      = s_ctrl_used_chord = false;
    s_alt_held       = s_alt_used_chord  = false;
    s_sym_held       = s_sym_used_chord  = false;
    s_aa_held        = s_aa_used_chord   = false;
    s_aa_press_us    = 0;
    s_aa_last_tap_us = 0;
    memset(s_cell_hid, 0, sizeof(s_cell_hid));
    memset(s_raw_keys, 0, sizeof(s_raw_keys));
    s_rep_mod     = 0;
    s_rep_hid     = 0;
    s_rep_next_us = 0;
}

static void stop_repeat(void)
{
    s_rep_hid     = 0;
    s_rep_next_us = 0;
}

static uint8_t current_phys_mod_mask(void)
{
    uint8_t m = 0;
    if (s_ctrl_held) m |= HAL_MOD_LCTRL;
    if (s_alt_held)  m |= HAL_MOD_LALT;
    if (s_aa_held)   m |= HAL_MOD_LSHIFT;
    return m;
}

static void raw_key_set(uint8_t hid, bool down)
{
    if (hid == 0) return;
    if (down) {
        for (int i = 0; i < 6; i++) {
            if (s_raw_keys[i] == hid) return;
        }
        for (int i = 0; i < 6; i++) {
            if (s_raw_keys[i] == 0) {
                s_raw_keys[i] = hid;
                return;
            }
        }
    } else {
        for (int i = 0; i < 6; i++) {
            if (s_raw_keys[i] == hid) s_raw_keys[i] = 0;
        }
    }
}

static void handle_matrix_event(uint8_t raw_ev)
{
    bool pressed = (raw_ev & 0x80) != 0;
    uint8_t row  = (raw_ev >> 4) & 0x07;
    uint8_t col  = raw_ev & 0x0F;
    if (row >= KBD_ROWS || col >= KBD_COLS) return;

    int64_t now = esp_timer_get_time();
    bool raw_active = hal_input_is_raw_kbd_active();

    /* Any key press (including Ctrl/Alt/Sym/Aa) wakes from sleep/dim and resets idle timer.
     * If waking from SLEEP, swallow this press (and its matching release won't latch). */
    if (pressed && hal_power_wake_if_asleep()) {
        return;
    }

    /* 1. Special modifier keys (strict single-latch: tapping another modifier replaces current latch) */
    if (row == 3 && col == 0) { /* SYM (Orange LED) */
        stop_repeat();
        if (pressed) {
            s_sym_held       = true;
            s_sym_used_chord = false;
        } else {
            bool was_held = s_sym_held;
            s_sym_held = false;
            if (was_held && !raw_active && !s_sym_used_chord) {
                s_latch          = (s_latch == LATCH_SYM) ? LATCH_NONE : LATCH_SYM;
                s_aa_last_tap_us = 0;
            }
        }
        return;
    }
    if (row == 3 && col == 1) { /* Aa (Red LED: tap=latch, double-tap=lock, slow tap while blinking/locked=off) */
        stop_repeat();
        if (pressed) {
            s_aa_held       = true;
            s_aa_used_chord = false;
            s_aa_press_us   = now;
        } else {
            bool was_held = s_aa_held;
            s_aa_held = false;
            if (was_held && !raw_active && !s_aa_used_chord) {
                if (s_latch == LATCH_AA_ONCE) {
                    if (s_aa_last_tap_us > 0 && (s_aa_press_us - s_aa_last_tap_us) <= KBD_AA_DBL_GAP_US) {
                        s_latch = LATCH_AA_LOCK; /* Double-tap -> Caps Lock */
                    } else {
                        s_latch = LATCH_NONE;    /* Slow tap while blinking -> cancel */
                    }
                    s_aa_last_tap_us = 0;
                } else if (s_latch == LATCH_AA_LOCK) {
                    s_latch          = LATCH_NONE;
                    s_aa_last_tap_us = 0;
                } else {
                    s_latch          = LATCH_AA_ONCE;
                    s_aa_last_tap_us = now;
                }
            }
        }
        if (raw_active) {
            hal_input_dispatch_raw_kbd(current_phys_mod_mask(), s_raw_keys, false);
        }
        return;
    }
    if (row == 4 && col == 0) { /* CTRL (Blue LED) */
        stop_repeat();
        if (pressed) {
            s_ctrl_held       = true;
            s_ctrl_used_chord = false;
        } else {
            bool was_held = s_ctrl_held;
            s_ctrl_held = false;
            if (was_held && !raw_active && !s_ctrl_used_chord) {
                s_latch          = (s_latch == LATCH_CTRL) ? LATCH_NONE : LATCH_CTRL;
                s_aa_last_tap_us = 0;
            }
        }
        if (raw_active) {
            hal_input_dispatch_raw_kbd(current_phys_mod_mask(), s_raw_keys, false);
        }
        return;
    }
    if (row == 4 && col == 1) { /* ALT (White LED) */
        stop_repeat();
        if (pressed) {
            s_alt_held       = true;
            s_alt_used_chord = false;
        } else {
            bool was_held = s_alt_held;
            s_alt_held = false;
            if (was_held && !raw_active && !s_alt_used_chord) {
                s_latch          = (s_latch == LATCH_ALT) ? LATCH_NONE : LATCH_ALT;
                s_aa_last_tap_us = 0;
            }
        }
        if (raw_active) {
            hal_input_dispatch_raw_kbd(current_phys_mod_mask(), s_raw_keys, false);
        }
        return;
    }

    /* 2. Key release */
    if (!pressed) {
        uint8_t old_hid = s_cell_hid[row][col];
        s_cell_hid[row][col] = 0;
        if (old_hid != 0) {
            raw_key_set(old_hid, false);
            if (old_hid == s_rep_hid) {
                stop_repeat();
            }
            if (raw_active) {
                hal_input_dispatch_raw_kbd(current_phys_mod_mask(), s_raw_keys, false);
            }
        }
        return;
    }

    /* 3. Key press: combine physical holds + single active sticky latch */
    bool eff_ctrl = s_ctrl_held || (!raw_active && s_latch == LATCH_CTRL);
    bool eff_alt  = s_alt_held  || (!raw_active && s_latch == LATCH_ALT);
    bool eff_sym  = s_sym_held  || (!raw_active && s_latch == LATCH_SYM);

    if (s_ctrl_held) s_ctrl_used_chord = true;
    if (s_alt_held)  s_alt_used_chord  = true;
    if (s_sym_held)  s_sym_used_chord  = true;

    const kbd_cell_t *cell = &s_keymap[row][col];
    uint8_t hid = cell->base_hid;
    uint8_t mod = (eff_ctrl ? HAL_MOD_LCTRL : 0) | (eff_alt ? HAL_MOD_LALT : 0);
    bool is_letter = (hid >= 0x04 && hid <= 0x1D);

    if (is_letter) {
        bool eff_aa = s_aa_held || (!raw_active &&
                      (s_latch == LATCH_AA_ONCE || s_latch == LATCH_AA_LOCK) &&
                      !eff_ctrl && !eff_alt);
        if (eff_aa) {
            mod |= HAL_MOD_LSHIFT;
            if (s_aa_held) s_aa_used_chord = true;
        }
    } else if (cell->has_sym && eff_sym) {
        hid  = cell->sym_hid;
        mod |= cell->sym_mod;
    } else {
        mod |= cell->base_mod;
        bool eff_shift = s_aa_held || (!raw_active && s_latch == LATCH_AA_ONCE);
        if (eff_shift) {
            mod |= HAL_MOD_LSHIFT;
            if (s_aa_held) s_aa_used_chord = true;
        }
    }

    /* Consume one-shot latch after applying it to this key press (preserve AA_LOCK) */
    if (!raw_active && s_latch != LATCH_AA_LOCK) {
        s_latch          = LATCH_NONE;
        s_aa_last_tap_us = 0;
    }

    if (hid == 0) return;

    s_cell_hid[row][col] = hid;
    raw_key_set(hid, true);

    bool is_local = (hid == 0x46) ||
                    (eff_alt && (hid == 0x1D || hid == 0x14 || hid == 0x13));
    if (!is_local && hal_input_dispatch_raw_kbd(mod, s_raw_keys, false)) {
        stop_repeat();
        return;
    }

    hal_input_push_hid_key(mod, hid);
    s_rep_mod     = mod;
    s_rep_hid     = hid;
    s_rep_next_us = now + KBD_REPEAT_DELAY_US;
}

static esp_err_t kbd_write_u8(uint8_t reg, uint8_t val)
{
    uint8_t buf[2] = { reg, val };
    return i2c_master_transmit(s_kbd_dev, buf, 2, 50);
}

static esp_err_t kbd_read(uint8_t reg, uint8_t *out, size_t len)
{
    return i2c_master_transmit_receive(s_kbd_dev, &reg, 1, out, len, 50);
}

static esp_err_t kbd_write_regs(uint8_t start_reg, const uint8_t *vals, size_t len)
{
    uint8_t buf[10];
    if (len == 0 || len + 1 > sizeof(buf)) return ESP_ERR_INVALID_ARG;
    buf[0] = start_reg;
    memcpy(&buf[1], vals, len);
    return i2c_master_transmit(s_kbd_dev, buf, len + 1, 50);
}

static uint8_t breath_level(int64_t elapsed_ms, int period_ms, uint8_t peak, bool deep_rest)
{
    if (elapsed_ms <= 0 || elapsed_ms >= period_ms) return 0;
    float phase = (float)elapsed_ms / (float)period_ms;
    float u = 0.5f * (1.0f - cosf(2.0f * 3.14159265f * phase));
    float shaped = deep_rest ? (u * u) : (u * sqrtf(u));
    int val = (int)lroundf(shaped * (float)peak);
    if (val < 0) val = 0;
    if (val > peak) val = peak;
    return (uint8_t)val;
}

static void update_kbd_led(void)
{
    int64_t now_us = esp_timer_get_time();
    bool nc_syncing = g3k_nextcloud_is_busy() || g3k_caldav_is_syncing();
    bool pwr_sleep  = (hal_power_get_state() == HAL_PWR_SLEEP);

    uint32_t err_seq = s_sync_err_seq;
    if (err_seq != s_seen_err_seq) {
        s_seen_err_seq = err_seq;
        s_err_pending  = true;
    }

    /* ---- Right LED (LED1): sync / error / sleep status ---- */
    uint8_t rr = 0, rg = 0, rb = 0;

    if (s_led_mode == LED_MODE_SYNC_BREATH) {
        int64_t elapsed_ms = (now_us - s_mode_start_us) / 1000LL;
        if (elapsed_ms < 0) elapsed_ms = 0;

        if (elapsed_ms < KBD_LED_SYNC_PERIOD_MS) {
            rb = breath_level(elapsed_ms, KBD_LED_SYNC_PERIOD_MS, KBD_LED_SYNC_PEAK, false);
        } else if (nc_syncing) {
            s_mode_start_us = now_us;
        } else if (s_err_pending) {
            s_err_pending   = false;
            s_led_mode      = LED_MODE_ERR_FLASH;
            s_mode_start_us = now_us;
            rr = KBD_LED_ERR_LEVEL;
        } else if (pwr_sleep) {
            s_led_mode      = LED_MODE_SLEEP_BREATH;
            s_mode_start_us = now_us;
        } else {
            s_led_mode      = LED_MODE_OFF;
            s_mode_start_us = now_us;
        }
    } else if (s_led_mode == LED_MODE_ERR_FLASH) {
        int64_t elapsed_ms = (now_us - s_mode_start_us) / 1000LL;
        if (elapsed_ms < 0) elapsed_ms = 0;
        int total_ms = KBD_LED_ERR_PERIOD_MS * KBD_LED_ERR_FLASHES;

        if (elapsed_ms < total_ms) {
            int phase_ms = (int)(elapsed_ms % KBD_LED_ERR_PERIOD_MS);
            if (phase_ms < KBD_LED_ERR_ON_MS) {
                rr = KBD_LED_ERR_LEVEL;
            }
        } else if (s_err_pending) {
            s_err_pending   = false;
            s_mode_start_us = now_us;
            rr = KBD_LED_ERR_LEVEL;
        } else if (nc_syncing) {
            s_led_mode      = LED_MODE_SYNC_BREATH;
            s_mode_start_us = now_us;
        } else if (pwr_sleep) {
            s_led_mode      = LED_MODE_SLEEP_BREATH;
            s_mode_start_us = now_us;
        } else {
            s_led_mode      = LED_MODE_OFF;
            s_mode_start_us = now_us;
        }
    } else if (s_led_mode == LED_MODE_SLEEP_BREATH) {
        if (nc_syncing) {
            s_led_mode      = LED_MODE_SYNC_BREATH;
            s_mode_start_us = now_us;
        } else if (s_err_pending) {
            s_err_pending   = false;
            s_led_mode      = LED_MODE_ERR_FLASH;
            s_mode_start_us = now_us;
            rr = KBD_LED_ERR_LEVEL;
        } else if (!pwr_sleep) {
            s_led_mode      = LED_MODE_OFF;
            s_mode_start_us = now_us;
        } else {
            int64_t elapsed_ms = (now_us - s_mode_start_us) / 1000LL;
            if (elapsed_ms < 0) elapsed_ms = 0;
            rg = breath_level(elapsed_ms % KBD_LED_SLEEP_PERIOD_MS,
                              KBD_LED_SLEEP_PERIOD_MS, KBD_LED_SLEEP_PEAK, true);
        }
    } else {
        if (nc_syncing) {
            s_led_mode      = LED_MODE_SYNC_BREATH;
            s_mode_start_us = now_us;
        } else if (s_err_pending) {
            s_err_pending   = false;
            s_led_mode      = LED_MODE_ERR_FLASH;
            s_mode_start_us = now_us;
            rr = KBD_LED_ERR_LEVEL;
        } else if (pwr_sleep) {
            s_led_mode      = LED_MODE_SLEEP_BREATH;
            s_mode_start_us = now_us;
        }
    }

    /* ---- Left LED (LED0): solid low-glare single modifier indicator (off while asleep) ---- */
    uint8_t lr = 0, lg = 0, lb = 0;
    if (!pwr_sleep) {
        if (s_ctrl_held || s_latch == LATCH_CTRL) {
            lr = 0; lg = 1; lb = 5;   /* Solid Dim Blue  (Ctrl) */
        } else if (s_alt_held || s_latch == LATCH_ALT) {
            lr = 3; lg = 3; lb = 3;   /* Solid Dim White (Alt) */
        } else if (s_sym_held || s_latch == LATCH_SYM) {
            lr = 5; lg = 2; lb = 0;   /* Solid Dim Orange (Sym) */
        } else if (s_latch == LATCH_AA_LOCK) {
            lr = 0; lg = 5; lb = 0;   /* Solid Dim Green (Aa Caps Lock) */
        } else if (s_aa_held || s_latch == LATCH_AA_ONCE) {
            lr = 5; lg = 0; lb = 0;   /* Solid Dim Red   (Aa one-shot latch / Shift held) */
        }
    }

    uint8_t bri = (lr | lg | lb | rr | rg | rb) ? KBD_LED_BRIGHTNESS_CUSTOM : 0;
    bool changed = !s_led_synced ||
                   lr != s_l_r || lg != s_l_g || lb != s_l_b ||
                   rr != s_r_r || rg != s_r_g || rb != s_r_b ||
                   bri != s_led_bri;
    if (changed) {
        bool need_bri = (!s_led_synced || s_led_bri != bri);
        /* Write both LED0 (0x60..0x62) and LED1 (0x64..0x66) atomically in one burst */
        const uint8_t rgb_regs[7] = { lb, lg, lr, 0x00, rb, rg, rr };
        esp_err_t err = kbd_write_regs(KBD_REG_RGB1_B, rgb_regs, sizeof(rgb_regs));
        if (err == ESP_OK && need_bri) {
            vTaskDelay(pdMS_TO_TICKS(5));
            err = kbd_write_u8(KBD_REG_BRIGHTNESS, bri);
        }
        if (err == ESP_OK) {
            s_l_r = lr; s_l_g = lg; s_l_b = lb;
            s_r_r = rr; s_r_g = rg; s_r_b = rb;
            s_led_bri    = bri;
            s_led_synced = true;
        }
    }
}

static void set_attached(bool attached)
{
    if (s_attached == attached) return;
    s_attached = attached;
    if (!attached) {
        reset_key_state();
    }
    g3k_state_lock();
    g3k_state_get()->periph.tab5_kbd_attached = attached;
    g3k_state_update_periph_mask(&g3k_state_get()->periph);
    g3k_state_unlock();
    ESP_LOGI(TAG, "Tab5 Keyboard %s", attached ? "attached" : "detached");
}

static bool configure_keyboard(void)
{
    if (i2c_master_probe(s_ext_bus, G3K_TAB5_KBD_ADDR, 30) != ESP_OK) {
        return false;
    }
    if (!s_kbd_dev) {
        i2c_device_config_t dcfg = {
            .dev_addr_length = I2C_ADDR_BIT_LEN_7,
            .device_address  = G3K_TAB5_KBD_ADDR,
            .scl_speed_hz    = 100000, /* 100 kHz: rock-solid with keyboard MCU I2C slave on cold boot */
        };
        if (i2c_master_bus_add_device(s_ext_bus, &dcfg, &s_kbd_dev) != ESP_OK) {
            return false;
        }
    }
    /* Allow keyboard MCU to finish cold-boot power-up before writing control registers */
    vTaskDelay(pdMS_TO_TICKS(150));

    /* 1. Kill brightness FIRST and wait 5ms for STM32 rgb_update() + WS2812 DMA to
     * finish so back-to-back writes cannot race with rgb_update(). */
    if (kbd_write_u8(KBD_REG_BRIGHTNESS, 0) != ESP_OK) return false;
    vTaskDelay(pdMS_TO_TICKS(5));

    /* 2. Atomically set KEYBOARD_MODE=KEY(0) and RGB_MODE=USER(1) in one I2C burst */
    const uint8_t modes[2] = { 0x00, 0x01 };
    if (kbd_write_regs(KBD_REG_MODE, modes, sizeof(modes)) != ESP_OK) return false;
    vTaskDelay(pdMS_TO_TICKS(5));

    /* 3. Zero both LEDs (0x60..0x66) atomically in one burst, then enable key-event INT */
    const uint8_t zero_rgb[7] = { 0 };
    if (kbd_write_regs(KBD_REG_RGB1_B, zero_rgb, sizeof(zero_rgb)) != ESP_OK) return false;
    if (kbd_write_u8(KBD_REG_INT_CFG, 0x01) != ESP_OK) return false;

    /* 4. Read-back verify MODE=0, RGB_MODE=1, and BRIGHTNESS=0 */
    uint8_t mode_rb[2] = { 0xFF, 0xFF };
    uint8_t bri_rb = 0xFF;
    if (kbd_read(KBD_REG_MODE, mode_rb, sizeof(mode_rb)) != ESP_OK ||
        mode_rb[0] != 0x00 || mode_rb[1] != 0x01) {
        ESP_LOGW(TAG, "Keyboard mode verify failed (mode=0x%02X rgb=0x%02X); retrying",
                 mode_rb[0], mode_rb[1]);
        return false;
    }
    if (kbd_read(KBD_REG_BRIGHTNESS, &bri_rb, 1) != ESP_OK || bri_rb != 0x00) {
        ESP_LOGW(TAG, "Keyboard brightness verify failed (got %u); retrying", bri_rb);
        return false;
    }

    reset_key_state();
    s_l_r = s_l_g = s_l_b = 0;
    s_r_r = s_r_g = s_r_b = 0;
    s_led_bri       = 0;
    s_led_synced    = true;
    s_led_mode      = LED_MODE_OFF;
    s_mode_start_us = 0;
    kbd_write_u8(KBD_REG_EVENT_NUM, 0x00);
    kbd_write_u8(KBD_REG_INT_STA, 0x00);
    return true;
}

static void tab5_kbd_task(void *arg)
{
    (void)arg;
    int probe_div = 0;
    int verify_div = 0;

    while (1) {
        if (!s_attached) {
            if (configure_keyboard()) {
                set_attached(true);
                probe_div  = 0;
                verify_div = 0;
            } else {
                vTaskDelay(pdMS_TO_TICKS(500));
                continue;
            }
        }

        /* Auto-repeat held key in UI mode */
        if (s_rep_hid != 0 && s_rep_next_us > 0 && !hal_input_is_raw_kbd_active()) {
            int64_t now = esp_timer_get_time();
            if (now >= s_rep_next_us) {
                s_rep_next_us = now + KBD_REPEAT_PERIOD_US;
                hal_input_push_hid_repeat(s_rep_mod, s_rep_hid);
            }
        }

        /* Poll when INT is low (active-low) or periodically to detect detach / MCU self-reset */
        bool int_low = (gpio_get_level(G3K_EXT1_INT_GPIO) == 0);
        if (int_low || (++probe_div >= 25)) {
            probe_div = 0;
            uint8_t count = 0;
            if (kbd_read(KBD_REG_EVENT_NUM, &count, 1) != ESP_OK) {
                set_attached(false);
                vTaskDelay(pdMS_TO_TICKS(250));
                continue;
            }
            /* Every ~1.5s verify keyboard MCU did not reset back to default Bind/bright mode */
            if (!int_low && (++verify_div >= 5)) {
                verify_div = 0;
                uint8_t mode_rb[2] = { 0xFF, 0xFF };
                if (kbd_read(KBD_REG_MODE, mode_rb, sizeof(mode_rb)) != ESP_OK ||
                    mode_rb[0] != 0x00 || mode_rb[1] != 0x01) {
                    ESP_LOGW(TAG, "Keyboard config drifted (mode=0x%02X rgb=0x%02X); reconfiguring",
                             mode_rb[0], mode_rb[1]);
                    set_attached(false);
                    vTaskDelay(pdMS_TO_TICKS(100));
                    continue;
                }
            }
            if (count > 32) count = 32;
            while (count > 0) {
                uint8_t ev = 0xFF;
                if (kbd_read(KBD_REG_KEY_EVENT, &ev, 1) != ESP_OK) {
                    set_attached(false);
                    break;
                }
                if (ev == 0xFF) break;
                handle_matrix_event(ev);
                count--;
            }
            if (int_low) {
                kbd_write_u8(KBD_REG_INT_STA, 0x00);
            }
        }

        /* Update Left (modifier) + Right (status) LEDs immediately after key events */
        update_kbd_led();

        vTaskDelay(pdMS_TO_TICKS(12));
    }
}

esp_err_t hal_tab5_kbd_init(void)
{
    /* Configure Ext.Port1 INT pin (GPIO50, active-low input with pull-up) */
    gpio_config_t io_cfg = {
        .pin_bit_mask = (1ULL << G3K_EXT1_INT_GPIO),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&io_cfg);

    /* Use the I2C port not claimed by BSP internal bus */
    i2c_port_num_t ext_port = (BSP_I2C_NUM == I2C_NUM_0) ? I2C_NUM_1 : I2C_NUM_0;
    i2c_master_bus_config_t bus_cfg = {
        .i2c_port = ext_port,
        .sda_io_num = G3K_EXT1_I2C_SDA,
        .scl_io_num = G3K_EXT1_I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    esp_err_t err = i2c_new_master_bus(&bus_cfg, &s_ext_bus);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Failed to init Ext.Port1 I2C bus (%s)", esp_err_to_name(err));
        return err;
    }

    xTaskCreate(tab5_kbd_task, "tab5_kbd", 4096, NULL, 6, NULL);
    ESP_LOGI(TAG, "Tab5 Keyboard driver started in raw matrix mode (I2C%d SDA=%d SCL=%d INT=%d)",
             (int)ext_port, G3K_EXT1_I2C_SDA, G3K_EXT1_I2C_SCL, G3K_EXT1_INT_GPIO);
    return ESP_OK;
}

bool hal_tab5_kbd_is_attached(void)
{
    return s_attached;
}

void hal_tab5_kbd_notify_sync_error(void)
{
    s_sync_err_seq++;
}
