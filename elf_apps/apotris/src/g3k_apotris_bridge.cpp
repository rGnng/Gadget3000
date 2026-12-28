// SPDX-License-Identifier: AGPL-3.0-only
// Gadget3000 ELF App Bridge for Apotris 4.2.0 + Tilengine

#include "core/g3k_elf_sdk.h"
#include "platform.hpp"
#include "def.h"
#include "effects.hpp"
#include "font1tiles_bin.h"
#include "game_settings.hpp"
#include "hd_assets.hpp"
#include "save.h"
#include "scene.hpp"
#include "setting_levels.hpp"
#include "tab5_dot_font_bin.h"
#include "tab5_settings.hpp"
#include "text.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

extern "C" {
#include "Tilengine.h"
}

namespace {

constexpr int kScreenW = 1280;
constexpr int kScreenH = 720;
constexpr int kSceneW  = tab5hd::width;   // 320 (Fast mode: TAB5_TILE_SCALE=1)
constexpr int kSceneH  = tab5hd::height;  // 180
constexpr int kScale   = kScreenW / kSceneW; // 4

static_assert(kSceneW * kScale == kScreenW);
static_assert(kSceneH * kScale == kScreenH);

constexpr const char *kAppDir      = "/sdcard/Gadget3000/apps/apotris";
constexpr const char *kPcmPath     = "/sdcard/Gadget3000/apps/apotris/effects.pcm";
constexpr const char *kSavePath    = "/sdcard/Gadget3000/apps/apotris/Apotris.sav";
constexpr const char *kTmpSavePath = "/sdcard/Gadget3000/apps/apotris/Apotris.tmp";
constexpr const char *kBakSavePath = "/sdcard/Gadget3000/apps/apotris/Apotris.bak";
constexpr const char *kCfgPath     = "/sdcard/Gadget3000/apps/apotris/settings.bin";
constexpr const char *kGameCfgPath = "/sdcard/Gadget3000/apps/apotris/game_settings.bin";

const g3k_elf_api_t *g_api = nullptr;
uint16_t            *g_dpi_fb = nullptr;
size_t               g_dpi_fb_sz = 0;

/* Tilengine scanline staging & column-major double cache for fast dirty expansion */
alignas(16) uint32_t g_line_buf[kSceneW];
uint16_t *g_cur_cols  = nullptr; // [kSceneW][kSceneH]
uint16_t *g_prev_cols = nullptr; // [kSceneW][kSceneH]

/* Runtime state */
std::atomic<bool> g_running{true};
bool              g_rendering = true;
std::atomic<bool> g_force_full{true};
std::atomic<bool> g_pending_font_reload{false};
std::atomic<bool> g_pending_defaults{false};
bool              g_auto_pause_game = false;
int               g_fps_prev_col0   = kSceneW;

uint32_t g_down = 0;
uint32_t g_hit  = 0;
uint32_t g_rel  = 0;

int64_t  g_start_us     = 0;
int64_t  g_frame_num    = 0;
int64_t  g_fps_win_us   = 0;
int      g_fps_win_cnt  = 0;
int      g_fps_tenths   = 0;
int      g_gamepad_rate = -1;

/* Settings (persisted to SD card) */
struct PersistedCfg {
    uint32_t magic;
    uint32_t version;
    int      demoDelaySeconds;
    int      demoSoundLevel;
    bool     rotateDisplay;
    bool     showFps;
    bool     skipHighScoreName;
    bool     dotFont;
    int      brightness;
    int      volume;
};
constexpr uint32_t kCfgMagic   = 0x54354346u; // "T5CF"
constexpr uint32_t kCfgVersion = 1;

tab5tris::Tab5Settings g_dev_settings;
bool                   g_dot_font = true;
int                    g_brightness = 80;
std::atomic<int>       g_volume{40};
bool                   g_last_rot = false;

/* ==================== AUDIO MIXER (48kHz STEREO VIA HOST CALLBACK) ==================== */
struct Voice {
    const int16_t *samples  = nullptr;
    uint32_t       count    = 0;
    uint64_t       pos      = 0; // 16.16 fixed point
    uint32_t       step     = 0;
    int            volume   = 0; // 0..1000
    bool           active   = false;
};

struct SfxReq {
    uint32_t offset;
    uint32_t samples;
    int      volume;
    float    speed;
};

int16_t *g_pcm_data    = nullptr;
uint32_t g_pcm_samples = 0;

constexpr size_t kReqRingMask = 15;
SfxReq                g_req_ring[16];
std::atomic<uint32_t> g_req_head{0};
std::atomic<uint32_t> g_req_tail{0};
std::array<Voice, 4>  g_voices{};

void audio_pcm_cb(int16_t *stereo_out, size_t frames, uint32_t sample_rate, void *ctx)
{
    (void)ctx;
    if (!g_pcm_data || g_pcm_samples == 0) return;

    /* Drain lock-free SFX queue */
    uint32_t tail = g_req_tail.load(std::memory_order_relaxed);
    const uint32_t head = g_req_head.load(std::memory_order_acquire);
    while (tail != head) {
        const SfxReq &r = g_req_ring[tail & kReqRingMask];
        tail++;
        if (r.offset + r.samples <= g_pcm_samples && r.samples > 0) {
            Voice *slot = &g_voices[0];
            for (auto &v : g_voices) {
                if (!v.active) { slot = &v; break; }
            }
            const double ratio = ((double)effectSampleRate / (double)sample_rate) * (double)r.speed;
            uint32_t step = (uint32_t)(ratio * 65536.0);
            if (step == 0) step = 1;
            slot->samples = g_pcm_data + r.offset;
            slot->count   = r.samples;
            slot->pos     = 0;
            slot->step    = step;
            slot->volume  = r.volume;
            slot->active  = true;
        }
    }
    g_req_tail.store(tail, std::memory_order_release);

    const int master = g_volume.load(std::memory_order_relaxed);
    if (master <= 0) {
        for (auto &v : g_voices) v.active = false;
        return;
    }

    constexpr uint32_t fade_len = effectSampleRate / 1000; // ~1 ms edge fade
    for (size_t i = 0; i < frames; ++i) {
        int32_t acc = 0;
        for (auto &v : g_voices) {
            if (!v.active) continue;
            const uint32_t idx = (uint32_t)(v.pos >> 16);
            if (idx >= v.count) {
                v.active = false;
                continue;
            }
            v.pos += v.step;
            uint32_t fade = fade_len;
            if (idx < fade) fade = idx;
            const uint32_t rem = v.count - 1 - idx;
            if (rem < fade) fade = rem;
            int32_t s = ((int32_t)v.samples[idx] * v.volume * (int32_t)fade) / (1000 * (int32_t)fade_len);
            acc += s;
        }
        acc = (acc * master) / 100;
        if (acc > 32767)  acc = 32767;
        if (acc < -32768) acc = -32768;
        stereo_out[i * 2]     = (int16_t)acc;
        stereo_out[i * 2 + 1] = (int16_t)acc;
    }
}

void push_sfx(uint32_t offset, uint32_t samples, int volume, float speed)
{
    if (!g_pcm_data || samples == 0 || volume <= 0) return;
    const uint32_t head = g_req_head.load(std::memory_order_relaxed);
    const uint32_t tail = g_req_tail.load(std::memory_order_acquire);
    if ((head - tail) >= 15) return;
    g_req_ring[head & kReqRingMask] = { offset, samples, volume, speed };
    g_req_head.store(head + 1, std::memory_order_release);
}

/* ==================== PERSISTENCE ==================== */
void load_device_cfg()
{
    g_dev_settings = tab5tris::Tab5Settings{};
    g_dev_settings.rotateDisplay = false; // Default matches Gadget3000 landscape orientation
    g_dot_font = true;
    g_brightness = g_api ? g_api->get_brightness() : 80;
    g_volume.store(g_api ? g_api->audio_get_volume() : 40, std::memory_order_relaxed);

    FILE *f = std::fopen(kCfgPath, "rb");
    if (!f) return;
    PersistedCfg rec{};
    const bool ok = std::fread(&rec, 1, sizeof(rec), f) == sizeof(rec);
    std::fclose(f);
    if (!ok || rec.magic != kCfgMagic || rec.version != kCfgVersion) return;

    g_dev_settings.demoDelaySeconds  = std::clamp(rec.demoDelaySeconds, 0, tab5tris::Tab5Settings::maxDelaySeconds);
    g_dev_settings.demoSoundLevel    = std::clamp(rec.demoSoundLevel, 0, tab5tris::maximumSettingLevel);
    g_dev_settings.rotateDisplay     = rec.rotateDisplay;
    g_dev_settings.showFps           = rec.showFps;
    g_dev_settings.skipHighScoreName = rec.skipHighScoreName;
    g_dot_font                       = rec.dotFont;
    g_brightness                     = std::clamp(rec.brightness, 10, 100);
    g_volume.store(std::clamp(rec.volume, 0, 100), std::memory_order_relaxed);
    if (g_api) {
        g_api->set_brightness(g_brightness);
        g_api->audio_set_volume(g_volume.load(std::memory_order_relaxed));
    }
}

bool save_device_cfg()
{
    mkdir(kAppDir, 0775);
    PersistedCfg rec{};
    rec.magic             = kCfgMagic;
    rec.version           = kCfgVersion;
    rec.demoDelaySeconds  = g_dev_settings.demoDelaySeconds;
    rec.demoSoundLevel    = g_dev_settings.demoSoundLevel;
    rec.rotateDisplay     = g_dev_settings.rotateDisplay;
    rec.showFps           = g_dev_settings.showFps;
    rec.skipHighScoreName = g_dev_settings.skipHighScoreName;
    rec.dotFont           = g_dot_font;
    rec.brightness        = g_brightness;
    rec.volume            = g_volume.load(std::memory_order_relaxed);

    FILE *f = std::fopen(kCfgPath, "wb");
    if (!f) return false;
    const bool ok = std::fwrite(&rec, 1, sizeof(rec), f) == sizeof(rec) && std::fflush(f) == 0;
    std::fclose(f);
    return ok;
}

/* ==================== UNIFIED HTTP :80 CONFIG PROVIDER ==================== */
constexpr g3k_cfg_item_t kCfgItems[] = {
    { "brightness",  "Brightness",         "Display",  "Screen brightness (PWM floored at 50% anti-flicker)",
      G3K_CFG_INT, 10, 100, 5, nullptr, "%" },
    { "dot_font",    "Font Style",         "Display",  "Apotris bitmap font preset",
      G3K_CFG_SELECT, 0, 1, 1, "Original|Dot Matrix", nullptr },
    { "rotate_180",  "Rotate 180 deg",     "Display",  "Flip landscape screen upside down",
      G3K_CFG_BOOL, 0, 1, 1, nullptr, nullptr },
    { "show_fps",    "FPS Overlay",        "Display",  "Show live frame rate in top-right corner",
      G3K_CFG_BOOL, 0, 1, 1, nullptr, nullptr },

    { "volume",      "Volume",             "Audio",    "Master sound effect volume",
      G3K_CFG_INT, 0, 100, 5, nullptr, "%" },
    { "demo_sound",  "Demo Sound Level",   "Audio",    "Attract-mode SFX volume (0 = muted)",
      G3K_CFG_INT, 0, 9, 1, nullptr, nullptr },

    { "demo_delay",  "Demo Mode Delay",    "Gameplay", "Idle seconds on menu before attract mode (0 = off)",
      G3K_CFG_INT, 0, 300, 5, nullptr, "s" },
    { "skip_name",   "Skip High Score Name","Gameplay","Save scores directly without name entry",
      G3K_CFG_BOOL, 0, 1, 1, nullptr, nullptr },

    { "reset_defaults", "Restore Apotris Defaults",  "Actions", nullptr,
      G3K_CFG_ACTION, 0, 0, 0, nullptr, nullptr },
    { "quit_app",       "Quit to Gadget3000",        "Actions", nullptr,
      G3K_CFG_ACTION, 0, 0, 0, nullptr, nullptr },
};

bool cfg_get_value(const char *key, char *buf, size_t sz, void *)
{
    if (!key || !buf || sz == 0) return false;
    if (std::strcmp(key, "brightness") == 0) { std::snprintf(buf, sz, "%d", g_brightness); return true; }
    if (std::strcmp(key, "dot_font") == 0)   { std::snprintf(buf, sz, "%d", g_dot_font ? 1 : 0); return true; }
    if (std::strcmp(key, "rotate_180") == 0) { std::snprintf(buf, sz, "%s", g_dev_settings.rotateDisplay ? "true" : "false"); return true; }
    if (std::strcmp(key, "show_fps") == 0)   { std::snprintf(buf, sz, "%s", g_dev_settings.showFps ? "true" : "false"); return true; }
    if (std::strcmp(key, "volume") == 0)     { std::snprintf(buf, sz, "%d", g_volume.load(std::memory_order_relaxed)); return true; }
    if (std::strcmp(key, "demo_sound") == 0) { std::snprintf(buf, sz, "%d", g_dev_settings.demoSoundLevel); return true; }
    if (std::strcmp(key, "demo_delay") == 0) { std::snprintf(buf, sz, "%d", g_dev_settings.demoDelaySeconds); return true; }
    if (std::strcmp(key, "skip_name") == 0)  { std::snprintf(buf, sz, "%s", g_dev_settings.skipHighScoreName ? "true" : "false"); return true; }
    return false;
}

bool parse_bool_val(const char *val)
{
    return val && (std::strcmp(val, "true") == 0 || std::strcmp(val, "1") == 0 || std::strcmp(val, "on") == 0);
}

bool cfg_set_value(const char *key, const char *val, void *)
{
    if (!key || !val) return false;
    if (std::strcmp(key, "brightness") == 0) {
        g_brightness = std::clamp(std::atoi(val), 10, 100);
        if (g_api) g_api->set_brightness(g_brightness);
        save_device_cfg();
        return true;
    }
    if (std::strcmp(key, "dot_font") == 0) {
        bool want = (std::atoi(val) != 0) || (std::strcmp(val, "Dot Matrix") == 0);
        if (want != g_dot_font) {
            g_dot_font = want;
            g_pending_font_reload.store(true, std::memory_order_release);
        }
        save_device_cfg();
        return true;
    }
    if (std::strcmp(key, "rotate_180") == 0) {
        g_dev_settings.rotateDisplay = parse_bool_val(val);
        g_force_full.store(true, std::memory_order_release);
        save_device_cfg();
        return true;
    }
    if (std::strcmp(key, "show_fps") == 0) {
        g_dev_settings.showFps = parse_bool_val(val);
        g_force_full.store(true, std::memory_order_release);
        save_device_cfg();
        return true;
    }
    if (std::strcmp(key, "volume") == 0) {
        int v = std::clamp(std::atoi(val), 0, 100);
        g_volume.store(v, std::memory_order_relaxed);
        if (g_api) g_api->audio_set_volume(v);
        save_device_cfg();
        return true;
    }
    if (std::strcmp(key, "demo_sound") == 0) {
        g_dev_settings.demoSoundLevel = std::clamp(std::atoi(val), 0, 9);
        save_device_cfg();
        return true;
    }
    if (std::strcmp(key, "demo_delay") == 0) {
        g_dev_settings.demoDelaySeconds = std::clamp(std::atoi(val), 0, tab5tris::Tab5Settings::maxDelaySeconds);
        save_device_cfg();
        return true;
    }
    if (std::strcmp(key, "skip_name") == 0) {
        g_dev_settings.skipHighScoreName = parse_bool_val(val);
        save_device_cfg();
        return true;
    }
    return false;
}

bool cfg_on_action(const char *key, char *msg, size_t sz, void *)
{
    if (!key) return false;
    if (std::strcmp(key, "reset_defaults") == 0) {
        g_dev_settings = tab5tris::Tab5Settings{};
        g_dev_settings.rotateDisplay = false;
        g_dot_font = true;
        g_pending_font_reload.store(true, std::memory_order_release);
        g_pending_defaults.store(true, std::memory_order_release);
        g_force_full.store(true, std::memory_order_release);
        save_device_cfg();
        if (msg && sz) std::snprintf(msg, sz, "Apotris defaults restored");
        return true;
    }
    if (std::strcmp(key, "quit_app") == 0) {
        g_running.store(false, std::memory_order_release);
        if (g_api) g_api->request_exit();
        if (msg && sz) std::snprintf(msg, sz, "Exiting Apotris...");
        return true;
    }
    return false;
}

constexpr g3k_cfg_provider_t kCfgProvider = {
    .app_id      = "apotris",
    .app_name    = "Apotris",
    .app_version = "4.2.0",
    .items       = kCfgItems,
    .item_count  = sizeof(kCfgItems) / sizeof(kCfgItems[0]),
    .get_value   = cfg_get_value,
    .set_value   = cfg_set_value,
    .on_action   = cfg_on_action,
    .ctx         = nullptr,
};

/* ==================== TINY HUD TEXT (FPS / BATTERY) ==================== */
void draw_pixel_landscape(int lx, int ly, uint16_t col, bool flip180)
{
    if (!g_dpi_fb || lx < 0 || lx >= kScreenW || ly < 0 || ly >= kScreenH) return;
    int px = flip180 ? (kScreenH - 1 - ly) : ly;
    int py = flip180 ? lx : (kScreenW - 1 - lx);
    g_dpi_fb[py * kScreenH + px] = col;
}

void draw_hud_str(int lx, int ly, const char *s, uint16_t col, bool flip180)
{
    const u8 *font = tab5FontTiles();
    if (!font || !s) return;
    constexpr int sc = 2;
    for (; *s; ++s) {
        unsigned char c = (unsigned char)*s;
        if (c > ' ' && c < 127) {
            const u8 *glyph = font + (c - '!') * 32;
            for (int r = 0; r < 8; ++r) {
                for (int col_i = 0; col_i < 8; ++col_i) {
                    int ink = (glyph[r * 4 + col_i / 2] >> (4 * (col_i & 1))) & 15;
                    if (ink) {
                        uint16_t px_col = (ink == 3) ? 0x18C4 : col;
                        for (int dy = 0; dy < sc; ++dy)
                            for (int dx = 0; dx < sc; ++dx)
                                draw_pixel_landscape(lx + col_i * sc + dx, ly + r * sc + dy, px_col, flip180);
                    }
                }
            }
        }
        lx += 8 * sc;
    }
}

void present_frame()
{
    if (!g_dpi_fb || !g_cur_cols || !g_prev_cols) return;
    const bool flip180 = g_dev_settings.rotateDisplay;
    bool full = g_force_full.exchange(false, std::memory_order_acq_rel);
    if (flip180 != g_last_rot) {
        g_last_rot = flip180;
        full = true;
    }

    int first_phys = kScreenW;
    int end_phys   = 0;
    alignas(16) uint16_t row_buf[kScreenH];

    /* Prepare FPS text first so we restore background columns underneath it (zero ghosting) */
    char ftxt[24] = {0};
    int  fps_lx   = kScreenW;
    int  fps_col0 = kSceneW;
    const bool draw_fps = g_dev_settings.showFps && g_fps_tenths > 0;
    if (draw_fps) {
        std::snprintf(ftxt, sizeof(ftxt), "%d.%d FPS", g_fps_tenths / 10, g_fps_tenths % 10);
        int len = (int)std::strlen(ftxt);
        fps_lx   = kScreenW - 16 - len * 16;
        fps_col0 = std::max(0, (fps_lx / kScale) - 1);
    }
    const int fps_redraw_col0 = std::min(fps_col0, g_fps_prev_col0);
    g_fps_prev_col0 = fps_col0;

    for (int x = 0; x < kSceneW; ++x) {
        const uint16_t *cur = g_cur_cols + x * kSceneH;
        uint16_t *prev      = g_prev_cols + x * kSceneH;
        const bool force_col = full || (x >= fps_redraw_col0);
        if (!force_col && std::memcmp(cur, prev, kSceneH * sizeof(uint16_t)) == 0) {
            continue;
        }
        std::memcpy(prev, cur, kSceneH * sizeof(uint16_t));

        /* Expand 180 vertical pixels -> 720 physical scanline pixels (4x) */
        uint32_t *r32 = reinterpret_cast<uint32_t *>(row_buf);
        if (!flip180) {
            for (int y = 0; y < kSceneH; ++y) {
                uint32_t p = cur[y];
                uint32_t pair = p | (p << 16);
                r32[y * 2]     = pair;
                r32[y * 2 + 1] = pair;
            }
        } else {
            for (int y = 0; y < kSceneH; ++y) {
                uint32_t p = cur[kSceneH - 1 - y];
                uint32_t pair = p | (p << 16);
                r32[y * 2]     = pair;
                r32[y * 2 + 1] = pair;
            }
        }

        const int phys_y0 = flip180 ? (x * kScale) : (kScreenW - (x + 1) * kScale);
        for (int k = 0; k < kScale; ++k) {
            std::memcpy(g_dpi_fb + (phys_y0 + k) * kScreenH, row_buf, sizeof(row_buf));
        }
        if (phys_y0 < first_phys) first_phys = phys_y0;
        if (phys_y0 + kScale > end_phys) end_phys = phys_y0 + kScale;
    }

    /* Lightweight FPS overlay (drawn cleanly over freshly restored background columns) */
    if (draw_fps) {
        draw_hud_str(fps_lx, 12, ftxt, 0xF79E, flip180);
    }

    if (first_phys < end_phys && g_api) {
        g_api->cache_sync(g_dpi_fb + first_phys * kScreenH,
                          (size_t)(end_phys - first_phys) * kScreenH * sizeof(uint16_t));
    }
}

uint32_t hid_code_to_apotris(uint8_t code)
{
    switch (code) {
    case 0x50: return KEY_LEFT;     // Left Arrow
    case 0x4F: return KEY_RIGHT;    // Right Arrow
    case 0x51: return KEY_DOWN;     // Down Arrow
    case 0x52: return KEY_UP;       // Up Arrow
    case 0x2C: return KEY_UP;       // Space -> Hard Drop
    case 0x1B: return KEY_A;        // X -> Rotate CW / Confirm
    case 0x1D: return KEY_B;        // Z -> Rotate CCW / Back
    case 0x06: return KEY_R;        // C -> Hold
    case 0x28: case 0x58: return KEY_CONFIRM; // Enter
    case 0x29: return KEY_START;    // Esc -> Pause
    case 0x15: return KEY_RESET;    // R -> Reset
    case 0x04: return KEY_180;      // A -> Rotate 180
    case 0x16: return KEY_L;        // S -> Zone
    case 0x2B: return KEY_SELECT;   // Tab -> Select
    default:   return 0;
    }
}

uint32_t gamepad_to_apotris(uint32_t b)
{
    uint32_t k = 0;
    if (b & G3K_PAD_LEFT)   k |= KEY_LEFT;
    if (b & G3K_PAD_RIGHT)  k |= KEY_RIGHT;
    if (b & G3K_PAD_DOWN)   k |= KEY_DOWN;
    if (b & G3K_PAD_UP)     k |= KEY_UP;
    if (b & G3K_PAD_A)      k |= KEY_A | KEY_CONFIRM;
    if (b & G3K_PAD_B)      k |= KEY_B;
    if (b & G3K_PAD_X)      k |= KEY_CONFIRM;
    if (b & G3K_PAD_Y)      k |= KEY_180;
    if (b & (G3K_PAD_L | G3K_PAD_L2)) k |= KEY_L;
    if (b & (G3K_PAD_R | G3K_PAD_R2)) k |= KEY_R;
    if (b & G3K_PAD_START)  k |= KEY_START;
    if (b & G3K_PAD_SELECT) k |= KEY_SELECT;
    return k;
}

} // namespace

