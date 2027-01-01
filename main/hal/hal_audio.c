#include "hal/hal_audio.h"
#include "hal/hal_launcher.h"
#include "hal/hal_power.h"
#include "apps/app_elf.h"
#include "core/sys_state.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "bsp/esp-bsp.h"
#include "esp_codec_dev.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "esp_attr.h"

static const char *TAG = "hal_audio";

#define AUDIO_SR              48000
#define AUDIO_BLOCK_FRAMES    256     /* 5.3 ms DMA-aligned blocks (1024 B stereo 16-bit) */
#define HEADPHONE_DETECT_PIN  IO_EXPANDER_PIN_NUM_7
#define JACK_POLL_MS          50      /* 50 ms offloaded jack poll (never blocks audio_task) */
#define JACK_POLL_ELF_MS      200     /* Relaxed I2C poll cadence while an ELF app streams PCM */
#define SPEAKER_DEBOUNCE_US   100000
#define SPEAKER_IDLE_SLEEP_US 15000000 /* Keep amp warm 15 s during active use; auto-mute when idle -> 0 hiss */
#define AMP_WAKE_SPK_US       110000   /* NS4150B Class-D amp hardware depop/wake-up time (~90-110 ms) */
#define AMP_WAKE_HP_US        35000    /* ES8388 DAC soft-unmute ramp time */
#define MAX_VOICES            4

typedef struct {
    int16_t *samples;
    uint32_t count;
} sfx_clip_t;

typedef struct {
    const int16_t *samples;
    uint32_t       count;
    uint32_t       pos;
} voice_t;

static sfx_clip_t s_clips[HAL_SFX_COUNT];
static QueueHandle_t s_sfx_q = NULL;

static volatile bool s_enabled = true;
static volatile int  s_volume  = 40;
static volatile bool s_hp_plugged = false;
static volatile int  s_jack_state = -1; /* -1=unknown, 0=unplugged, 1=plugged */
static esp_io_expander_handle_t s_exp0 = NULL;
static SemaphoreHandle_t  s_pcm_mtx = NULL;
static hal_audio_pcm_cb_t s_pcm_cb  = NULL;
static void              *s_pcm_ctx = NULL;

#define AHB_RECOVER_MAGIC 0xA4B0C1EAu
static RTC_NOINIT_ATTR uint32_t s_ahb_recover_magic;

/* Offload shared-I2C0 headphone-jack polling to a low-priority task on Core 1 so
 * audio_task (prio 19, Core 0) never blocks on I2C contention with battery/touch. */
static void jack_monitor_task(void *arg)
{
    (void)arg;
    int last = -1;
    while (1) {
        if (hal_power_get_state() == HAL_PWR_SLEEP && !s_pcm_cb && !app_elf_is_running()) {
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }
        if (s_exp0) {
            uint32_t pins = 0;
            if (esp_io_expander_get_level(s_exp0, HEADPHONE_DETECT_PIN, &pins) == ESP_OK) {
                int jstate = ((pins & HEADPHONE_DETECT_PIN) != 0) ? 1 : 0;
                s_hp_plugged = (jstate != 0);
                s_jack_state = jstate;
                if (jstate != last) {
                    last = jstate;
                    if (s_sfx_q) {
                        hal_sfx_t dummy = HAL_SFX_COUNT;
                        xQueueSend(s_sfx_q, &dummy, 0);
                    }
                }
            }
        }
        vTaskDelay(pdMS_TO_TICKS((s_pcm_cb || app_elf_is_running()) ? JACK_POLL_ELF_MS : JACK_POLL_MS));
    }
}

/* Map 0..100 UI volume cleanly to ES8388 hardware volume (low noise floor at modest levels) */
static int map_es8388_vol(int pct)
{
    if (pct <= 0) return 0;
    if (pct > 100) pct = 100;
    /* 1..100% -> 24..82 on ES8388 (avoids analog hiss & harsh clipping at top) */
    return 24 + (pct * 58) / 100;
}

