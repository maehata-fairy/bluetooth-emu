/* `say`: Japanese text-to-speech (awa-tts) streamed into the outgoing SCO audio. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    bool ok;            /* false: stopped, or nothing could be synthesized */
    float audio_sec;    /* speech produced */
    float synth_sec;    /* CPU time spent producing it */
    int underruns;      /* times the SCO side ran out of samples mid-speech */
    int stack_free;     /* task stack headroom, bytes */
    int heap_min;       /* lowest free heap seen, bytes */
} tts_result_t;

typedef void (*tts_done_cb_t)(const tts_result_t *r);

/* Starts speaking `text` (kana, or kanji-kana text that goes through the built-in reading
   converter) at `rate` Hz (16000 or 8000). Returns NULL on success, else a reason. */
const char *tts_start(const char *text, int rate, float gain, tts_done_cb_t done);
void tts_stop(void);
bool tts_active(void);
/* Called from the SCO outgoing callback. Returns the number of samples written to dst;
   0 means "not speaking, the caller decides what to send". */
size_t tts_read(int16_t *dst, size_t n);