/* ==================== APOTRIS / TAB5TRIS PLATFORM SYMBOLS ==================== */
float fps = 60.0f;
int batteryPercentage = -1;
bool charging = false;
int rowStart = 0;
int rowEnd = SCREEN_HEIGHT;
ShaderStatus shaderStatus = ShaderStatus::NO_GL;

std::map<int, std::string> keyToString{
    {KEY_LEFT, "Left"}, {KEY_RIGHT, "Right"}, {KEY_DOWN, "Down"}, {KEY_UP, "Up"},
    {KEY_A, "Confirm"}, {KEY_B, "Back"}, {KEY_L, "L"}, {KEY_R, "Hold"},
    {KEY_START, "Pause"}, {KEY_SELECT, "Select"}, {KEY_CONFIRM, "Enter"},
    {KEY_RESET, "R"}, {KEY_180, "180"}, {UNBOUND, "Unbound"},
};

extern "C" uint32_t *tab5VideoLine(int line)
{
    (void)line;
    return g_line_buf;
}

extern "C" void tab5VideoLineReady(int line)
{
    if (!g_cur_cols || line < 0 || line >= kSceneH) return;
    for (int x = 0; x < kSceneW; ++x) {
        g_cur_cols[x * kSceneH + line] = (uint16_t)g_line_buf[x];
    }
}

