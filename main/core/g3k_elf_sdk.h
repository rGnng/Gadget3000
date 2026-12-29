#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define G3K_ELF_API_VERSION 1

/* ==================== EMBEDDED ELF HEADER METADATA (.g3k_meta) ==================== */
#define G3K_ELF_META_MAGIC   "G3KMETA1"
#define G3K_ELF_META_SECTION ".g3k_meta"

typedef struct __attribute__((packed)) {
    char     magic[8];    /* "G3KMETA1" (not NUL-terminated) */
    uint32_t struct_size; /* sizeof(g3k_elf_meta_t) */
    uint32_t api_version; /* G3K_ELF_API_VERSION */
    char     app_id[32];  /* Stable lowercase ID, e.g. "mpdremote" */
    char     name[64];    /* Official display name, e.g. "MPD Remote" */
    char     version[24]; /* Semantic version, e.g. "1.0.0" */
} g3k_elf_meta_t;

#ifdef __cplusplus
#define G3K_ELF_META_LINKAGE extern "C"
#else
#define G3K_ELF_META_LINKAGE extern
#endif

/* Place official app metadata directly inside the ELF binary (.g3k_meta section).
 * Link with -Wl,-u,g3k_elf_meta so --gc-sections retains it. */
#define G3K_ELF_DEFINE_META(id_str, name_str, ver_str)                                  \
    G3K_ELF_META_LINKAGE const g3k_elf_meta_t g3k_elf_meta;                             \
    __attribute__((section(G3K_ELF_META_SECTION), used, visibility("default"), aligned(4))) \
    const g3k_elf_meta_t g3k_elf_meta = {                                               \
        { 'G', '3', 'K', 'M', 'E', 'T', 'A', '1' },                                     \
        (uint32_t)sizeof(g3k_elf_meta_t),                                               \
        G3K_ELF_API_VERSION,                                                            \
        id_str,                                                                         \
        name_str,                                                                       \
        ver_str,                                                                        \
    }

/* ==================== UNIFIED APP CONFIG INTERFACE (HTTP :80 BOOTSTRAP) ==================== */
typedef enum {
    G3K_CFG_BOOL = 0,    /* Switch toggle ("true" / "false") */
    G3K_CFG_INT,         /* Slider / numeric input (min_val..max_val, step) */
    G3K_CFG_SELECT,      /* Dropdown selector (pipe-separated options, value = 0-based index) */
    G3K_CFG_STRING,      /* Single-line text input */
    G3K_CFG_ACTION,      /* Action trigger button (calls on_action) */
} g3k_cfg_type_t;

typedef struct {
    const char    *key;          /* Stable JSON key, e.g. "demo_delay" */
    const char    *label;        /* Human-readable label */
    const char    *group;        /* Bootstrap card section header */
    const char    *description;  /* Optional helper text (may be NULL) */
    g3k_cfg_type_t type;
    int32_t        min_val;      /* For G3K_CFG_INT */
    int32_t        max_val;      /* For G3K_CFG_INT */
    int32_t        step;         /* For G3K_CFG_INT (0 -> 1) */
    const char    *options;      /* For G3K_CFG_SELECT: "Opt A|Opt B|Opt C" */
    const char    *unit;         /* Optional unit suffix, e.g. "%", "s" */
} g3k_cfg_item_t;

typedef struct {
    const char           *app_id;       /* e.g. "tab5tris" */
    const char           *app_name;     /* e.g. "Tab5tris (Apotris)" */
    const char           *app_version;  /* e.g. "4.2.0" */
    const g3k_cfg_item_t *items;
    size_t                item_count;
    bool (*get_value)(const char *key, char *buf, size_t buf_sz, void *ctx);
    bool (*set_value)(const char *key, const char *val, void *ctx);
    bool (*on_action)(const char *key, char *msg_buf, size_t msg_sz, void *ctx);
    void *ctx;
} g3k_cfg_provider_t;

/* ==================== INPUT / AUDIO / STATUS TYPES ==================== */
typedef struct {
    bool    connected;
    uint8_t mod;             /* USB HID modifier bitmask */
    uint8_t keys[6];         /* Currently held HID keycodes (6KRO) */
    uint8_t pressed_cnt;     /* Newly pressed keys since last input_get_kbd() call */
    uint8_t pressed[8];      /* Latch of fast taps between frames */
} g3k_elf_kbd_t;

/* Standard gamepad bitmasks */
#define G3K_PAD_UP      (1u << 0)
#define G3K_PAD_DOWN    (1u << 1)
#define G3K_PAD_LEFT    (1u << 2)
#define G3K_PAD_RIGHT   (1u << 3)
#define G3K_PAD_A       (1u << 4)
#define G3K_PAD_B       (1u << 5)
#define G3K_PAD_X       (1u << 6)
#define G3K_PAD_Y       (1u << 7)
#define G3K_PAD_L       (1u << 8)
#define G3K_PAD_R       (1u << 9)
#define G3K_PAD_START   (1u << 10)
#define G3K_PAD_SELECT  (1u << 11)
#define G3K_PAD_L2      (1u << 12)
#define G3K_PAD_R2      (1u << 13)
#define G3K_PAD_MENU    (1u << 14) /* Circle Star / Capture / Home / Guide */

