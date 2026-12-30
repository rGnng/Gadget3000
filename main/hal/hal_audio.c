#include "hal/hal_audio.h"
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

static const char *TAG = "hal_audio";

#define AUDIO_SR              48000
#define AUDIO_BLOCK_FRAMES    256     /* 5.3 ms DMA-aligned blocks (1024 B stereo 16-bit) */
#define HEADPHONE_DETECT_PIN  IO_EXPANDER_PIN_NUM_7
#define JACK_POLL_MS          50      /* 50 ms offloaded jack poll (never blocks audio_task) */
#define JACK_POLL_ELF_MS      200     /* Relaxed I2C poll cadence while an ELF app streams PCM */
#define SPEAKER_DEBOUNCE_US   100000
#define SPEAKER_IDLE_SLEEP_US 3000000 /* Auto-mute Class-D amp 3.0 s after last click -> 0 hiss */
#define AMP_WAKE_SPK_US       45000   /* NS4150B Class-D amp hardware depop/wake-up time */
#define AMP_WAKE_HP_US        20000   /* ES8388 DAC soft-unmute ramp time */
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

/* Offload shared-I2C0 headphone-jack polling to a low-priority task on Core 1 so
 * audio_task (prio 19, Core 0) never blocks on I2C contention with battery/touch. */