void key_poll()
{
    if (!g_api) return;
    if (g_api->should_exit()) {
        g_running.store(false, std::memory_order_release);
    }

    g3k_elf_kbd_t kbd{};
    g_api->input_get_kbd(&kbd);
    g3k_elf_gamepad_t pad{};
    g_api->input_get_gamepad(&pad);
    g_gamepad_rate = pad.connected ? pad.report_rate_hz : -1;

    uint32_t held = 0;
    uint32_t tap  = 0;
    for (int i = 0; i < 6; ++i) {
        if (kbd.keys[i]) held |= hid_code_to_apotris(kbd.keys[i]);
    }
    for (int i = 0; i < kbd.pressed_cnt && i < 8; ++i) {
        if (kbd.pressed[i]) tap |= hid_code_to_apotris(kbd.pressed[i]);
    }
    if (pad.connected) {
        held |= gamepad_to_apotris(pad.buttons);
    }

    g_hit  = (held & ~g_down) | tap;
    g_rel  = (g_down | g_hit) & ~held;
    g_down = held;
    if (g_auto_pause_game) {
        g_auto_pause_game = false;
        if (dynamic_cast<GameScene *>(scene) != nullptr && !paused && !demo && !replaying) {
            g_hit |= KEY_START;
        }
    }
    if (g_hit || held) g_api->note_activity();
}