typedef struct {
    bool     connected;
    uint16_t vid;
    uint16_t pid;
    uint32_t buttons;        /* G3K_PAD_* bitmask */
    int8_t   lx;             /* -128..127 */
    int8_t   ly;             /* -128..127 */
    int      report_rate_hz; /* Measured HID report rate, or -1 */
} g3k_elf_gamepad_t;

typedef struct {
    bool present;
    bool charging;
    int  percent;            /* 0..100 */
    int  voltage_mv;
} g3k_elf_battery_t;

/* Audio PCM render callback: fill `frames` interleaved stereo int16 samples at `sample_rate` (48000 Hz) */
typedef void (*g3k_elf_pcm_cb_t)(int16_t *stereo_out, size_t frames, uint32_t sample_rate, void *ctx);

/* ==================== HOST API TABLE PASSED TO ELF APPS ==================== */
typedef struct {
    uint32_t version;        /* G3K_ELF_API_VERSION */
    uint32_t struct_size;    /* sizeof(g3k_elf_api_t) */

    /* Display: direct MIPI-DSI RGB565 portrait (720x1280) DPI framebuffer */
    uint16_t *(*get_dpi_fb)(size_t *out_bytes);
    int       (*screen_w)(void);       /* Landscape logical width: 1280 */
    int       (*screen_h)(void);       /* Landscape logical height: 720 */
    void      (*pause_lvgl)(bool pause);
    void      (*cache_sync)(void *addr, size_t size);
    void      (*set_brightness)(int pct);
    int       (*get_brightness)(void);

    /* Timing & lifecycle */
    int64_t   (*time_us)(void);
    void      (*sleep_ms)(uint32_t ms);
    bool      (*should_exit)(void);
    void      (*request_exit)(void);
    void      (*note_activity)(void);

    /* Audio: stereo 48kHz PCM stream mixed cleanly through Tab5 ES8388 */
    void      (*audio_set_pcm_cb)(g3k_elf_pcm_cb_t cb, void *ctx);
    void      (*audio_set_volume)(int pct);
    int       (*audio_get_volume)(void);

    /* Input */
    void      (*input_get_kbd)(g3k_elf_kbd_t *out);
    void      (*input_get_gamepad)(g3k_elf_gamepad_t *out);
    bool      (*input_get_touch)(int *x, int *y);

    /* Hardware status & paths */
    void        (*get_battery)(g3k_elf_battery_t *out);
    const char *(*get_apps_dir)(void);

    /* Memory */
    void     *(*alloc_psram)(size_t bytes);
    void     *(*alloc_dma)(size_t bytes, size_t align);
    void      (*free_mem)(void *ptr);

    /* Unified HTTP :80 config registration */
    void      (*cfg_register)(const g3k_cfg_provider_t *provider);
    void      (*cfg_unregister)(void);

    /* Logging */
    void      (*log_info)(const char *tag, const char *fmt, ...);

    /* Cooperative system-menu pause (app-aware freeze on Star / Alt+Z):
     * - is_paused() returns true while Gadget3000 wants to show its system menu.
     * - wait_until_resumed() acknowledges safe suspension at a frame boundary and
     *   blocks until resumed (returns true -> repaint full framebuffer) or exited
     *   (returns false -> app should unwind and return cleanly). */
    bool      (*is_paused)(void);
    bool      (*wait_until_resumed)(void);

    /* LVGL-hosted ELF mode (for apps that render via Gadget3000's LVGL 9.6.1):
     * - lvgl_enter() creates a clean 1280x720 lv_obj_t* screen and loads it,
     *   keeping LVGL running & touch active while host shell UI stays hidden.
     * - lvgl_leave() restores Gadget3000's host screen and deletes the ELF screen.
     * - lvgl_lock/unlock() wrap bsp_display_lock/unlock(). */
    void       *(*lvgl_enter)(void);
    void        (*lvgl_leave)(void);
    bool        (*lvgl_lock)(uint32_t timeout_ms);
    void        (*lvgl_unlock)(void);
    void       *(*lvgl_get_touch_indev)(void);

    /* Host utilities for LVGL & network ELF apps */
    void        (*play_feedback)(int type);  /* 0=click, 1=activate, 2=back */
    bool        (*sd_is_mounted)(void);
    void        (*get_wifi_status)(char *status, size_t status_sz, char *ip, size_t ip_sz);
    bool        (*get_touch_enabled)(void);
} g3k_elf_api_t;

/* Host symbol exported via esp_elf_register_symbol() */
const g3k_elf_api_t *g3k_elf_get_api(void);

#ifdef __cplusplus
}
#endif
