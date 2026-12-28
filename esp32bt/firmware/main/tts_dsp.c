#include "tts_dsp.h"

#include <math.h>
#include <string.h>

/* ------------------------------------------------------------ chunker */
static uint32_t u8_next(const char **pp)
{
    const unsigned char *p = (const unsigned char *)*pp;
    uint32_t c = *p;
    int n = c < 0x80 ? 0 : (c & 0xE0) == 0xC0 ? 1 : (c & 0xF0) == 0xE0 ? 2 : (c & 0xF8) == 0xF0 ? 3 : 0;
    if (n) c &= 0x3F >> n;
    p++;
    while (n-- && (*p & 0xC0) == 0x80) c = (c << 6) | (*p++ & 0x3F);
    *pp = (const char *)p;
    return c;
}

static bool is_kana(uint32_t c)
{
    return (c >= 0x3041 && c <= 0x3096) || (c >= 0x30A1 && c <= 0x30FA) || c == 0x30FC;
}

/* small kana and the long vowel mark belong to the kana before them */
static bool is_trailing(uint32_t c)
{
    if (c >= 0x3041 && c <= 0x3096) c += 0x60;
    switch (c) {
    case 0x30A1: case 0x30A3: case 0x30A5: case 0x30A7: case 0x30A9:   /* ァィゥェォ */
    case 0x30E3: case 0x30E5: case 0x30E7: case 0x30EE:                /* ャュョヮ */
    case 0x30C3: case 0x30FC:                                          /* ッ ー */
        return true;
    }
    return false;
}

enum { K_OTHER, K_BREAK, K_PAUSE, K_STOP, K_MARK };

static int classify(uint32_t c)
{
    switch (c) {
    case '/': case ' ': case '\t': case 0x3000: return K_BREAK;
    case '_': case ',': case 0x3001: case 0xFF0C: return K_PAUSE;
    case '.': case 0x3002: case 0xFF0E: case '\n': case '\r': return K_STOP;
    case '?': case '!': case 0xFF1F: case 0xFF01: return K_MARK;
    }
    return K_OTHER;
}

bool tts_next_chunk(tts_chunker_t *c, char *out, size_t outsz, int *pause_ms)
{
    const char *p = c->p;
    size_t n = 0, brk_n = 0;
    const char *brk_p = NULL;
    int kana = 0;
    bool grace = false;
    *pause_ms = 0;
    while (*p) {
        const char *start = p;
        uint32_t cp = u8_next(&p);
        int k = classify(cp);
        size_t len = (size_t)(p - start);
        if (k == K_PAUSE || k == K_STOP || k == K_MARK) {
            if (!kana) { n = 0; continue; }             /* nothing to say yet: skip */
            if (k == K_MARK && n + len < outsz) { memcpy(out + n, start, len); n += len; }
            *pause_ms = k == K_PAUSE ? 250 : 450;
            break;
        }
        if (k == K_BREAK) {
            if (!kana) continue;
            brk_n = n;
            brk_p = p;
            grace = false;
        } else if (is_kana(cp) && !is_trailing(cp) && kana >= c->max_kana && !grace) {
            /* full. If the phrase ends within a few kana, take them too rather than leave a stub. */
            int rest = 0;
            for (const char *q = start; *q && rest <= 3;) {
                uint32_t x = u8_next(&q);
                if (classify(x) != K_OTHER) break;
                if (is_kana(x) && !is_trailing(x)) rest++;
            }
            if (rest <= 3) {
                grace = true;
            } else {
                /* cut at the last phrase break, or right here if there was none */
                if (brk_p) { n = brk_n; p = brk_p; } else p = start;
                break;
            }
        }
        if (n + len >= outsz) { p = start; break; }
        memcpy(out + n, start, len);
        n += len;
        if (is_kana(cp) && !is_trailing(cp)) kana++;
    }
    c->p = p;
    out[n] = 0;
    return kana > 0;
}

/* ------------------------------------------------------------ resampler */
void tts_rs_init(tts_resampler_t *r, int out_rate, float gain)
{
    memset(r, 0, sizeof(*r));
    r->up = out_rate == 16000 ? 2 : 1;
    r->down = 3;
    r->gain = gain;
    /* windowed-sinc low-pass at the virtual rate 24 kHz * up, cutoff a little below out_rate / 2 */
    int n = r->up * TTS_RS_TAPS;
    double fc = 0.46 * out_rate / (24000.0 * r->up);
    for (int i = 0; i < n; i++) {
        double x = i - (n - 1) / 2.0;
        double s = x == 0 ? 2 * fc : sin(2 * M_PI * fc * x) / (M_PI * x);
        double w = 0.42 - 0.5 * cos(2 * M_PI * i / (n - 1)) + 0.08 * cos(4 * M_PI * i / (n - 1));
        r->h[i] = (float)(s * w * r->up);
    }
}

int tts_rs_process(tts_resampler_t *r, const int16_t *in, int n, int16_t *out)
{
    int o = 0;
    for (int i = 0; i < n; i++) {
        r->pos = (r->pos + 1) % TTS_RS_TAPS;
        r->hist[r->pos] = in[i];
        for (; r->phase < r->up; r->phase += r->down) {
            float acc = 0;
            int j = r->pos;
            for (int k = 0; k < TTS_RS_TAPS; k++) {
                acc += r->h[r->phase + k * r->up] * r->hist[j];
                if (--j < 0) j = TTS_RS_TAPS - 1;
            }
            acc *= r->gain;
            out[o++] = (int16_t)(acc > 32767 ? 32767 : acc < -32768 ? -32768 : acc);
        }
        r->phase -= r->up;
    }
    return o;
}