/* Map 0..100 UI volume to fine PCM amplitude scale (0..256) */
static int map_pcm_scale(int pct)
{
    if (pct <= 0) return 0;
    if (pct > 100) pct = 100;
    /* Smooth perceptual taper */
    return 48 + (pct * 208) / 100;
}

/* Helper: write one flat-top Nokia-style piezo "du" tone segment (smooth cosine attack/release) */
static void write_nokia_tone(int16_t *dst, uint32_t offset, uint32_t len, float freq_hz, float amp)
{
    const float two_pi = 6.28318530718f;
    const float pi     = 3.14159265359f;
    uint32_t atk = (AUDIO_SR * 25) / 10000; /* 2.5 ms cosine attack (zero click) */
    uint32_t rel = (AUDIO_SR * 40) / 10000; /* 4.0 ms cosine release (zero pop) */
    if (atk + rel > len) {
        atk = len / 3;
        rel = len / 3;
    }
    for (uint32_t i = 0; i < len; i++) {
        float t = (float)i / AUDIO_SR;
        float env = 1.0f;
        if (i < atk) {
            env = 0.5f * (1.0f - cosf(pi * (float)i / (float)atk));
        } else if (i >= len - rel) {
            env = 0.5f * (1.0f - cosf(pi * (float)(len - 1 - i) / (float)rel));
        }
        /* Fundamental + subtle 3rd harmonic for classic rounded Nokia piezo warmth */
        float wt = two_pi * freq_hz * t;
        float s  = 0.88f * sinf(wt) + 0.12f * sinf(3.0f * wt);
        dst[offset + i] = (int16_t)(s * env * amp);
    }
}