uint32_t keys_raw()              { return g_down; }
uint32_t key_is_down(uint32_t m) { return g_down & m; }
uint32_t key_hit(uint32_t m)     { return g_hit & m; }
uint32_t key_released(uint32_t m){ return g_rel & m; }
uint32_t key_first()             { return g_hit ? (1u << __builtin_ctz(g_hit)) : (uint32_t)UNBOUND; }

int  tab5DemoDelayFrames()    { return g_dev_settings.demoDelaySeconds * 60; }
int  tab5DemoSoundLevel()     { return g_dev_settings.demoSoundLevel; }
bool tab5SkipHighScoreName()  { return g_dev_settings.skipHighScoreName; }
int  tab5GamepadRate()        { return g_gamepad_rate; }
int  tab5GamepadBattery()     { return -1; }
int  tab5Brightness()         { return g_brightness; }
void tab5SetBrightness(int p) {
    g_brightness = std::clamp(p, 10, 100);
    if (g_api) g_api->set_brightness(g_brightness);
}
int  tab5Volume()             { return g_volume.load(std::memory_order_relaxed); }
void tab5SetVolume(int p)     {
    int v = std::clamp(p, 0, 100);
    g_volume.store(v, std::memory_order_relaxed);
    if (g_api) g_api->audio_set_volume(v);
}
bool      tab5DotFont()       { return g_dot_font; }
const u8 *tab5FontTiles()     { return g_dot_font ? tab5_dot_font_bin : font1tiles_bin; }
void      tab5SetDotFont(bool en) {
    if (g_dot_font == en) return;
    g_dot_font = en;
    loadTiles(2, 1, tab5FontTiles(), font1tiles_bin_size / 32);
}
bool tab5SavePreferences()    { return save_device_cfg(); }
bool tab5RestoreDefaultPreferences() {
    g_dev_settings = tab5tris::Tab5Settings{};
    g_dev_settings.rotateDisplay = false;
    tab5SetDotFont(true);
    return save_device_cfg();
}
const tab5tris::Tab5Settings &tab5Settings() { return g_dev_settings; }
bool tab5ApplySettings(const tab5tris::Tab5Settings &s) {
    g_dev_settings = s;
    g_force_full.store(true, std::memory_order_release);
    return true;
}
void tab5ButtonTest() {}

