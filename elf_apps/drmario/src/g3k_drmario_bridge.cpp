/*
 * Gadget3000 ELF App Bridge for Dr. Mario (adapted from rGnng/tab5capsule).
 * Direct 1280x720 RGB565 MIPI-DSI rendering (320x240 integer 4x3 expansion),
 * 48 kHz ES8388 audio callback mixing NES 2A03 / SNES SPC700 ADPCM BGM + PCM SFX,
 * cooperative grayscale System Menu pause, and unified HTTP :80 Bootstrap config.
 */

#include "core/g3k_elf_sdk.h"
#include "drmario_game.h"
#include "drmario_audio.h"
#include "nes_ppu_render.h"
#include "nes_music_adpcm.h"
#include "nes_sfx_pcm.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/stat.h>

G3K_ELF_DEFINE_META("drmario", "Dr. Mario", "1.0.0");

namespace {

constexpr const char *kAppDir   = "/sdcard/Gadget3000/apps/drmario";
constexpr const char *kSavePath = "/sdcard/Gadget3000/apps/drmario/save.bin";

constexpr uint32_t kSaveMagic   = 0x44524D31u; /* "DRM1" */
constexpr uint32_t kSaveVersion = 1;

struct PersistedSave {
    uint32_t magic;
    uint32_t version;
    uint32_t top_score;
    uint8_t  audio_style; /* 0=NES, 1=SNES */
    uint8_t  rotate_180;
    uint8_t  reserved[2];
};

const g3k_elf_api_t *g_api = nullptr;
uint16_t            *g_dsi_fb = nullptr;
size_t               g_dsi_fb_sz = 0;
uint16_t            *g_native_fb = nullptr;
uint16_t            *g_prev_fb = nullptr;
std::atomic<bool>    g_running{true};
std::atomic<bool>    g_force_full_blit{true};

DrMarioGame          g_game;
DrMario2P            g_2p;
NesPpuRenderer       g_ppu;
uint32_t             g_saved_top_score = 10000;
int                  g_title_idle_frames = 0;
int                  g_blackout_frames = 0;
int                  g_last_scene_key = -1;
int                  g_opt_row = 0;
int                  g_num_players = 1;
int                  g_p2_level = 0;
SpeedSetting         g_p2_speed = SPEED_MED;
int                  g_p2_opt_row = 0;
bool                 g_in_2p_match = false;
bool                 g_rotate_180 = false;
bool                 g_last_rot = false;
std::atomic<int>     g_volume{70};
int                  g_brightness = 80;

/* ==================== LOCK-FREE ADPCM BGM + 4-VOICE SFX MIXER ==================== */
static const int IMA_IDX[16] = { -1,-1,-1,-1,2,4,6,8, -1,-1,-1,-1,2,4,6,8 };
static const int IMA_STEP[89] = {
    7,8,9,10,11,12,13,14,16,17,19,21,23,25,28,31,34,37,41,45,50,55,60,66,73,80,88,97,107,118,130,143,
    157,173,190,209,230,253,279,307,337,371,408,449,494,544,598,658,724,796,876,963,1060,1166,1282,1411,
    1552,1707,1878,2066,2272,2499,2749,3024,3327,3660,4026,4428,4871,5358,5894,6484,7132,7845,8630,9493,
    10442,11487,12635,13899,15289,16818,18500,20350,22385,24623,27086,29794,32767
};

std::atomic<int>  g_bgm{ BGM_NONE };
std::atomic<int>  g_audio_style{ STYLE_NES };
std::atomic<bool> g_muted{ false };

const AdpcmTrackInfo *g_track = nullptr;
uint32_t              g_adpcm_pos = 0;
int                   g_adpcm_pred = 0;
int                   g_adpcm_step = 0;
int32_t               g_mute_env = 256;
int16_t               g_cur_sample = 0;
int16_t               g_next_sample = 0;
uint32_t              g_resamp_phase = 0; /* 16.16 fixed point in source rate (NES_ADPCM_RATE) */

struct SfxReq {
    const int16_t *data;
    int            len;
};
struct PcmVoice {
    const int16_t *data = nullptr;
    int            len = 0;
    int            pos = 0;
};

SfxReq                g_sfx_ring[16];
std::atomic<uint32_t> g_sfx_head{0};
std::atomic<uint32_t> g_sfx_tail{0};
PcmVoice              g_sfx_voices[4];

const AdpcmTrackInfo *lookup_track(BgmId id, bool snes)
{
    switch (id) {
        case BGM_TITLE:        return snes ? &SNES_BGM_TITLE       : &NES_BGM_TITLE;
        case BGM_SELECT:       return snes ? &SNES_BGM_TITLE       : &NES_BGM_SELECT;
        case BGM_FEVER:        return snes ? &SNES_BGM_FEVER       : &NES_BGM_FEVER;
        case BGM_CHILL:        return snes ? &SNES_BGM_CHILL       : &NES_BGM_CHILL;
        case BGM_CLEAR_FEVER:  return snes ? &SNES_BGM_STAGE_CLEAR : &NES_BGM_CLEAR_FEVER;
        case BGM_CLEAR_CHILL:  return snes ? &SNES_BGM_STAGE_CLEAR : &NES_BGM_CLEAR_CHILL;
        case BGM_GAME_OVER:    return snes ? &SNES_BGM_GAME_OVER   : &NES_BGM_GAME_OVER;
        case BGM_VS_WIN:       return snes ? &SNES_BGM_STAGE_CLEAR : &NES_BGM_VS_WIN;
        case BGM_INTERMISSION: return &NES_BGM_INTERMISSION;
        case BGM_ENDING:       return &NES_BGM_ENDING;
        default:               return nullptr;
    }
}

void push_sfx(SoundEvent ev)
{
    if (ev == SFX_NONE) return;
    SfxReq r{nullptr, 0};
    switch (ev) {
        case SFX_MOVE:          r = { NES_SFX_MOVE,          (int)(sizeof(NES_SFX_MOVE)/2) }; break;
        case SFX_ROTATE:        r = { NES_SFX_ROTATE,        (int)(sizeof(NES_SFX_ROTATE)/2) }; break;
        case SFX_LAND:          r = { NES_SFX_LAND,          (int)(sizeof(NES_SFX_LAND)/2) }; break;
        case SFX_CLEAR:         r = { NES_SFX_CLEAR,         (int)(sizeof(NES_SFX_CLEAR)/2) }; break;
        case SFX_VIRUS_CLEAR:   r = { NES_SFX_VIRUS_CLEAR,   (int)(sizeof(NES_SFX_VIRUS_CLEAR)/2) }; break;
        case SFX_VIRUS_EXTINCT: r = { NES_SFX_VIRUS_EXTINCT, (int)(sizeof(NES_SFX_VIRUS_EXTINCT)/2) }; break;
        case SFX_SPEED_UP:      r = { NES_SFX_SPEED_UP,      (int)(sizeof(NES_SFX_SPEED_UP)/2) }; break;
        case SFX_GARBAGE:       r = { NES_SFX_GARBAGE,       (int)(sizeof(NES_SFX_GARBAGE)/2) }; break;
        case SFX_FALL:          r = { NES_SFX_FALL,          (int)(sizeof(NES_SFX_FALL)/2) }; break;
        case SFX_MENU_TICK:     r = { NES_SFX_MENU_TICK,     (int)(sizeof(NES_SFX_MENU_TICK)/2) }; break;
        case SFX_MENU_START:    r = { NES_SFX_MENU_START,    (int)(sizeof(NES_SFX_MENU_START)/2) }; break;
        default: return;
    }
    uint32_t head = g_sfx_head.load(std::memory_order_relaxed);
    uint32_t tail = g_sfx_tail.load(std::memory_order_acquire);
    if ((head - tail) >= 15) return;
    g_sfx_ring[head & 15] = r;
    g_sfx_head.store(head + 1, std::memory_order_release);
}

int16_t step_src_sample()
{
    bool muted = g_muted.load(std::memory_order_relaxed);
    const AdpcmTrackInfo *want = lookup_track((BgmId)g_bgm.load(std::memory_order_relaxed),
                                              g_audio_style.load(std::memory_order_relaxed) == STYLE_SNES);
    if (want != g_track) {
        g_track = want;
        g_adpcm_pos = 0;
        g_adpcm_pred = 0;
        g_adpcm_step = 0;
    }

    /* Drain lock-free SFX queue */
    uint32_t tail = g_sfx_tail.load(std::memory_order_relaxed);
    uint32_t head = g_sfx_head.load(std::memory_order_acquire);
    while (tail != head) {
        const SfxReq &r = g_sfx_ring[tail & 15];
        tail++;
        int slot = 0;
        for (int i = 0; i < 4; ++i) {
            if (!g_sfx_voices[i].data || g_sfx_voices[i].pos >= g_sfx_voices[i].len) {
                slot = i;
                break;
            }
        }
        g_sfx_voices[slot] = { r.data, r.len, 0 };
    }
    g_sfx_tail.store(tail, std::memory_order_release);

    int32_t bgm_s = 0;
    if (!muted || g_mute_env > 0) {
        if (g_track && g_adpcm_pos < g_track->total_samples) {
            uint8_t byte = g_track->data[g_adpcm_pos >> 1];
            int nibble = (g_adpcm_pos & 1) ? (byte >> 4) : (byte & 0x0F);
            int step = IMA_STEP[g_adpcm_step];
            int vpdiff = step >> 3;
            if (nibble & 4) vpdiff += step;
            if (nibble & 2) vpdiff += step >> 1;
            if (nibble & 1) vpdiff += step >> 2;
            if (nibble & 8) g_adpcm_pred -= vpdiff; else g_adpcm_pred += vpdiff;
            if (g_adpcm_pred > 32767) g_adpcm_pred = 32767;
            if (g_adpcm_pred < -32768) g_adpcm_pred = -32768;
            g_adpcm_step += IMA_IDX[nibble];
            if (g_adpcm_step < 0) g_adpcm_step = 0;
            if (g_adpcm_step > 88) g_adpcm_step = 88;
            bgm_s = (g_adpcm_pred * 3) >> 2;
            g_adpcm_pos++;
            if (g_adpcm_pos >= g_track->total_samples && g_track->loops) {
                g_adpcm_pos  = g_track->loop_start;
                g_adpcm_pred = g_track->loop_pred;
                g_adpcm_step = g_track->loop_step;
            }
        }
    }

    const int32_t target_env = muted ? 0 : 256;
    if (g_mute_env < target_env)      g_mute_env = std::min(target_env, g_mute_env + 4);
    else if (g_mute_env > target_env) g_mute_env = std::max(target_env, g_mute_env - 4);

    int32_t s = (bgm_s * g_mute_env) >> 8;
    for (int i = 0; i < 4; ++i) {
        if (g_sfx_voices[i].data && g_sfx_voices[i].pos < g_sfx_voices[i].len) {
            s += g_sfx_voices[i].data[g_sfx_voices[i].pos++];
        }
    }
    if (s > 32767) s = 32767;
    if (s < -32768) s = -32768;
    return (int16_t)s;
}

void audio_pcm_cb(int16_t *stereo_out, size_t frames, uint32_t sample_rate, void *ctx)
{
    (void)ctx;
    const int vol = g_volume.load(std::memory_order_relaxed);
    const uint32_t step = (uint32_t)(((uint64_t)NES_ADPCM_RATE << 16) / (sample_rate ? sample_rate : 48000u));

    for (size_t i = 0; i < frames; ++i) {
        g_resamp_phase += step;
        while (g_resamp_phase >= 65536u) {
            g_resamp_phase -= 65536u;
            g_cur_sample  = g_next_sample;
            g_next_sample = step_src_sample();
        }
        int32_t frac = (int32_t)(g_resamp_phase >> 8); /* 0..255 */
        int32_t interp = g_cur_sample + (((g_next_sample - g_cur_sample) * frac) >> 8);
        int32_t out = (interp * vol) / 100;
        if (out > 32767) out = 32767;
        if (out < -32768) out = -32768;
        stereo_out[i * 2]     = (int16_t)out;
        stereo_out[i * 2 + 1] = (int16_t)out;
    }
}

void on_game_sfx(SoundEvent ev, int /*combo*/)
{
    if (g_game.demo_mode) return;
    push_sfx(ev);
}

void sync_bgm()
{
    g_audio_style.store((int)g_game.audio_style, std::memory_order_relaxed);
    if (g_in_2p_match) {
        if (g_2p.paused) { g_muted.store(true, std::memory_order_relaxed); return; }
        g_muted.store(false, std::memory_order_relaxed);
        if (g_2p.round_winner >= 0) {
            g_bgm.store(g_2p.match_over
                ? (g_game.music_track == MUSIC_CHILL ? BGM_CLEAR_CHILL : BGM_CLEAR_FEVER)
                : BGM_VS_WIN, std::memory_order_relaxed);
        } else if (g_game.music_track == MUSIC_FEVER) g_bgm.store(BGM_FEVER, std::memory_order_relaxed);
        else if (g_game.music_track == MUSIC_CHILL)   g_bgm.store(BGM_CHILL, std::memory_order_relaxed);
        else                                          g_bgm.store(BGM_NONE, std::memory_order_relaxed);
        return;
    }
    if (g_game.demo_mode) {
        g_muted.store(false, std::memory_order_relaxed);
        g_bgm.store(BGM_TITLE, std::memory_order_relaxed);
        return;
    }
    if (g_game.state == STATE_PAUSED) {
        g_muted.store(true, std::memory_order_relaxed);
        return;
    }
    g_muted.store(false, std::memory_order_relaxed);
    switch (g_game.state) {
        case STATE_TITLE:        g_bgm.store(BGM_TITLE, std::memory_order_relaxed); break;
        case STATE_OPTIONS:      g_bgm.store(BGM_SELECT, std::memory_order_relaxed); break;
        case STATE_STAGE_CLEAR:  g_bgm.store(g_game.music_track == MUSIC_CHILL ? BGM_CLEAR_CHILL : BGM_CLEAR_FEVER, std::memory_order_relaxed); break;
        case STATE_INTERMISSION: g_bgm.store(g_game.intermission_stage >= 20 ? BGM_ENDING : BGM_INTERMISSION, std::memory_order_relaxed); break;
        case STATE_GAME_OVER:    g_bgm.store(BGM_GAME_OVER, std::memory_order_relaxed); break;
        default:
            if (g_game.music_track == MUSIC_FEVER)      g_bgm.store(BGM_FEVER, std::memory_order_relaxed);
            else if (g_game.music_track == MUSIC_CHILL) g_bgm.store(BGM_CHILL, std::memory_order_relaxed);
            else                                        g_bgm.store(BGM_NONE, std::memory_order_relaxed);
            break;
    }
}

/* ==================== PERSISTENCE (SD CARD) ==================== */
void load_save()
{
    g_saved_top_score = 10000;
    g_game.audio_style = STYLE_NES;
    g_rotate_180 = false;
    g_brightness = g_api ? g_api->get_brightness() : 80;
    g_volume.store(g_api ? g_api->audio_get_volume() : 70, std::memory_order_relaxed);

    FILE *f = std::fopen(kSavePath, "rb");
    if (!f) return;
    PersistedSave rec{};
    bool ok = std::fread(&rec, 1, sizeof(rec), f) == sizeof(rec);
    std::fclose(f);
    if (!ok || rec.magic != kSaveMagic || rec.version != kSaveVersion) return;

    if (rec.top_score > g_saved_top_score) g_saved_top_score = rec.top_score;
    g_game.audio_style = (rec.audio_style == 1) ? STYLE_SNES : STYLE_NES;
    g_rotate_180       = (rec.rotate_180 != 0);
}

void write_save()
{
    mkdir(kAppDir, 0775);
    PersistedSave rec{};
    rec.magic       = kSaveMagic;
    rec.version     = kSaveVersion;
    rec.top_score   = g_saved_top_score;
    rec.audio_style = (g_game.audio_style == STYLE_SNES) ? 1 : 0;
    rec.rotate_180  = g_rotate_180 ? 1 : 0;
    FILE *f = std::fopen(kSavePath, "wb");
    if (f) {
        std::fwrite(&rec, 1, sizeof(rec), f);
        std::fflush(f);
        std::fclose(f);
    }
}

/* ==================== UNIFIED HTTP :80 BOOTSTRAP CONFIG ==================== */
constexpr g3k_cfg_item_t kCfgItems[] = {
    { "sound_source", "Sound Source",    "Audio",   "Switch live between NES 2A03 and SNES SPC700 music",
      G3K_CFG_SELECT, 0, 1, 1, "NES 2A03|SNES SPC700", nullptr },
    { "volume",       "Volume",          "Audio",   "Master BGM & SFX volume",
      G3K_CFG_INT, 0, 100, 5, nullptr, "%" },
    { "brightness",   "Brightness",      "Display", "Screen brightness",
      G3K_CFG_INT, 10, 100, 5, nullptr, "%" },
    { "rotate_180",   "Rotate 180 deg",  "Display", "Flip landscape screen upside down",
      G3K_CFG_BOOL, 0, 1, 1, nullptr, nullptr },
    { "reset_score",  "Reset High Score","Actions", nullptr,
      G3K_CFG_ACTION, 0, 0, 0, nullptr, nullptr },
    { "quit_app",     "Quit to Gadget3000","Actions", nullptr,
      G3K_CFG_ACTION, 0, 0, 0, nullptr, nullptr },
};

bool cfg_get_value(const char *key, char *buf, size_t sz, void *)
{
    if (!key || !buf || sz == 0) return false;
    if (std::strcmp(key, "sound_source") == 0) { std::snprintf(buf, sz, "%d", g_game.audio_style == STYLE_SNES ? 1 : 0); return true; }
    if (std::strcmp(key, "volume") == 0)       { std::snprintf(buf, sz, "%d", g_volume.load(std::memory_order_relaxed)); return true; }
    if (std::strcmp(key, "brightness") == 0)   { std::snprintf(buf, sz, "%d", g_brightness); return true; }
    if (std::strcmp(key, "rotate_180") == 0)   { std::snprintf(buf, sz, "%s", g_rotate_180 ? "true" : "false"); return true; }
    return false;
}

bool cfg_set_value(const char *key, const char *val, void *)
{
    if (!key || !val) return false;
    if (std::strcmp(key, "sound_source") == 0) {
        g_game.audio_style = (std::atoi(val) != 0) ? STYLE_SNES : STYLE_NES;
        write_save();
        return true;
    }
    if (std::strcmp(key, "volume") == 0) {
        int v = std::clamp(std::atoi(val), 0, 100);
        g_volume.store(v, std::memory_order_relaxed);
        if (g_api) g_api->audio_set_volume(v);
        return true;
    }
    if (std::strcmp(key, "brightness") == 0) {
        g_brightness = std::clamp(std::atoi(val), 10, 100);
        if (g_api) g_api->set_brightness(g_brightness);
        return true;
    }
    if (std::strcmp(key, "rotate_180") == 0) {
        g_rotate_180 = (std::strcmp(val, "true") == 0 || std::strcmp(val, "1") == 0);
        g_force_full_blit.store(true, std::memory_order_release);
        write_save();
        return true;
    }
    return false;
}

bool cfg_on_action(const char *key, char *msg, size_t sz, void *)
{
    if (!key) return false;
    if (std::strcmp(key, "reset_score") == 0) {
        g_saved_top_score = 10000;
        g_game.top_score  = 10000;
        write_save();
        if (msg && sz) std::snprintf(msg, sz, "High score reset to 10000");
        return true;
    }
    if (std::strcmp(key, "quit_app") == 0) {
        g_running.store(false, std::memory_order_release);
        if (g_api) g_api->request_exit();
        if (msg && sz) std::snprintf(msg, sz, "Exiting Dr. Mario...");
        return true;
    }
    return false;
}

constexpr g3k_cfg_provider_t kCfgProvider = {
    .app_id      = "drmario",
    .app_name    = "Dr. Mario",
    .app_version = "1.0.0",
    .items       = kCfgItems,
    .item_count  = sizeof(kCfgItems) / sizeof(kCfgItems[0]),
    .get_value   = cfg_get_value,
    .set_value   = cfg_set_value,
    .on_action   = cfg_on_action,
    .ctx         = nullptr,
};

/* ==================== DIRECT MIPI-DSI 4x3 BLITTER ==================== */
void present_4x3()
{
    if (!g_dsi_fb || !g_native_fb) return;

    alignas(16) uint16_t row720[720];
    const bool flip180 = g_rotate_180;
    bool full = g_force_full_blit.exchange(false, std::memory_order_acq_rel) || !g_prev_fb;
    if (flip180 != g_last_rot) {
        g_last_rot = flip180;
        full = true;
    }
    int min_py = 1280, max_py = 0;

    for (int nx = 0; nx < NES_NATIVE_W; ++nx) {
        if (!full) {
            bool dirty = false;
            const uint16_t *cur = g_native_fb + nx;
            const uint16_t *prv = g_prev_fb   + nx;
            for (int ny = 0; ny < NES_NATIVE_H; ++ny) {
                if (cur[ny * NES_NATIVE_W] != prv[ny * NES_NATIVE_W]) { dirty = true; break; }
            }
            if (!dirty) continue;
        }

        const uint16_t *col = g_native_fb + nx;
        uint16_t *dst = row720;
        if (!flip180) {
            /* Standard Gadget3000 landscape (LV_DISPLAY_ROTATION_90): px = ny*3, py = (319-nx)*4 */
            for (int ny = 0; ny < NES_NATIVE_H; ++ny) {
                uint16_t c = col[ny * NES_NATIVE_W];
                dst[0] = c; dst[1] = c; dst[2] = c;
                dst += 3;
            }
        } else {
            /* Flipped 180 deg: px = (239-ny)*3, py = nx*4 */
            for (int ny = NES_NATIVE_H - 1; ny >= 0; --ny) {
                uint16_t c = col[ny * NES_NATIVE_W];
                dst[0] = c; dst[1] = c; dst[2] = c;
                dst += 3;
            }
        }

        int py0 = !flip180 ? ((NES_NATIVE_W - 1 - nx) * 4) : (nx * 4);
        uint16_t *p0 = g_dsi_fb + py0 * 720;
        std::memcpy(p0,            row720, sizeof(row720));
        std::memcpy(p0 + 720,      row720, sizeof(row720));
        std::memcpy(p0 + 720 * 2,  row720, sizeof(row720));
        std::memcpy(p0 + 720 * 3,  row720, sizeof(row720));

        if (py0 < min_py) min_py = py0;
        if (py0 + 4 > max_py) max_py = py0 + 4;
    }

    if (min_py < max_py && g_api) {
        g_api->cache_sync(g_dsi_fb + min_py * 720, (size_t)(max_py - min_py) * 720 * sizeof(uint16_t));
    }
    if (g_prev_fb) {
        std::memcpy(g_prev_fb, g_native_fb, NES_NATIVE_W * NES_NATIVE_H * sizeof(uint16_t));
    }
}

/* ==================== INPUT DECODING (KEYBOARD + GAMEPAD + TOUCH) ==================== */
enum : uint16_t {
    BTN_LEFT    = 1u << 0,
    BTN_RIGHT   = 1u << 1,
    BTN_UP      = 1u << 2,
    BTN_DOWN    = 1u << 3,
    BTN_ROT_CW  = 1u << 4,
    BTN_ROT_CCW = 1u << 5,
    BTN_DROP    = 1u << 6,
    BTN_PAUSE   = 1u << 7,
    BTN_SELECT  = 1u << 8,
    BTN_RESET   = 1u << 9,
};

uint16_t hid_to_btns(uint8_t code)
{
    switch (code) {
    case 0x50: return BTN_LEFT;
    case 0x4F: return BTN_RIGHT;
    case 0x52: return BTN_UP;
    case 0x51: return BTN_DOWN;
    case 0x2C: return BTN_DROP;              /* Space -> Hard Drop */
    case 0x1B: return BTN_ROT_CW;            /* X -> Rotate CW / Confirm */
    case 0x1D: return BTN_ROT_CCW;           /* Z -> Rotate CCW / Back */
    case 0x28: case 0x58: return BTN_PAUSE;  /* Enter -> Start / Pause */
    case 0x29: return BTN_PAUSE;             /* Esc -> Pause */
    case 0x2B: return BTN_SELECT;            /* Tab -> Select */
    case 0x15: return BTN_RESET;             /* R -> Back to Options */
    default:   return 0;
    }
}

uint16_t pad_to_btns(uint32_t b)
{
    uint16_t m = 0;
    if (b & G3K_PAD_LEFT)   m |= BTN_LEFT;
    if (b & G3K_PAD_RIGHT)  m |= BTN_RIGHT;
    if (b & G3K_PAD_UP)     m |= BTN_UP;
    if (b & G3K_PAD_DOWN)   m |= BTN_DOWN;
    if (b & G3K_PAD_A)      m |= BTN_ROT_CW;
    if (b & G3K_PAD_B)      m |= BTN_ROT_CCW;
    if (b & G3K_PAD_X)      m |= BTN_DROP;
    if (b & G3K_PAD_Y)      m |= BTN_ROT_CCW;
    if (b & G3K_PAD_START)  m |= BTN_PAUSE;
    if (b & G3K_PAD_SELECT) m |= BTN_SELECT;
    return m;
}

void merge_btns(InputState &out, uint16_t held, uint16_t pressed)
{
    out.left              |= (held & BTN_LEFT) != 0;
    out.right             |= (held & BTN_RIGHT) != 0;
    out.down              |= (held & BTN_DOWN) != 0;
    out.pressed.hard_drop |= (pressed & (BTN_DROP | BTN_UP)) != 0;
    out.pressed.rot_cw    |= (pressed & BTN_ROT_CW) != 0;
    out.pressed.rot_ccw   |= (pressed & BTN_ROT_CCW) != 0;
    out.pressed.pause     |= (pressed & BTN_PAUSE) != 0;
}

bool handle_menu_keys(uint16_t pressed)
{
    if (!pressed) return false;

    if (g_in_2p_match) {
        if (pressed & (BTN_PAUSE | BTN_ROT_CW)) {
            if (g_2p.round_winner >= 0) {
                push_sfx(SFX_MENU_START);
                if (g_2p.match_over) {
                    g_in_2p_match = false;
                    g_game.state = STATE_OPTIONS;
                } else {
                    g_2p.start_round();
                }
                return true;
            }
        } else if (pressed & BTN_RESET) {
            g_in_2p_match = false;
            g_game.state = STATE_OPTIONS;
            push_sfx(SFX_MENU_TICK);
            return true;
        }
        return false;
    }

    if (g_game.demo_mode) {
        g_game.demo_mode = false;
        g_game.state = STATE_TITLE;
        g_title_idle_frames = 0;
        push_sfx(SFX_MENU_TICK);
        return true;
    }

    if (g_game.state == STATE_TITLE) {
        g_title_idle_frames = 0;
        if (pressed & (BTN_UP | BTN_DOWN | BTN_SELECT)) {
            g_num_players = (g_num_players == 1) ? 2 : 1;
            push_sfx(SFX_MENU_TICK);
        } else if (pressed & (BTN_PAUSE | BTN_ROT_CW | BTN_DROP)) {
            push_sfx(SFX_MENU_START);
            g_game.state = STATE_OPTIONS;
            g_opt_row = 0;
            g_p2_opt_row = 0;
        }
        return true;
    }

    if (g_game.state == STATE_OPTIONS) {
        if (pressed & (BTN_ROT_CCW | BTN_RESET)) {
            g_game.state = STATE_TITLE;
            push_sfx(SFX_MENU_TICK);
        } else if (pressed & BTN_UP) {
            g_opt_row = (g_opt_row + 3) % 4;
            push_sfx(SFX_MENU_TICK);
        } else if (pressed & BTN_DOWN) {
            g_opt_row = (g_opt_row + 1) % 4;
            push_sfx(SFX_MENU_TICK);
        } else if (pressed & BTN_LEFT) {
            if (g_opt_row == 0 && g_game.level > 0) g_game.level--;
            else if (g_opt_row == 1) g_game.speed = (SpeedSetting)(((int)g_game.speed + 2) % 3);
            else if (g_opt_row == 2) g_game.music_track = (MusicTrack)(((int)g_game.music_track + 2) % 3);
            else if (g_opt_row == 3) { g_game.audio_style = (g_game.audio_style == STYLE_NES) ? STYLE_SNES : STYLE_NES; write_save(); }
            push_sfx(SFX_MENU_TICK);
        } else if (pressed & BTN_RIGHT) {
            if (g_opt_row == 0 && g_game.level < 20) g_game.level++;
            else if (g_opt_row == 1) g_game.speed = (SpeedSetting)(((int)g_game.speed + 1) % 3);
            else if (g_opt_row == 2) g_game.music_track = (MusicTrack)(((int)g_game.music_track + 1) % 3);
            else if (g_opt_row == 3) { g_game.audio_style = (g_game.audio_style == STYLE_NES) ? STYLE_SNES : STYLE_NES; write_save(); }
            push_sfx(SFX_MENU_TICK);
        } else if (pressed & (BTN_PAUSE | BTN_ROT_CW)) {
            push_sfx(SFX_MENU_START);
            if (g_num_players == 2) {
                g_in_2p_match = true;
                g_2p.start_match(g_game.level, g_game.speed, g_p2_level, g_p2_speed,
                                 g_game.music_track, g_game.audio_style, on_game_sfx);
            } else {
                g_game.start_new_game();
            }
        }
        return true;
    }

    if (g_game.state == STATE_STAGE_CLEAR && g_game.state_timer >= 20 && (pressed & (BTN_PAUSE | BTN_ROT_CW))) {
        push_sfx(SFX_MENU_START);
        if (g_game.should_trigger_intermission()) g_game.start_intermission();
        else g_game.start_level(g_game.level < 99 ? g_game.level + 1 : 99);
        return true;
    }
    if (g_game.state == STATE_INTERMISSION && g_game.state_timer >= 30 && (pressed & (BTN_PAUSE | BTN_ROT_CW))) {
        push_sfx(SFX_MENU_START);
        if (g_game.intermission_stage >= 20) g_game.state = STATE_OPTIONS;
        else g_game.start_level(g_game.level < 99 ? g_game.level + 1 : 99);
        return true;
    }
    if (g_game.state == STATE_GAME_OVER && g_game.state_timer >= 20 && (pressed & (BTN_PAUSE | BTN_ROT_CW))) {
        push_sfx(SFX_MENU_START);
        g_game.state = STATE_OPTIONS;
        return true;
    }
    if (g_game.state == STATE_PAUSED && (pressed & BTN_RESET)) {
        g_game.state = STATE_OPTIONS;
        push_sfx(SFX_MENU_TICK);
        return true;
    }
    return false;
}

void handle_tap(int tx, int ty)
{
    if (g_rotate_180) { tx = 1279 - tx; ty = 719 - ty; }
    int nx = tx / 4;
    int ny = ty / 3;
    const int ox = NES_STAGE_OX;

    if (g_in_2p_match) {
        if (g_2p.paused) { g_2p.paused = false; push_sfx(SFX_MENU_TICK); }
        else if (g_2p.round_winner >= 0) {
            push_sfx(SFX_MENU_START);
            if (g_2p.match_over) { g_in_2p_match = false; g_game.state = STATE_OPTIONS; }
            else g_2p.start_round();
        } else if (tx >= 540 && tx <= 740 && ty < 130) {
            g_2p.paused = true; push_sfx(SFX_MENU_TICK);
        }
        return;
    }

    if (g_game.demo_mode) {
        g_game.demo_mode = false;
        g_game.state = STATE_TITLE;
        g_title_idle_frames = 0;
        push_sfx(SFX_MENU_TICK);
        return;
    }

    if (g_game.state == STATE_TITLE) {
        g_title_idle_frames = 0;
        g_num_players = (ny >= 178 && ny <= 200) ? 2 : 1;
        push_sfx(SFX_MENU_START);
        g_game.state = STATE_OPTIONS;
        g_opt_row = 0;
        g_p2_opt_row = 0;
        return;
    }

    if (g_game.state == STATE_OPTIONS) {
        if (g_opt_row >= 3) {
            if (ny >= 48 && ny <= 78 && nx >= ox + 80 && nx <= ox + 176) {
                g_opt_row = 2; push_sfx(SFX_MENU_TICK); return;
            }
            if (ny >= 112 && ny <= 160 && nx >= ox + 40 && nx <= ox + 216) {
                g_game.audio_style = (nx < ox + 128) ? STYLE_NES : STYLE_SNES;
                write_save(); push_sfx(SFX_MENU_TICK); return;
            }
            if (ny < 46 || ny > 224 || nx < ox + 20 || nx > ox + 236) {
                push_sfx(SFX_MENU_START);
                if (g_num_players == 2) {
                    g_in_2p_match = true;
                    g_2p.start_match(g_game.level, g_game.speed, g_p2_level, g_p2_speed,
                                     g_game.music_track, g_game.audio_style, on_game_sfx);
                } else g_game.start_new_game();
            }
            return;
        }
        if (ny >= 70 && ny <= (g_num_players == 2 ? 95 : 108) && nx >= ox + 80 && nx <= ox + 176) {
            g_game.level = std::clamp((nx - (ox + 88) + 2) / 4, 0, 20);
            g_opt_row = 0; push_sfx(SFX_MENU_TICK); return;
        }
        if (g_num_players == 2 && ny >= 96 && ny <= 116 && nx >= ox + 80 && nx <= ox + 176) {
            g_p2_level = std::clamp((nx - (ox + 88) + 2) / 4, 0, 20);
            g_p2_opt_row = 0; push_sfx(SFX_MENU_TICK); return;
        }
        if (ny >= 126 && ny <= (g_num_players == 2 ? 148 : 162)) {
            g_opt_row = 1;
            g_game.speed = (nx < ox + 118) ? SPEED_LOW : ((nx < ox + 158) ? SPEED_MED : SPEED_HI);
            push_sfx(SFX_MENU_TICK); return;
        }
        if (g_num_players == 2 && ny >= 149 && ny <= 168) {
            g_p2_opt_row = 1;
            g_p2_speed = (nx < ox + 118) ? SPEED_LOW : ((nx < ox + 158) ? SPEED_MED : SPEED_HI);
            push_sfx(SFX_MENU_TICK); return;
        }
        if (ny >= 180 && ny <= 201) {
            g_opt_row = 2;
            g_game.music_track = (nx < ox + 112) ? MUSIC_FEVER : ((nx < ox + 168) ? MUSIC_CHILL : MUSIC_OFF);
            push_sfx(SFX_MENU_TICK); return;
        }
        if (ny >= 202 && ny <= 222 && nx >= ox + 80 && nx <= ox + 176) {
            g_opt_row = 3; push_sfx(SFX_MENU_TICK); return;
        }
        if (ny < 52 || ny > 224 || nx < ox + 20 || nx > ox + 236) {
            push_sfx(SFX_MENU_START);
            if (g_num_players == 2) {
                g_in_2p_match = true;
                g_2p.start_match(g_game.level, g_game.speed, g_p2_level, g_p2_speed,
                                 g_game.music_track, g_game.audio_style, on_game_sfx);
            } else g_game.start_new_game();
        }
        return;
    }

    if (g_game.state == STATE_PAUSED) {
        g_game.state = g_game.pre_pause_state; push_sfx(SFX_MENU_START);
    } else if (g_game.state == STATE_STAGE_CLEAR && g_game.state_timer >= 20) {
        push_sfx(SFX_MENU_START);
        if (g_game.should_trigger_intermission()) g_game.start_intermission();
        else g_game.start_level(g_game.level < 99 ? g_game.level + 1 : 99);
    } else if (g_game.state == STATE_INTERMISSION && g_game.state_timer >= 30) {
        push_sfx(SFX_MENU_START);
        if (g_game.intermission_stage >= 20) g_game.state = STATE_OPTIONS;
        else g_game.start_level(g_game.level < 99 ? g_game.level + 1 : 99);
    } else if (g_game.state == STATE_GAME_OVER && g_game.state_timer >= 20) {
        push_sfx(SFX_MENU_START);
        g_game.state = STATE_OPTIONS;
    }
}

} // namespace

