// Wraps awa_tts.cpp (Tier 2 "MCU" vocoder) as a streaming C API.
//
// Upstream renders the whole utterance into float buffers (8 bytes per sample, ~190 KB per second
// of speech) and then normalizes its level. That does not fit in an ESP32's heap, so here the
// vocoder runs twice over the same (small) frame-level features: pass 0 only measures the level,
// pass 1 applies the gain and hands each 256-sample frame to the sink. The result is bit-identical
// to upstream's WAV output.
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>

#include "awa_glue.h"

#define AWA_STREAM 1
#ifdef ESP_PLATFORM
#define AWA_FAST_PHASE 1        /* no longer bit-identical to upstream; see README for the measured difference */
#endif
#define AWA_VOCODER_TIER 2
#define main awa_tts_cli_main   /* upstream's command line entry point; unused, dropped by the linker */

static int awa_stream_pass = 0;
static awa_sink_t awa_stream_sink = nullptr;
static void *awa_stream_ctx = nullptr;
static bool awa_stream_abort = false;

// Stands in for upstream's `Vec<float> out` in the vocoder: samples are written strictly in order,
// so only the current frame is kept.
struct AwaStreamBuf {
    static constexpr int FRAME = AWA_FRAME, CHUNK = 480;
    static constexpr double PI_D = 3.14159265358979323846;
    float buf[FRAME];
    int n = 0, base = 0;
    // level statistics gathered in pass 0, applied in pass 1 (shared by both passes)
    static inline double *dbs = nullptr;
    static inline int nc = 0, ci = 0, ck = 0;
    static inline double csum = 0;
    static inline float peak = 0, gain = 1, scale = 1;
    double fa = 1, fb = 1;

    void resize(int m) {
        n = m; base = 0;
        std::memset(buf, 0, sizeof(buf));
        if (awa_stream_pass == 0) {
            std::free(dbs);
            nc = n / CHUNK; ci = 0; ck = 0; csum = 0; peak = 0;
            dbs = (double *)std::malloc(sizeof(double) * (size_t)(nc > 0 ? nc : 1));
        }
    }
    float &operator[](int i) {
        if (i - base >= FRAME) { flush(); base += FRAME; }
        return buf[i - base];
    }
    void set_fade(int end0, int end1) {
        fa = end0 * FRAME / 4.0; if (fa < 1.0) fa = 1.0;
        fb = end1 * FRAME / 4.0; if (fb < 1.0) fb = 1.0;
    }
    void flush() {
        int cnt = n - base < FRAME ? n - base : FRAME;
        if (cnt <= 0) return;
        /* Fade in over the first 2*fa samples and out over the last 2*fb. Everywhere else the
           factor is exactly 1, so the (soft-float double) math is skipped for almost all samples. */
        int in_end = (int)(2.0 * fa) + 1, out_start = (int)((double)n - 2.0 * fb) - 1;
        for (int k = 0; k < cnt; k++) {
            int i = base + k;
            if (i > in_end && i < out_start) continue;
            double t1 = ((double)i - fa) / fa; if (t1 < 0) t1 = 0; else if (t1 > 1) t1 = 1;
            double t2 = ((double)n - fb - (double)i) / fb; if (t2 < 0) t2 = 0; else if (t2 > 1) t2 = 1;
            buf[k] *= (float)((0.5 - 0.5 * std::cos(PI_D * t1)) * (0.5 - 0.5 * std::cos(PI_D * t2)));
        }
        if (awa_stream_pass == 0) {
            for (int k = 0; k < cnt; k++) {
                float av = std::fabs(buf[k]); if (av > peak) peak = av;
                if (ci < nc) {
                    double v = buf[k]; csum += v * v;
                    if (++ck == CHUNK) { dbs[ci++] = 10.0 * std::log10(csum / 480.0 + 1e-10); ck = 0; csum = 0; }
                }
            }
            return;
        }
        if (awa_stream_abort || !awa_stream_sink) return;
        int16_t pcm[FRAME];
        for (int k = 0; k < cnt; k++) {
            float v = buf[k] * gain;
            v *= scale;
            if (v < -0.99f) v = -0.99f; else if (v > 0.99f) v = 0.99f;
            pcm[k] = (int16_t)(v * 32767.0f);
        }
        if (!awa_stream_sink(awa_stream_ctx, pcm, cnt)) awa_stream_abort = true;
    }
    void finish() {
        flush();
        if (awa_stream_pass != 0) { std::free(dbs); dbs = nullptr; return; }
        double top = -1e9;
        for (int c = 0; c < nc; c++) if (dbs[c] > top) top = dbs[c];
        double msum = 0; int mcnt = 0;
        for (int c = 0; c < nc; c++) if (dbs[c] > top - 25.0) { msum += dbs[c]; mcnt++; }
        double mean_db = mcnt ? (msum / mcnt) : -100.0;
        double g = std::pow(10.0, (-18.0 - mean_db) / 20.0);
        if (g < 0.5) g = 0.5; else if (g > 2.5) g = 2.5;
        gain = (float)g;
        float pk = peak * gain;
        scale = pk > 0.97f ? 0.97f / pk : 1.0f;
    }
};

// Replaces upstream's postprocess_level(Vec<float>& out, ...) for the streaming buffer.
template <class PcmVec>
static void postprocess_level(AwaStreamBuf &out, int, int, PcmVec &) { out.finish(); }

#ifdef ESP_PLATFORM
// Upstream's command line code calls these; the ESP32 C library does not declare them. That code
// is never referenced here, so the linker drops it and no definition is needed.
#include <cstdio>
extern "C" { FILE *popen(const char *, const char *); int pclose(FILE *); }
#endif
#include "awa_tts.cpp"

static_assert(HOP == AWA_FRAME && SR == AWA_SAMPLE_RATE, "awa-tts frame constants changed");

static Model g_model;
static bool g_loaded = false;

extern "C" bool awa_tts_load(const uint8_t *model, int len)
{
    g_loaded = g_model.load_mem(model, len);
    return g_loaded;
}

extern "C" bool awa_tts_needs_g2p(const char *utf8)
{
    return has_kanji_or_alnum(utf8);
}

extern "C" bool awa_tts_synth(const char *kana_utf8, awa_sink_t sink, void *ctx)
{
    if (!g_loaded) return false;
    awa_stream_sink = sink;
    awa_stream_ctx = ctx;
    awa_stream_abort = false;
    Vec<float> unused;
    bool ok = synthesize_pcm(g_model, kana_utf8, unused);
    awa_stream_sink = nullptr;
    return ok && !awa_stream_abort;
}