void tab5WaitTick()
{
    if (!g_api) return;
    if (g_api->should_exit()) {
        g_running.store(false, std::memory_order_release);
        return;
    }

    /* Cooperative app-aware pause when Gadget3000 opens the System Menu (Star / Alt+Z):
     * safely freezes rendering & audio at a clean frame boundary so LVGL never fights
     * Apotris for the DPI framebuffer, then cleanly resyncs & repaints on resume. */
    if (g_api->struct_size >= offsetof(g3k_elf_api_t, wait_until_resumed) + sizeof(g_api->wait_until_resumed) &&
        g_api->is_paused && g_api->is_paused()) {
        /* If currently in active gameplay, trigger Apotris pause upon resume */
        if (dynamic_cast<GameScene *>(scene) != nullptr && !paused && !demo && !replaying) {
            g_auto_pause_game = true;
        }
        for (auto &v : g_voices) v.active = false;
        const bool resumed = g_api->wait_until_resumed();
        if (!resumed || g_api->should_exit()) {
            g_running.store(false, std::memory_order_release);
            return;
        }
        /* Re-sync brightness/volume in case user adjusted them in System Menu Settings */
        g_brightness = g_api->get_brightness();
        g_volume.store(g_api->audio_get_volume(), std::memory_order_relaxed);
        /* Reset 60 FPS frame pacing & force full 1280x720 repaint over closed menu */
        g_start_us    = 0;
        g_frame_num   = 0;
        g_fps_win_us  = 0;
        g_fps_win_cnt = 0;
        if (g_prev_cols) {
            std::memset(g_prev_cols, 0xFF, (size_t)kSceneW * kSceneH * sizeof(uint16_t));
        }
        g_force_full.store(true, std::memory_order_release);
        /* Latch held inputs so the button that closed the menu never triggers in-game drop */
        g3k_elf_gamepad_t pad{};
        g_api->input_get_gamepad(&pad);
        g3k_elf_kbd_t kbd{};
        g_api->input_get_kbd(&kbd);
        g_down = pad.connected ? gamepad_to_apotris(pad.buttons) : 0;
        for (int i = 0; i < 6; ++i) {
            if (kbd.keys[i]) g_down |= hid_code_to_apotris(kbd.keys[i]);
        }
        g_hit = 0;
        g_rel = 0;
    }

    if (g_pending_font_reload.exchange(false, std::memory_order_acq_rel)) {
        loadTiles(2, 1, tab5FontTiles(), font1tiles_bin_size / 32);
        g_force_full.store(true, std::memory_order_release);
    }
    if (g_pending_defaults.exchange(false, std::memory_order_acq_rel) && savefile) {
        tab5tris::saveDefaultPreset(*savefile, true);
    }

    if (g_rendering) {
        TLN_UpdateFrame(0);
        present_frame();
    }

    /* Update battery & FPS stats */
    const int64_t now = g_api->time_us();
    g_fps_win_cnt++;
    if (g_fps_win_us == 0) {
        g_fps_win_us = now;
    } else if (now - g_fps_win_us >= 500000LL) {
        g_fps_tenths = (int)((g_fps_win_cnt * 10000000LL) / (now - g_fps_win_us));
        fps = (float)g_fps_tenths / 10.0f;
        g_fps_win_cnt = 0;
        g_fps_win_us  = now;
        g3k_elf_battery_t bat{};
        g_api->get_battery(&bat);
        batteryPercentage = bat.present ? bat.percent : -1;
        charging = bat.charging;
    }

    if (g_start_us == 0) g_start_us = now;
    g_frame_num++;
    const int64_t deadline = g_start_us + (g_frame_num * 1000000LL) / 60LL;
    const int64_t wait_us  = deadline - g_api->time_us();
    if (wait_us > 1000) {
        g_api->sleep_ms((uint32_t)(wait_us / 1000));
    } else if (wait_us < -50000) {
        /* Resync clock if we fell behind (e.g. menu load / SD save) */
        g_start_us  = g_api->time_us();
        g_frame_num = 0;
    }
}