extern "C" __attribute__((visibility("default")))
int app_main(int argc, char **argv)
{
    (void)argc;
    (void)argv;

    g_api = g3k_elf_get_api();
    if (!g_api) return -1;

    g_running.store(true, std::memory_order_release);
    g_force_full_blit.store(true, std::memory_order_release);
    g_in_2p_match = false;
    g_title_idle_frames = 0;
    g_blackout_frames = 0;
    g_last_scene_key = -1;

    g_dsi_fb = g_api->get_dpi_fb(&g_dsi_fb_sz);
    if (!g_dsi_fb) return -2;

    const size_t fb_bytes = (size_t)NES_NATIVE_W * NES_NATIVE_H * sizeof(uint16_t);
    g_native_fb = (uint16_t *)g_api->alloc_psram(fb_bytes);
    g_prev_fb   = (uint16_t *)g_api->alloc_psram(fb_bytes);
    if (!g_native_fb || !g_prev_fb) {
        if (g_native_fb) g_api->free_mem(g_native_fb);
        if (g_prev_fb)   g_api->free_mem(g_prev_fb);
        return -3;
    }
    std::memset(g_native_fb, 0, fb_bytes);
    std::memset(g_prev_fb, 0xFF, fb_bytes);

    load_save();
    StyleMode saved_audio = g_game.audio_style;
    g_game.init(g_saved_top_score);
    g_game.art_style = STYLE_NES;
    g_game.audio_style = saved_audio;
    g_game.on_sfx = on_game_sfx;

    g_api->pause_lvgl(true);
    g_api->audio_set_pcm_cb(audio_pcm_cb, nullptr);
    g_api->cfg_register(&kCfgProvider);

    uint16_t prev_kb = 0, prev_pad = 0;
    bool prev_touch = false;
    int64_t start_us = 0;
    int64_t frame_num = 0;

    while (g_running.load(std::memory_order_acquire) && !g_api->should_exit()) {
        /* Cooperative app-aware pause for Gadget3000 System Menu (Star / Alt+Z) */
        if (g_api->is_paused && g_api->is_paused()) {
            /* Auto-pause active gameplay cleanly before menu opens */
            if (g_in_2p_match && !g_2p.paused && g_2p.round_winner < 0) {
                g_2p.paused = true;
            } else if (!g_in_2p_match && !g_game.demo_mode &&
                       (g_game.state == STATE_PLAYING || g_game.state == STATE_THROWING ||
                        g_game.state == STATE_CLEARING || g_game.state == STATE_FALLING)) {
                g_game.pre_pause_state = g_game.state;
                g_game.state = STATE_PAUSED;
            }
            bool resumed = g_api->wait_until_resumed();
            if (!resumed || g_api->should_exit()) {
                g_running.store(false, std::memory_order_release);
                break;
            }
            g_brightness = g_api->get_brightness();
            g_volume.store(g_api->audio_get_volume(), std::memory_order_relaxed);
            start_us = 0;
            frame_num = 0;
            std::memset(g_prev_fb, 0xFF, fb_bytes);
            g_force_full_blit.store(true, std::memory_order_release);
            /* Latch currently held buttons so menu close key isn't replayed */
            g3k_elf_gamepad_t pad{}; g_api->input_get_gamepad(&pad);
            g3k_elf_kbd_t kbd{};     g_api->input_get_kbd(&kbd);
            prev_pad = pad.connected ? pad_to_btns(pad.buttons) : 0;
            prev_kb  = 0;
            for (int i = 0; i < 6; ++i) if (kbd.keys[i]) prev_kb |= hid_to_btns(kbd.keys[i]);
            continue;
        }

        /* 1. Keyboard + Gamepad input */
        g3k_elf_kbd_t kbd{};     g_api->input_get_kbd(&kbd);
        g3k_elf_gamepad_t pad{}; g_api->input_get_gamepad(&pad);

        uint16_t kb_held = 0, kb_tap = 0;
        for (int i = 0; i < 6; ++i) if (kbd.keys[i]) kb_held |= hid_to_btns(kbd.keys[i]);
        for (int i = 0; i < kbd.pressed_cnt && i < 8; ++i) if (kbd.pressed[i]) kb_tap |= hid_to_btns(kbd.pressed[i]);
        uint16_t kb_pressed = (kb_held & ~prev_kb) | kb_tap;
        prev_kb = kb_held;

        uint16_t pad_held = pad.connected ? pad_to_btns(pad.buttons) : 0;
        uint16_t pad_pressed = pad_held & ~prev_pad;
        prev_pad = pad_held;

        if (kb_held || kb_pressed || pad_held || pad_pressed) g_api->note_activity();

        bool menu_consumed = handle_menu_keys((uint16_t)(pad_pressed | kb_pressed));

        InputState in, in2;
        if (!menu_consumed) {
            if (g_in_2p_match) {
                merge_btns(in,  pad_held, pad_pressed);
                merge_btns(in2, kb_held,  kb_pressed);
            } else {
                merge_btns(in, pad_held, pad_pressed);
                merge_btns(in, kb_held,  kb_pressed);
            }
        }

        /* 2. Touch input (respects Gadget3000 Touchscreen On/Off automatically) */
        int tx = 0, ty = 0;
        bool touched = g_api->input_get_touch(&tx, &ty);
        if (touched) {
            g_api->note_activity();
            if (!prev_touch) handle_tap(tx, ty);
            int lx = g_rotate_180 ? (1279 - tx) : tx;
            int ly = g_rotate_180 ? (719 - ty)  : ty;
            if (g_in_2p_match && !g_2p.paused && g_2p.round_winner < 0) {
                InputState &target = (lx < 640) ? in : in2;
                int hx = (lx < 640) ? lx : (lx - 640);
                if (ly < 220)      target.hard_drop = true;
                else if (ly > 580) target.down      = true;
                else if (hx < 190) target.left      = true;
                else if (hx < 380) target.right     = true;
                else if (hx < 510) target.rot_ccw   = true;
                else               target.rot_cw    = true;
            } else if (!g_in_2p_match && g_game.state == STATE_PLAYING) {
                if (lx < 420) {
                    if (ly < 360)      in.hard_drop = true;
                    else if (ly > 560) in.down      = true;
                    else if (lx < 210) in.left      = true;
                    else               in.right     = true;
                } else if (lx > 860) {
                    if (ly < 220)       in.pause   = true;
                    else if (lx < 1070) in.rot_ccw = true;
                    else                in.rot_cw  = true;
                }
            }
        }
        prev_touch = touched;

        /* 3. Scene transitions & 60Hz game step */
        int scene_key = g_in_2p_match ? 400
                      : (g_game.state == STATE_TITLE        ? 0
                      : (g_game.state == STATE_OPTIONS      ? 1
                      : (g_game.state == STATE_INTERMISSION ? (300 + g_game.intermission_stage)
                      : (200 + g_game.level + (g_game.demo_mode ? 500 : 0)))));
        if (g_last_scene_key >= 0 && scene_key != g_last_scene_key) g_blackout_frames = 14;
        g_last_scene_key = scene_key;

        if (g_blackout_frames > 0) {
            g_blackout_frames--;
            sync_bgm();
            std::memset(g_native_fb, 0, fb_bytes);
        } else if (g_in_2p_match) {
            g_2p.update(in, in2);
            sync_bgm();
            g_ppu.render_2p(g_native_fb, g_2p);
        } else {
            if (g_game.state == STATE_TITLE) {
                g_title_idle_frames++;
                if (g_title_idle_frames >= 720) {
                    g_title_idle_frames = 0;
                    g_game.start_demo();
                }
            }
            if (g_game.demo_mode) in = g_game.compute_demo_input();
            g_game.update(in);
            if (!g_game.demo_mode && g_game.top_score > g_saved_top_score) {
                g_saved_top_score = g_game.top_score;
                write_save();
            }
            sync_bgm();
            g_ppu.render(g_native_fb, g_game, g_opt_row, g_num_players, g_p2_level, g_p2_speed, g_p2_opt_row);
        }
        present_4x3();

        const int64_t now = g_api->time_us();
        if (start_us == 0) start_us = now;
        frame_num++;
        const int64_t deadline = start_us + (frame_num * 1000000LL) / 60LL;
        const int64_t wait_us  = deadline - g_api->time_us();
        if (wait_us > 1000) {
            g_api->sleep_ms((uint32_t)(wait_us / 1000));
        } else if (wait_us < -50000) {
            start_us = g_api->time_us();
            frame_num = 0;
        }
    }

    g_api->cfg_unregister();
    g_api->audio_set_pcm_cb(nullptr, nullptr);
    g_api->pause_lvgl(false);
    g_api->free_mem(g_native_fb);
    g_api->free_mem(g_prev_fb);
    g_native_fb = nullptr;
    g_prev_fb   = nullptr;
    return 0;
}