static void jack_monitor_task(void *arg)
{
    (void)arg;
    int last = -1;
    while (1) {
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

static void synth_all_clips(void)
{
    const float two_pi = 6.28318530718f;

    /* 1. HAL_SFX_NAV: 12 ms crisp mechanical wood/glass tick */
    {
        uint32_t n = (AUDIO_SR * 12) / 1000;
        int16_t *b = heap_caps_malloc(n * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (b) {
            for (uint32_t i = 0; i < n; i++) {
                float t = (float)i / AUDIO_SR;
                float env = expf(-t * 420.0f);
                if (i < 24) env *= (float)i / 24.0f;
                float s = 0.65f * sinf(two_pi * 1450.0f * t) + 0.35f * sinf(two_pi * 2900.0f * t);
                b[i] = (int16_t)(s * env * 13500.0f);
            }
            s_clips[HAL_SFX_NAV] = (sfx_clip_t){ .samples = b, .count = n };
        }
    }

    /* 2. HAL_SFX_CONFIRM: 34 ms crisp ascending two-tone chime */
    {
        uint32_t n = (AUDIO_SR * 34) / 1000;
        int16_t *b = heap_caps_malloc(n * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (b) {
            uint32_t split = n / 2;
            for (uint32_t i = 0; i < n; i++) {
                float t = (float)i / AUDIO_SR;
                float freq = (i < split) ? 980.0f : 1470.0f;
                float lt = (i < split) ? t : (float)(i - split) / AUDIO_SR;
                float env = expf(-lt * 130.0f);
                if (i < 48) env *= (float)i / 48.0f;
                if (n - 1 - i < 96) env *= (float)(n - 1 - i) / 96.0f;
                float s = sinf(two_pi * freq * t);
                b[i] = (int16_t)(s * env * 15000.0f);
            }
            s_clips[HAL_SFX_CONFIRM] = (sfx_clip_t){ .samples = b, .count = n };
        }
    }

    /* 3. HAL_SFX_BACK: 26 ms soft descending tick */
    {
        uint32_t n = (AUDIO_SR * 26) / 1000;
        int16_t *b = heap_caps_malloc(n * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (b) {
            float phase = 0.0f;
            for (uint32_t i = 0; i < n; i++) {
                float frac = (float)i / (float)n;
                float freq = 820.0f - 280.0f * frac;
                phase += two_pi * freq / AUDIO_SR;
                float env = expf(-frac * 3.8f);
                if (i < 40) env *= (float)i / 40.0f;
                if (n - 1 - i < 80) env *= (float)(n - 1 - i) / 80.0f;
                b[i] = (int16_t)(sinf(phase) * env * 13500.0f);
            }
            s_clips[HAL_SFX_BACK] = (sfx_clip_t){ .samples = b, .count = n };
        }
    }

    /* 4. HAL_SFX_MENU: 18 ms clean ping */
    {
        uint32_t n = (AUDIO_SR * 18) / 1000;
        int16_t *b = heap_caps_malloc(n * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (b) {
            for (uint32_t i = 0; i < n; i++) {
                float t = (float)i / AUDIO_SR;
                float env = expf(-t * 240.0f);
                if (i < 32) env *= (float)i / 32.0f;
                b[i] = (int16_t)(sinf(two_pi * 1180.0f * t) * env * 14000.0f);
            }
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

    /* 6. HAL_SFX_ERROR: 52 ms muted low double-thud */
    {
        uint32_t n = (AUDIO_SR * 52) / 1000;
        int16_t *b = heap_caps_malloc(n * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (b) {
            for (uint32_t i = 0; i < n; i++) {
                float t_ms = (float)i * 1000.0f / AUDIO_SR;
                float env = 0.0f;
                if (t_ms < 18.0f) env = expf(-t_ms * 0.18f);
                else if (t_ms >= 26.0f) env = 0.85f * expf(-(t_ms - 26.0f) * 0.18f);
                if (i < 48) env *= (float)i / 48.0f;
                if (n - 1 - i < 80) env *= (float)(n - 1 - i) / 80.0f;
                b[i] = (int16_t)(sinf(two_pi * 240.0f * (t_ms / 1000.0f)) * env * 14500.0f);
            }
            s_clips[HAL_SFX_ERROR] = (sfx_clip_t){ .samples = b, .count = n };
        }
    }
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

    /* Start muted with zeroed DMA buffers until a sound plays */
    esp_codec_dev_set_out_mute(codec, true);
    codec_muted = true;
    for (int k = 0; k < 2; k++) {
        esp_codec_dev_write(codec, out, sizeof(out));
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

        /* 2. Dequeue incoming UI sound requests */
        hal_sfx_t req;
        while (xQueueReceive(s_sfx_q, &req, 0) == pdTRUE) {
            if (!s_enabled || s_volume <= 0) continue;
            if (req >= HAL_SFX_COUNT || !s_clips[req].samples) continue;
            int slot = -1;
            int oldest_slot = 0;
            uint32_t oldest_pos = 0;
            for (int v = 0; v < MAX_VOICES; v++) {
                if (voices[v].pos >= voices[v].count) {
                    slot = v;
                    break;
                }
                if (voices[v].pos >= oldest_pos) {
                    oldest_pos  = voices[v].pos;
                    oldest_slot = v;
                }
            }
            if (slot < 0) slot = oldest_slot;
            voices[slot].samples = s_clips[req].samples;
            voices[slot].count   = s_clips[req].count;
            voices[slot].pos     = 0;
            last_active_us = now;
        }

        /* 3. Determine active voices & hardware mute / amp state */
        bool any_active = false;
        for (int v = 0; v < MAX_VOICES; v++) {
            if (voices[v].pos < voices[v].count) { any_active = true; break; }
        }
        bool has_pcm = (s_pcm_cb != NULL);
        if (any_active || has_pcm) last_active_us = now;

        bool audio_allowed = (has_pcm || s_enabled) && (s_volume > 0);
        bool keep_awake = audio_allowed && (any_active || has_pcm || (last_active_us > 0 && (now - last_active_us) < SPEAKER_IDLE_SLEEP_US));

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

        /* 4. Hold clip playback until amp/DAC hardware wake-up completes (I2S auto_clear
         * continuously clocks pure digital 0x0000 zeros during this wait -> zero pop). */
        now = esp_timer_get_time();
        if ((any_active || has_pcm) && !want_mute && amp_ready_us > now) {
            int64_t rem_us = amp_ready_us - now;
            TickType_t wait_ticks = pdMS_TO_TICKS((rem_us + 999) / 1000);
            if (wait_ticks < 1) wait_ticks = 1;
            if (wait_ticks > pdMS_TO_TICKS(10)) wait_ticks = pdMS_TO_TICKS(10);
            /* Use queue wait so any additional clicks arriving during wake-up are never delayed */
            if (xQueueReceive(s_sfx_q, &req, wait_ticks) == pdTRUE) {
                xQueueSendToFront(s_sfx_q, &req, 0);
            }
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
            /* Block directly on the SFX queue (25 ms timeout for jack poll & 3s idle sleep) ->
             * wakes in <0.05 ms on keypress instead of polling with vTaskDelay(15)! */
            if (xQueueReceive(s_sfx_q, &req, pdMS_TO_TICKS(25)) == pdTRUE) {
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

    synth_all_clips();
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
