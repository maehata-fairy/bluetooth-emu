#include "tts.h"

#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"

#include "awa/awa_glue.h"
#include "tts_dsp.h"

static const char *TAG = "TTS";

extern const uint8_t voice_model_start[] asm("_binary_awa_voice_2kb_k2fn_start");
extern const uint8_t voice_model_end[] asm("_binary_awa_voice_2kb_k2fn_end");
extern const uint8_t g2p_model_start[] asm("_binary_awa_g2p_5kb_ag2u_start");
extern const uint8_t g2p_model_end[] asm("_binary_awa_g2p_5kb_ag2u_end");

#define TTS_STACK 16384
/* Queue towards SCO: 0.75 s at 16 kHz. Synthesis runs about twice as fast as playback but
   produces nothing for the first ~0.4 s of each piece, so the queue has to bridge that. */
#define TTS_BUF_BYTES 24000
#define TTS_START_MS 100            /* queued audio needed before (re)starting playback */
#define TTS_HEAP_RESERVE 36000      /* left for Bluetooth while synthesizing */
#define TTS_BYTES_PER_KANA 4800     /* measured: ~313 B per 10.7 ms frame, ~15 frames per kana */

static StreamBufferHandle_t s_sb;
static volatile bool s_active, s_stop, s_playing, s_eof;
static bool s_model_ok;
static int s_rate;
static float s_gain;
static char *s_text;
static tts_done_cb_t s_done;
static tts_resampler_t s_rs;
static volatile int s_underruns;
static int64_t s_samples;
static int64_t s_wait_us;             /* time spent waiting for the queue, not computing */
static int s_heap_min;

static void note_heap(void)
{
    int f = (int)esp_get_free_heap_size();
    if (f < s_heap_min) s_heap_min = f;
}

/* resampled PCM -> stream buffer; blocks while the SCO side is still playing what it has */
static bool push(const int16_t *pcm, int n)
{
    size_t left = (size_t)n * 2;
    const uint8_t *p = (const uint8_t *)pcm;
    int64_t t0 = esp_timer_get_time();
    while (left && !s_stop) {
        size_t w = xStreamBufferSend(s_sb, p, left, pdMS_TO_TICKS(50));
        p += w;
        left -= w;
        if (!s_playing && xStreamBufferBytesAvailable(s_sb) >= (size_t)s_rate * 2 * TTS_START_MS / 1000) s_playing = true;
    }
    s_wait_us += esp_timer_get_time() - t0;
    s_samples += n;
    return !s_stop;
}

static bool sink(void *ctx, const int16_t *pcm, int n)
{
    int16_t out[AWA_FRAME];
    static int frames;
    note_heap();
    /* When synthesis is not faster than playback it never blocks on the queue: let the idle
       task (watchdog) run now and then. */
    if (++frames % 24 == 0) {
        vTaskDelay(1);
        s_wait_us += 1000000 / configTICK_RATE_HZ;
    }
    return push(out, tts_rs_process(&s_rs, pcm, n, out));
}

static void silence(int ms)
{
    int16_t z[AWA_FRAME] = {0};
    for (int left = ms * AWA_SAMPLE_RATE / 1000; left > 0 && !s_stop; left -= AWA_FRAME)
        sink(NULL, z, left < AWA_FRAME ? left : AWA_FRAME);
}

static void tts_task(void *arg)
{
    tts_result_t res = {0};
    int64_t cpu = 0;
    char *kana = NULL;
    const char *reading = s_text;

    if (!s_model_ok) s_model_ok = awa_tts_load(voice_model_start, voice_model_end - voice_model_start);
    if (s_model_ok && awa_tts_needs_g2p(s_text)) {
        kana = awa_g2p_convert(g2p_model_start, g2p_model_end - g2p_model_start, s_text);
        if (kana) {
            reading = kana;
            ESP_LOGI(TAG, "reading: %s", kana);
        }
    }
    note_heap();

    if (s_model_ok) {
        tts_chunker_t ck = {.p = reading};
        char chunk[192];
        int pause;
        int said = 0;
        while (!s_stop) {
            /* size each piece to what the heap can take right now */
            int room = (int)esp_get_free_heap_size() - TTS_HEAP_RESERVE;
            ck.max_kana = room / TTS_BYTES_PER_KANA;
            if (ck.max_kana > 12) ck.max_kana = 12;
            if (ck.max_kana < 5) ck.max_kana = 5;
            if (!tts_next_chunk(&ck, chunk, sizeof(chunk), &pause)) break;
            int64_t t0 = esp_timer_get_time(), w0 = s_wait_us;
            bool ok = awa_tts_synth(chunk, sink, NULL);
            cpu += esp_timer_get_time() - t0 - (s_wait_us - w0);
            if (!ok && !s_stop) ESP_LOGW(TAG, "could not synthesize \"%s\"", chunk);
            if (ok) said++;
            silence(pause);
        }
        if (said && !s_stop) {
            silence(100);               /* flush the resampler's tail */
            res.ok = true;
        }
    }
    s_eof = true;
    s_playing = true;
    while (!s_stop && xStreamBufferBytesAvailable(s_sb) > 0) vTaskDelay(pdMS_TO_TICKS(20));

    s_playing = false;
    vTaskDelay(pdMS_TO_TICKS(30));      /* let a reader that is mid-call finish */
    xStreamBufferReset(s_sb);
    res.audio_sec = (float)s_samples / s_rate;
    res.synth_sec = cpu / 1e6f;
    res.underruns = s_underruns;
    res.stack_free = (int)uxTaskGetStackHighWaterMark(NULL);
    res.heap_min = s_heap_min;
    free(kana);
    free(s_text);
    s_text = NULL;
    tts_done_cb_t done = s_done;
    s_active = false;
    if (done) done(&res);
    vTaskDelete(NULL);
}

const char *tts_start(const char *text, int rate, float gain, tts_done_cb_t done)
{
    if (s_active) return "already speaking";
    if (!s_sb) s_sb = xStreamBufferCreate(TTS_BUF_BYTES, 2);
    if (!s_sb) return "out of memory";
    s_text = strdup(text);
    if (!s_text) return "out of memory";
    s_rate = rate;
    s_gain = gain;
    s_done = done;
    s_stop = s_playing = s_eof = false;
    s_underruns = 0;
    s_samples = 0;
    s_wait_us = 0;
    s_heap_min = (int)esp_get_free_heap_size();
    tts_rs_init(&s_rs, rate, gain);
    s_active = true;
    /* core 1: the Bluetooth controller and host run on core 0 */
    if (xTaskCreatePinnedToCore(tts_task, "tts", TTS_STACK, NULL, 3, NULL, 1) != pdPASS) {
        s_active = false;
        free(s_text);
        s_text = NULL;
        return "out of memory";
    }
    return NULL;
}

void tts_stop(void)
{
    if (s_active) s_stop = true;
}

bool tts_active(void)
{
    return s_active;
}

size_t tts_read(int16_t *dst, size_t n)
{
    if (!s_playing || s_stop) return 0;
    size_t got = xStreamBufferReceive(s_sb, dst, n * 2, 0) / 2;
    if (got < n) {
        memset(dst + got, 0, (n - got) * 2);
        if (!s_eof) {               /* synthesis fell behind: refill before continuing */
            s_underruns++;
            s_playing = false;
        }
    }
    return n;
}