static void synth_ui_clips(void)
{
    const float two_pi = 6.28318530718f;

    /* 1. HAL_SFX_NAV: 38 ms classic Nokia keypad "du" (1120 Hz flat-top piezo beep) */
    {
        uint32_t n = (AUDIO_SR * 38) / 1000;
        int16_t *b = heap_caps_calloc(n, sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (b) {
            write_nokia_tone(b, 0, n, 1120.0f, 12500.0f);
            s_clips[HAL_SFX_NAV] = (sfx_clip_t){ .samples = b, .count = n };
        }
    }

    /* 2. HAL_SFX_CONFIRM: classic Nokia crisp ascending two-tone "du-di" (1120 Hz -> 1495 Hz) */
    {
        uint32_t n1  = (AUDIO_SR * 26) / 1000;
        uint32_t gap = (AUDIO_SR * 6)  / 1000;
        uint32_t n2  = (AUDIO_SR * 34) / 1000;
        uint32_t n   = n1 + gap + n2;
        int16_t *b = heap_caps_calloc(n, sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (b) {
            write_nokia_tone(b, 0,        n1, 1120.0f, 12500.0f);
            write_nokia_tone(b, n1 + gap, n2, 1495.0f, 13000.0f);
            s_clips[HAL_SFX_CONFIRM] = (sfx_clip_t){ .samples = b, .count = n };
        }
    }

    /* 3. HAL_SFX_BACK: 38 ms warm lower Nokia "du" (780 Hz) */
    {
        uint32_t n = (AUDIO_SR * 38) / 1000;
        int16_t *b = heap_caps_calloc(n, sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (b) {
            write_nokia_tone(b, 0, n, 780.0f, 12000.0f);
            s_clips[HAL_SFX_BACK] = (sfx_clip_t){ .samples = b, .count = n };
        }
    }

    /* 4. HAL_SFX_MENU: 32 ms crisp higher Nokia "di" (1360 Hz) */
    {
        uint32_t n = (AUDIO_SR * 32) / 1000;
        int16_t *b = heap_caps_calloc(n, sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (b) {
            write_nokia_tone(b, 0, n, 1360.0f, 12500.0f);
            s_clips[HAL_SFX_MENU] = (sfx_clip_t){ .samples = b, .count = n };
        }
    }

    /* 5. HAL_SFX_SHUTTER: 40 ms crisp two-stage mechanical shutter click */
    {
        uint32_t n = (AUDIO_SR * 40) / 1000;
        int16_t *b = heap_caps_malloc(n * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (b) {
            uint32_t rng = 0x13579BDFu;
            float lp = 0.0f;
            for (uint32_t i = 0; i < n; i++) {
                rng = rng * 1664525u + 1013904223u;
                float noise = ((float)(int32_t)(rng >> 16) / 32768.0f) - 0.5f;
                lp = lp * 0.65f + noise * 0.35f;
                float t_ms = (float)i * 1000.0f / AUDIO_SR;
                float env = 0.0f;
                if (t_ms < 8.0f) {
                    env = expf(-t_ms * 0.65f);
                } else if (t_ms >= 14.0f && t_ms < 26.0f) {
                    env = 0.65f * expf(-(t_ms - 14.0f) * 0.55f);
                }
                float click = lp * 1.4f + 0.35f * sinf(two_pi * 1800.0f * (t_ms / 1000.0f));
                int32_t v = (int32_t)(click * env * 16000.0f);
                if (v > 28000) v = 28000;
                if (v < -28000) v = -28000;
                b[i] = (int16_t)v;
            }
            s_clips[HAL_SFX_SHUTTER] = (sfx_clip_t){ .samples = b, .count = n };
        }
    }

    /* 6. HAL_SFX_ERROR: classic Nokia low double "du-du" (440 Hz -> 350 Hz) */
    {
        uint32_t n1  = (AUDIO_SR * 42) / 1000;
        uint32_t gap = (AUDIO_SR * 22) / 1000;
        uint32_t n2  = (AUDIO_SR * 56) / 1000;
        uint32_t n   = n1 + gap + n2;
        int16_t *b = heap_caps_calloc(n, sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (b) {
            write_nokia_tone(b, 0,        n1, 440.0f, 13500.0f);
            write_nokia_tone(b, n1 + gap, n2, 350.0f, 13500.0f);
            s_clips[HAL_SFX_ERROR] = (sfx_clip_t){ .samples = b, .count = n };
        }
    }
}

static void publish_clip(hal_sfx_t idx, int16_t *samples, uint32_t count)
{
    s_clips[idx].count = count;
    __sync_synchronize();
    s_clips[idx].samples = samples;
}

static void synth_alarm_clips_task(void *arg)
{
    (void)arg;
    const float two_pi = 6.28318530718f;

    /* 7. HAL_SFX_ALARM_CHIME: warm ascending C5-E5-G5-C6 chime with gentle bell decay (~820ms) */
    {
        static const float notes[4] = { 523.25f, 659.25f, 783.99f, 1046.50f };
        uint32_t step = (AUDIO_SR * 145) / 1000;
        uint32_t tail = (AUDIO_SR * 380) / 1000;
        uint32_t n = step * 3 + tail;
        int16_t *b = heap_caps_calloc(n, sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (b) {
            for (int k = 0; k < 4; k++) {
                uint32_t start = (uint32_t)k * step;
                uint32_t dur   = (k == 3) ? tail : ((AUDIO_SR * 260) / 1000);
                uint32_t atk   = (AUDIO_SR * 6) / 1000;
                for (uint32_t i = 0; i < dur && (start + i) < n; i++) {
                    float t = (float)i / AUDIO_SR;
                    float env = expf(-t * (k == 3 ? 7.5f : 11.0f));
                    if (i < atk) env *= (float)i / (float)atk;
                    float wt = two_pi * notes[k] * t;
                    float s = 0.78f * sinf(wt) + 0.18f * sinf(2.0f * wt) + 0.04f * sinf(3.0f * wt);
                    int32_t v = (int32_t)b[start + i] + (int32_t)(s * env * 14500.0f);
                    if (v > 30000) v = 30000;
                    if (v < -30000) v = -30000;
                    b[start + i] = (int16_t)v;
                }
            }
            publish_clip(HAL_SFX_ALARM_CHIME, b, n);
        }
    }

    /* 8. HAL_SFX_ALARM_BEEP: crisp digital triple-beep (1568 Hz x3, ~560ms) */
    {
        uint32_t on  = (AUDIO_SR * 110) / 1000;
        uint32_t gap = (AUDIO_SR * 80)  / 1000;
        uint32_t n   = on * 3 + gap * 2;
        int16_t *b = heap_caps_calloc(n, sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (b) {
            for (int k = 0; k < 3; k++) {
                write_nokia_tone(b, (uint32_t)k * (on + gap), on, 1568.0f, 16000.0f);
            }
            publish_clip(HAL_SFX_ALARM_BEEP, b, n);
        }
    }

    /* 9. HAL_SFX_ALARM_BELL: resonant double metallic bell strike (~880ms) */
    {
        uint32_t strike2 = (AUDIO_SR * 340) / 1000;
        uint32_t dur     = (AUDIO_SR * 540) / 1000;
        uint32_t n       = strike2 + dur;
        int16_t *b = heap_caps_calloc(n, sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (b) {
            uint32_t atk = (AUDIO_SR * 3) / 1000;
            for (int k = 0; k < 2; k++) {
                uint32_t start = (k == 0) ? 0 : strike2;
                uint32_t len   = (k == 0) ? ((AUDIO_SR * 360) / 1000) : dur;
                for (uint32_t i = 0; i < len && (start + i) < n; i++) {
                    float t = (float)i / AUDIO_SR;
                    float env = expf(-t * 7.2f);
                    if (i < atk) env *= (float)i / (float)atk;
                    float s = 0.62f * sinf(two_pi * 1046.5f * t)
                            + 0.25f * sinf(two_pi * 2093.0f * t) * expf(-t * 5.0f)
                            + 0.13f * sinf(two_pi * 2960.0f * t) * expf(-t * 10.0f);
                    int32_t v = (int32_t)b[start + i] + (int32_t)(s * env * 17500.0f);
                    if (v > 30000) v = 30000;
                    if (v < -30000) v = -30000;
                    b[start + i] = (int16_t)v;
                }
            }
            publish_clip(HAL_SFX_ALARM_BELL, b, n);
        }
    }

    /* 10. HAL_SFX_ALARM_PULSE: rising urgency pulse (880 -> 1320 -> 1760 Hz, ~560ms) */
    {
        static const float freqs[3] = { 880.0f, 1320.0f, 1760.0f };
        uint32_t on  = (AUDIO_SR * 130) / 1000;
        uint32_t gap = (AUDIO_SR * 65)  / 1000;
        uint32_t n   = on * 3 + gap * 2;
        int16_t *b = heap_caps_calloc(n, sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (b) {
            for (int k = 0; k < 3; k++) {
                write_nokia_tone(b, (uint32_t)k * (on + gap), on, freqs[k], 16500.0f);
            }
            publish_clip(HAL_SFX_ALARM_PULSE, b, n);
        }
    }

    /* 11. HAL_SFX_PHASE_WORK: ascending 2-note chime (660 -> 880 Hz) */
    {
        uint32_t n1 = (AUDIO_SR * 85) / 1000;
        uint32_t gap = (AUDIO_SR * 30) / 1000;
        uint32_t n2 = (AUDIO_SR * 130) / 1000;
        uint32_t n = n1 + gap + n2;
        int16_t *b = heap_caps_calloc(n, sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (b) {
            write_nokia_tone(b, 0,        n1, 660.0f, 13500.0f);
            write_nokia_tone(b, n1 + gap, n2, 880.0f, 14500.0f);
            publish_clip(HAL_SFX_PHASE_WORK, b, n);
        }
    }

    /* 12. HAL_SFX_PHASE_REST: descending 2-note chime (880 -> 660 Hz) */
    {
        uint32_t n1 = (AUDIO_SR * 85) / 1000;
        uint32_t gap = (AUDIO_SR * 30) / 1000;
        uint32_t n2 = (AUDIO_SR * 140) / 1000;
        uint32_t n = n1 + gap + n2;
        int16_t *b = heap_caps_calloc(n, sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (b) {
            write_nokia_tone(b, 0,        n1, 880.0f, 13500.0f);
            write_nokia_tone(b, n1 + gap, n2, 660.0f, 13500.0f);
            publish_clip(HAL_SFX_PHASE_REST, b, n);
        }
    }

    /* 13. HAL_SFX_TICK: 35 ms 880 Hz 3-2-1 warning tick */
    {
        uint32_t n = (AUDIO_SR * 35) / 1000;
        int16_t *b = heap_caps_calloc(n, sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (b) {
            write_nokia_tone(b, 0, n, 880.0f, 11500.0f);
            publish_clip(HAL_SFX_TICK, b, n);
        }
    }

    vTaskDelete(NULL);
}

static void audio_task(void *arg)
{
    (void)arg;

    /* Pre-initialize I2S in true 48 kHz 16-bit Philips STEREO before bsp_audio_codec_speaker_init()
     * so full-duplex TX & RX never suffer BSP default MONO->STEREO slot/clock mismatch noise. */
    i2s_std_config_t stereo_cfg = {
        .clk_cfg  = I2S_STD_CLK_DEFAULT_CONFIG(AUDIO_SR),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = BSP_I2S_MCLK,
            .bclk = BSP_I2S_SCLK,
            .ws   = BSP_I2S_LCLK,
            .dout = BSP_I2S_DOUT,
            .din  = BSP_I2S_DSIN,
            .invert_flags = { false, false, false },
        },
    };
    bsp_audio_init(&stereo_cfg);

    esp_codec_dev_handle_t codec = bsp_audio_codec_speaker_init();
    if (!codec) {
        ESP_LOGW(TAG, "ES8388 codec init failed");
        vTaskDelete(NULL);
        return;
    }

    /* Immediately mute Class-D speaker amp before first PCM write (prevents boot pop / hiss) */
    bsp_feature_enable(BSP_FEATURE_SPEAKER, false);

    esp_codec_dev_sample_info_t fmt = {
        .sample_rate = AUDIO_SR,
        .channel = 2,
        .bits_per_sample = 16,
    };
    if (esp_codec_dev_open(codec, &fmt) != ESP_CODEC_DEV_OK) {
        ESP_LOGE(TAG, "Codec open failed");
        vTaskDelete(NULL);
        return;
    }

    esp_io_expander_handle_t exp0 = bsp_io_expander_init();
    if (exp0) {
        esp_io_expander_set_dir(exp0, HEADPHONE_DETECT_PIN, IO_EXPANDER_INPUT);
        esp_io_expander_set_pullupdown(exp0, HEADPHONE_DETECT_PIN, IO_EXPANDER_PULL_NONE);
        uint32_t pins = 0;
        if (esp_io_expander_get_level(exp0, HEADPHONE_DETECT_PIN, &pins) == ESP_OK) {
            int jstate = ((pins & HEADPHONE_DETECT_PIN) != 0) ? 1 : 0;
            s_hp_plugged = (jstate != 0);
            s_jack_state = jstate;
        }
        s_exp0 = exp0;
        xTaskCreatePinnedToCore(jack_monitor_task, "g3k_jack", 3072, NULL, 2, NULL, 1);
    }

    int applied_vol = -1;
    bool codec_muted = false;
    int speaker_on = 0; /* 0 = off, 1 = on */
    int last_jack = -1;
    int64_t unplugged_since = 0;
    int64_t jack_mute_until = 0;
    int64_t last_active_us  = 0;
    int64_t amp_ready_us    = 0;
    bool    need_tail_zero  = false;

    voice_t voices[MAX_VOICES];
    memset(voices, 0, sizeof(voices));
    int16_t out[AUDIO_BLOCK_FRAMES * 2];
    memset(out, 0, sizeof(out));

    /* Start muted with zeroed DMA buffers until a sound plays.
     * Also serves as a hardware liveness check: if a prior SW_CPU_RESET left ESP32-P4's
     * HP AHB-to-AXI bus bridge wedged (stalling both I2S AHB_PDMA and SDMMC), trigger a
     * one-shot full LP_WDT digital system reset to clear the bus matrix cleanly. */
    esp_codec_dev_set_out_mute(codec, true);
    codec_muted = true;
    int boot_wrc = ESP_CODEC_DEV_OK;
    for (int k = 0; k < 2; k++) {
        boot_wrc = esp_codec_dev_write(codec, out, sizeof(out));
        if (boot_wrc != ESP_CODEC_DEV_OK) break;
    }
    if (boot_wrc != ESP_CODEC_DEV_OK) {
        if (s_ahb_recover_magic != AHB_RECOVER_MAGIC) {
            s_ahb_recover_magic = AHB_RECOVER_MAGIC;
            ESP_LOGW(TAG, "I2S1 AHB DMA stalled (rc=%d) — forcing full HP system reset to clear bus deadlock", boot_wrc);
            hal_system_restart(false);
        } else {
            ESP_LOGE(TAG, "I2S1 AHB DMA still stalled after recovery reset (rc=%d)", boot_wrc);
        }
    } else {
        s_ahb_recover_magic = 0;
    }

    ESP_LOGI(TAG, "Tab5 ES8388 UI audio ready (48kHz stereo, prio 19 + offloaded jack poll)");

    while (1) {
        int64_t now = esp_timer_get_time();

        /* 1. React to 3.5 mm headphone jack state changes (polled off-thread via g3k_jack) */
        int jstate = s_jack_state;
        if (jstate >= 0 && jstate != last_jack) {
            last_jack = jstate;
            bool plugged = (jstate != 0);
            ESP_LOGI(TAG, "3.5mm jack %s", plugged ? "plugged in" : "unplugged");
            if (plugged) {
                unplugged_since = 0;
                /* Cut speaker amp BEFORE muting DAC to avoid pop */
                if (exp0 && speaker_on) {
                    esp_io_expander_set_level(exp0, BSP_SPEAKER_EN, 0);
                    speaker_on = 0;
                    esp_codec_dev_set_out_mute(codec, true);
                    codec_muted = true;
                    jack_mute_until = now + SPEAKER_DEBOUNCE_US;
                }
            } else {
                unplugged_since = now;
            }
        }

        /* 2. Dequeue incoming UI sound requests (monophonic buzzer retrigger -> zero phase beating) */
        hal_sfx_t req;
        while (xQueueReceive(s_sfx_q, &req, 0) == pdTRUE) {
            if ((int)req == (int)HAL_SFX_COUNT + 1) {
                /* Immediate silence command (e.g. alarm dismissed) */
                for (int v = 0; v < MAX_VOICES; v++) {
                    voices[v].pos = voices[v].count;
                }
                continue;
            }
            if (req >= HAL_SFX_COUNT || !s_clips[req].samples) continue;
            bool is_alarm_sfx = (req >= HAL_SFX_ALARM_CHIME);
            if (s_volume <= 0) continue;
            if (!is_alarm_sfx && !s_enabled) continue;
            for (int v = 1; v < MAX_VOICES; v++) {
                voices[v].pos = voices[v].count;
            }
            voices[0].samples = s_clips[req].samples;
            voices[0].count   = s_clips[req].count;
            voices[0].pos     = 0;
            last_active_us = now;
        }

        /* 3. Determine active voices & hardware mute / amp state */
        bool any_active = false;
        for (int v = 0; v < MAX_VOICES; v++) {
            if (voices[v].pos < voices[v].count) { any_active = true; break; }
        }
        bool has_pcm = (s_pcm_cb != NULL);
        if (any_active || has_pcm) last_active_us = now;

        bool sleeping = (hal_power_get_state() == HAL_PWR_SLEEP) && !any_active && !has_pcm;
        bool audio_allowed = (has_pcm || any_active || s_enabled) && (s_volume > 0);
        bool keep_awake = !sleeping && audio_allowed &&
                          (any_active || has_pcm || (last_active_us > 0 && (now - last_active_us) < SPEAKER_IDLE_SLEEP_US));

        /* Update ES8388 hardware volume when changed */
        int target_vol = audio_allowed ? map_es8388_vol(s_volume) : 0;
        if (target_vol != applied_vol) {
            if (esp_codec_dev_set_out_vol(codec, target_vol) == ESP_CODEC_DEV_OK) {
                applied_vol = target_vol;
            }
        }

        bool can_speaker = keep_awake && !s_hp_plugged &&
                           (unplugged_since == 0 || (now - unplugged_since) >= SPEAKER_DEBOUNCE_US);
        int want_speaker = can_speaker ? 1 : 0;
        bool want_mute   = !keep_awake || (jack_mute_until && now < jack_mute_until);
        if (jack_mute_until && now >= jack_mute_until) jack_mute_until = 0;

        /* Clean wake sequence: unmute DAC -> power ON speaker amp -> wait real hardware
         * depop/wake-up time BEFORE writing clip samples (otherwise short 12ms clicks get
         * swallowed while NS4150B / ES8388 are still unmuting!).
         * Clean sleep sequence: power OFF speaker amp -> wait 5ms -> mute DAC. */
        if (want_mute && !codec_muted) {
            if (exp0 && speaker_on) {
                esp_io_expander_set_level(exp0, BSP_SPEAKER_EN, 0);
                speaker_on = 0;
                vTaskDelay(pdMS_TO_TICKS(5));
            }
            if (esp_codec_dev_set_out_mute(codec, true) == ESP_CODEC_DEV_OK) {
                codec_muted = true;
            }
            amp_ready_us = 0;
        } else if (!want_mute && codec_muted) {
            if (esp_codec_dev_set_out_mute(codec, false) == ESP_CODEC_DEV_OK) {
                codec_muted = false;
            }
            int64_t wake_lead = AMP_WAKE_HP_US;
            if (exp0 && want_speaker && !speaker_on) {
                esp_io_expander_set_level(exp0, BSP_SPEAKER_EN, 1);
                speaker_on = 1;
                wake_lead = AMP_WAKE_SPK_US;
            }
            amp_ready_us = esp_timer_get_time() + wake_lead;
        } else if (exp0 && want_speaker != speaker_on) {
            esp_io_expander_set_level(exp0, BSP_SPEAKER_EN, want_speaker);
            speaker_on = want_speaker;
            if (want_speaker) {
                amp_ready_us = esp_timer_get_time() + AMP_WAKE_SPK_US;
            }
        }

        /* 4. Prime I2S with clean silence while NS4150B amp & ES8388 DAC soft-unmute complete,
         *    so the very first 38 ms keypad beep is never swallowed or clipped at the front. */
        now = esp_timer_get_time();
        if ((any_active || has_pcm) && !want_mute && amp_ready_us > now) {
            memset(out, 0, sizeof(out));
            esp_codec_dev_write(codec, out, sizeof(out));
            need_tail_zero = false;
            continue;
        }

        /* 5. Mix active PCM stream or UI voices; when idle, let I2S auto_clear output pure silence */
        if (has_pcm && !want_mute) {
            memset(out, 0, sizeof(out));
            if (s_pcm_mtx && xSemaphoreTake(s_pcm_mtx, pdMS_TO_TICKS(20)) == pdTRUE) {
                if (s_pcm_cb) {
                    s_pcm_cb(out, AUDIO_BLOCK_FRAMES, AUDIO_SR, s_pcm_ctx);
                }
                xSemaphoreGive(s_pcm_mtx);
            }
            esp_codec_dev_write(codec, out, sizeof(out));
            need_tail_zero = true;
        } else if (any_active && !want_mute) {
            int scale = map_pcm_scale(s_volume);
            for (int i = 0; i < AUDIO_BLOCK_FRAMES; i++) {
                int32_t acc = 0;
                for (int v = 0; v < MAX_VOICES; v++) {
                    if (voices[v].pos < voices[v].count) {
                        acc += voices[v].samples[voices[v].pos++];
                    }
                }
                acc = (acc * scale) >> 8;
                if (acc > 32767) acc = 32767;
                if (acc < -32768) acc = -32768;
                out[i * 2]     = (int16_t)acc;
                out[i * 2 + 1] = (int16_t)acc;
            }
            esp_codec_dev_write(codec, out, sizeof(out));
            need_tail_zero = true;
        } else if (need_tail_zero) {
            /* Flush 1 clean zero block after the final sample so waveform returns to 0 */
            memset(out, 0, sizeof(out));
            esp_codec_dev_write(codec, out, sizeof(out));
            need_tail_zero = false;
        } else {
            /* Block directly on the SFX queue (250 ms while sleeping, 25 ms awake) ->
             * wakes in <0.05 ms on keypress instead of polling rapidly! */
            uint32_t wait_ms = (sleeping && codec_muted) ? 250 : 25;
            if (xQueueReceive(s_sfx_q, &req, pdMS_TO_TICKS(wait_ms)) == pdTRUE) {
                xQueueSendToFront(s_sfx_q, &req, 0);
            }
        }
    }
}

esp_err_t hal_audio_init(void)
{
    g3k_state_lock();
    s_enabled = g3k_state_get()->settings.sound_enabled;
    s_volume  = g3k_state_get()->settings.sound_volume;
    g3k_state_unlock();

    synth_ui_clips();
    xTaskCreatePinnedToCore(synth_alarm_clips_task, "g3k_sfx_gen", 4096, NULL, 2, NULL, 1);
    s_pcm_mtx = xSemaphoreCreateMutex();
    s_sfx_q = xQueueCreate(16, sizeof(hal_sfx_t));
    if (!s_sfx_q) return ESP_ERR_NO_MEM;

    /* Priority 19 on Core 0: above lwIP (18), TinyUSB (10), kbd (6), ELF (5), bat (3)
     * so 30 ms low-latency I2S DMA never underruns during ELF game audio streaming. */
    if (xTaskCreatePinnedToCore(audio_task, "g3k_audio", 6144, NULL, 19, NULL, 0) != pdPASS) {
        return ESP_FAIL;
    }
    return ESP_OK;
}

void hal_audio_play(hal_sfx_t sfx)
{
    if (!s_sfx_q || !s_enabled || s_volume <= 0) return;
    if (sfx >= HAL_SFX_COUNT) return;
    xQueueSend(s_sfx_q, &sfx, 0);
}

void hal_audio_play_alarm(hal_sfx_t sfx)
{
    if (!s_sfx_q || s_volume <= 0) return;
    if (sfx >= HAL_SFX_COUNT) return;
    xQueueSend(s_sfx_q, &sfx, 0);
}

void hal_audio_stop_sfx(void)
{
    if (!s_sfx_q) return;
    hal_sfx_t cmd = (hal_sfx_t)((int)HAL_SFX_COUNT + 1);
    xQueueSendToFront(s_sfx_q, &cmd, 0);
}

void hal_audio_apply_settings(bool enabled, int volume_pct)
{
    if (volume_pct < 0) volume_pct = 0;
    if (volume_pct > 100) volume_pct = 100;
    s_enabled = enabled;
    s_volume  = volume_pct;
}

int hal_audio_get_volume(void)
{
    return s_volume;
}

bool hal_audio_headphones_connected(void)
{
    return s_hp_plugged;
}

void hal_audio_set_pcm_cb(hal_audio_pcm_cb_t cb, void *ctx)
{
    if (!s_pcm_mtx) s_pcm_mtx = xSemaphoreCreateMutex();
    if (s_pcm_mtx) xSemaphoreTake(s_pcm_mtx, portMAX_DELAY);
    s_pcm_cb  = cb;
    s_pcm_ctx = ctx;
    if (s_pcm_mtx) xSemaphoreGive(s_pcm_mtx);
    /* Wake audio_task immediately if sleeping on s_sfx_q */
    if (cb && s_sfx_q) {
        hal_sfx_t dummy = HAL_SFX_COUNT;
        xQueueSend(s_sfx_q, &dummy, 0);
    }
}
