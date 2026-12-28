/* Pure helpers for the `say` command: text chunking and 24 kHz -> SCO rate conversion. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Cuts a kana reading (awa-tts notation: ' accent, / phrase break, _ pause) into pieces that are
   short enough to synthesize within the ESP32's heap. Cuts at pauses first, then at phrase breaks,
   and only as a last resort in the middle of a phrase. */
typedef struct {
    const char *p;
    int max_kana;
} tts_chunker_t;

/* Writes the next piece to out. *pause_ms is the silence to insert after it. false = end of text. */
bool tts_next_chunk(tts_chunker_t *c, char *out, size_t outsz, int *pause_ms);

#define TTS_RS_TAPS 24          /* per polyphase branch */
typedef struct {
    int up, down, phase, pos;
    float gain;
    float h[2 * TTS_RS_TAPS];
    float hist[TTS_RS_TAPS];
} tts_resampler_t;

/* out_rate: 16000 (mSBC) or 8000 (CVSD). Input is always 24 kHz. */
void tts_rs_init(tts_resampler_t *r, int out_rate, float gain);
/* out must hold n * up / down + 1 samples. Returns the number of samples written. */
int tts_rs_process(tts_resampler_t *r, const int16_t *in, int n, int16_t *out);