void windowInit() {}
bool closed() { return g_running.load(std::memory_order_acquire); }
void quit()
{
    g_running.store(false, std::memory_order_release);
    if (g_api) g_api->request_exit();
}
void refreshWindowSize() {}
void toggleRendering(bool en) { g_rendering = en; }
void initRumble() {}
void rumbleOutput(uint16_t) {}
void rumbleStop() {}

/* ==================== AUDIO HOOKS CALLED BY APOTRIS ==================== */
void sfxRate(int effect, float speed)
{
    if (!savefile || effect < 0 || effect >= (int)(sizeof(effectRanges) / sizeof(effectRanges[0]))) return;
    const int vol = std::min<int>(savefile->settings.sfxVolume, 10) *
                    (demo ? tab5tris::percentForLevel(tab5DemoSoundLevel()) : 100);
    if (vol <= 0) return;
    push_sfx(effectRanges[effect].offset, effectRanges[effect].samples, vol,
             std::clamp(speed, 0.1f, 4.0f));
}
void sfx(int effect) { sfxRate(effect, 1.0f); }

Songs songs;
int currentMenu = 0;
int currentlyPlayingSong = -1;
int getNextSong(int, int) { return -1; }
void setMusicTempo(int) {}
void setMusicVolume(int) {}
void startSong(int, bool) {}
void stopSong() {}
void pauseSong() {}
void resumeSong() {}
std::string getSongName(int) { return {}; }
void playSong(int, int) {}
void playSongRandom(int) {}
void playNextSong() {}
std::string getDisplayTrackName(int) { return {}; }
void toggleSong(int, int, bool) {}
bool getSongState(int, int) { return false; }
void checkSongs() {}
void stopMusic() {}

