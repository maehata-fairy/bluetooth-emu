/* C interface to the vendored awa-tts engines (https://github.com/sizumita/awa-tts, Apache-2.0). */
#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define AWA_SAMPLE_RATE 24000
#define AWA_FRAME 256

/* Receives 16-bit mono PCM at AWA_SAMPLE_RATE, at most AWA_FRAME samples per call.
   Return false to discard the rest of the utterance. */
typedef bool (*awa_sink_t)(void *ctx, const int16_t *pcm, int n);

/* Voice model (.k2fn etc). The decoded weights stay allocated (a few KB). */
bool awa_tts_load(const uint8_t *model, int len);
/* true if the text has kanji / digits / latin letters, i.e. must go through awa_g2p_convert first */
bool awa_tts_needs_g2p(const char *utf8);
/* Synthesize kana text (with optional ' / _ and punctuation). Blocks; PCM is delivered through sink. */
bool awa_tts_synth(const char *kana_utf8, awa_sink_t sink, void *ctx);

/* Kanji -> kana reading (.ag2u model). Returns a malloc()ed string, or NULL. The model is decoded
   for the duration of the call only. */
char *awa_g2p_convert(const uint8_t *model, int len, const char *utf8);

#ifdef __cplusplus
}
#endif