/* ==================== SD SAVEFILES & GAME SETTINGS ==================== */
std::string getSavefilePath() { return kSavePath; }

void loadSavefile()
{
    auto loaded = std::make_unique<Save>();
    for (const char *path : {kSavePath, kBakSavePath}) {
        FILE *f = std::fopen(path, "rb");
        if (!f) continue;
        const size_t n = std::fread(loaded.get(), 1, sizeof(Save), f);
        std::fclose(f);
        if (n == sizeof(Save)) {
            savefile = loaded.release();
            return;
        }
    }
    savefile = new Save{};
}

void saveSavefile()
{
    if (!savefile) return;
    mkdir(kAppDir, 0775);
    FILE *f = std::fopen(kTmpSavePath, "wb");
    if (!f) return;
    const bool wr = std::fwrite(savefile, 1, sizeof(Save), f) == sizeof(Save) &&
                    std::fflush(f) == 0 && fsync(fileno(f)) == 0;
    const bool cl = std::fclose(f) == 0;
    if (wr && cl) {
        if (access(kSavePath, F_OK) == 0) {
            unlink(kBakSavePath);
            rename(kSavePath, kBakSavePath);
        }
        if (rename(kTmpSavePath, kSavePath) == 0) return;
    }
    unlink(kTmpSavePath);
}

namespace tab5tris {
struct GameSettingsRec {
    uint32_t version;
    Settings options;
    decltype(Save::customSkins) skins;
    decltype(Save::customPalettes) palettes;
};

void applyTab5GameDefaults(Settings &s)
{
    s.announcer = false;
    s.effects = 0;
    s.volume = 0;
    s.edges = false;
    s.skin = 8;
    s.palette = 7;
    s.shadow = 0;
    s.shakeAmount = 0;
    s.colors = 0;
    s.clearEffect = 3;
    s.backgroundGradient = 0x2d6b;
    s.frameBackground = 2;
    s.backgroundType = 0;
    s.screenShakeType = 0;
    s.clearDirection = 1;
    s.peek = false;
    s.interruptCountdown = true;
    s.clearText = 1;
    s.smoothGravity = false;
    s.profiles[0].backgroundGradient = 683885926;
    s.profiles[0].smoothGravity = true;
}

bool saveGameSettings(const Save &save)
{
    mkdir(kAppDir, 0775);
    auto rec = std::make_unique<GameSettingsRec>();
    rec->version = 1;
    std::memcpy(&rec->options, &save.settings, sizeof(rec->options));
    std::memcpy(rec->skins, save.customSkins, sizeof(rec->skins));
    std::memcpy(rec->palettes, save.customPalettes, sizeof(rec->palettes));
    FILE *f = std::fopen(kGameCfgPath, "wb");
    if (!f) return false;
    const bool ok = std::fwrite(rec.get(), 1, sizeof(*rec), f) == sizeof(*rec) && std::fflush(f) == 0;
    std::fclose(f);
    return ok;
}

void loadGameSettings(Save &save, bool importLegacy)
{
    FILE *f = std::fopen(kGameCfgPath, "rb");
    if (!f) {
        if (importLegacy) saveGameSettings(save);
        return;
    }
    auto rec = std::make_unique<GameSettingsRec>();
    const size_t n = std::fread(rec.get(), 1, sizeof(*rec), f);
    std::fclose(f);
    if (n != sizeof(*rec) || rec->version != 1) return;
    std::memcpy(&save.settings, &rec->options, sizeof(rec->options));
    std::memcpy(save.customSkins, rec->skins, sizeof(rec->skins));
    std::memcpy(save.customPalettes, rec->palettes, sizeof(rec->palettes));
}

bool saveDefaultPreset(Save &save, bool tab5Preset)
{
    const auto prev = save.settings;
    save.settings = upstreamGameDefaults();
    if (tab5Preset) applyTab5GameDefaults(save.settings);
    if (saveGameSettings(save)) return true;
    save.settings = prev;
    return false;
}
} // namespace tab5tris

/* ==================== ELF ENTRY POINT ==================== */
extern "C" __attribute__((visibility("default"))) int app_main(int argc, char **argv)
{
    (void)argc; (void)argv;
    g_api = g3k_elf_get_api();
    if (!g_api || g_api->version != G3K_ELF_API_VERSION) {
        return -1;
    }

    g_api->log_info("tab5tris", "Starting Tab5tris ELF (Apotris 4.2.0)");
    mkdir(kAppDir, 0775);
    load_device_cfg();

    g_dpi_fb = g_api->get_dpi_fb(&g_dpi_fb_sz);
    if (!g_dpi_fb || g_dpi_fb_sz < (size_t)kScreenW * kScreenH * sizeof(uint16_t)) {
        g_api->log_info("tab5tris", "DPI framebuffer unavailable");
        return -2;
    }

    const size_t scene_bytes = (size_t)kSceneW * kSceneH * sizeof(uint16_t);
    g_cur_cols  = (uint16_t *)g_api->alloc_psram(scene_bytes);
    g_prev_cols = (uint16_t *)g_api->alloc_psram(scene_bytes);
    if (!g_cur_cols || !g_prev_cols) {
        if (g_cur_cols)  g_api->free_mem(g_cur_cols);
        if (g_prev_cols) g_api->free_mem(g_prev_cols);
        return -3;
    }
    std::memset(g_cur_cols,  0, scene_bytes);
    std::memset(g_prev_cols, 0xFF, scene_bytes);

    /* Load optional external SFX PCM bank into PSRAM */
    FILE *pf = std::fopen(kPcmPath, "rb");
    if (pf) {
        if (std::fseek(pf, 0, SEEK_END) == 0) {
            long psz = std::ftell(pf);
            std::rewind(pf);
            if (psz > 0 && psz < 4 * 1024 * 1024) {
                g_pcm_data = (int16_t *)g_api->alloc_psram((size_t)psz);
                if (g_pcm_data) {
                    size_t rd = std::fread(g_pcm_data, 1, (size_t)psz, pf);
                    g_pcm_samples = (uint32_t)(rd / sizeof(int16_t));
                    g_api->log_info("tab5tris", "Loaded effects.pcm (%u samples)", (unsigned)g_pcm_samples);
                }
            }
        }
        std::fclose(pf);
    } else {
        g_api->log_info("tab5tris", "No effects.pcm at %s (running silent)", kPcmPath);
    }

    g_running.store(true, std::memory_order_release);
    g_force_full.store(true, std::memory_order_release);
    g_start_us    = 0;
    g_frame_num   = 0;
    g_fps_win_us  = 0;
    g_fps_win_cnt = 0;
    g_fps_tenths  = 0;
    g_down = g_hit = g_rel = 0;
    g_last_rot = g_dev_settings.rotateDisplay;

    /* Register HTTP :80 unified config provider & audio callback, pause LVGL */
    g_api->cfg_register(&kCfgProvider);
    g_api->pause_lvgl(true);
    std::memset(g_dpi_fb, 0, (size_t)kScreenW * kScreenH * sizeof(uint16_t));
    g_api->cache_sync(g_dpi_fb, (size_t)kScreenW * kScreenH * sizeof(uint16_t));
    if (g_pcm_data && g_pcm_samples > 0) {
        g_api->audio_set_pcm_cb(audio_pcm_cb, nullptr);
    }

    int rc = apotrisMain();

    /* Clean teardown */
    g_api->audio_set_pcm_cb(nullptr, nullptr);
    g_api->cfg_unregister();
    g_api->pause_lvgl(false);

    if (g_pcm_data)  { g_api->free_mem(g_pcm_data);  g_pcm_data = nullptr; g_pcm_samples = 0; }
    if (g_cur_cols)  { g_api->free_mem(g_cur_cols);  g_cur_cols = nullptr; }
    if (g_prev_cols) { g_api->free_mem(g_prev_cols); g_prev_cols = nullptr; }

    g_api->log_info("tab5tris", "Tab5tris exited cleanly (rc=%d)", rc);
    return rc;
}
