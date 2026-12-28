/*
 * EmuBT for ESP32 - Bluetooth headset emulator (HFP HF + A2DP sink)
 *
 * Same line protocol as the Raspberry Pi version (btheadsetd):
 *   one command per line on UART0 (115200), one JSON object per reply line.
 * ESP_LOG lines are interleaved on the same port; JSON lines start with '{'.
 *
 * There is no audio output: incoming audio is reported as level logs,
 * outgoing audio (to the phone's "microphone") is a generated tone or silence.
 */
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>
#include <inttypes.h>
#include <ctype.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "driver/uart.h"
#include "esp_bt.h"
#include "esp_bt_main.h"
#include "esp_bt_device.h"
#include "esp_gap_bt_api.h"
#include "esp_hf_client_api.h"
#include "esp_hf_client_legacy_api.h"
#include "esp_a2dp_api.h"
#include "esp_a2dp_legacy_api.h"

#include "tts.h"

#define TAG "EMUBT"
#define VERSION "0.2-esp32"
#define DEFAULT_NAME "ESP32 Headset"
#define NVS_NS "emubt"
#define CON_UART CONFIG_ESP_CONSOLE_UART_NUM
#define CMD_LINE_MAX 640
#define OUT_MAX 1536

/* ------------------------------------------------------------------ state */
static char s_name[64] = DEFAULT_NAME;
static volatile bool s_pairing = false;
static int64_t s_pair_until_us = 0;       /* 0 = unlimited (when pairing) */
static esp_timer_handle_t s_pair_timer;

static esp_bd_addr_t s_hf_peer;
static volatile int s_hf_state = ESP_HF_CLIENT_CONNECTION_STATE_DISCONNECTED;
static volatile int s_hf_audio = ESP_HF_CLIENT_AUDIO_STATE_DISCONNECTED;
static volatile int s_call = 0, s_callsetup = 0;
static esp_bd_addr_t s_a2d_peer;
static volatile int s_a2d_state = ESP_A2D_CONNECTION_STATE_DISCONNECTED;
static volatile bool s_a2d_streaming = false;

static volatile bool s_rx_log = true;
static volatile bool s_events = false;
static volatile bool s_echo = false;

/* tone generator (outgoing SCO) */
static volatile bool s_beep_on = false;
static volatile bool s_beep_pending = false;
static float s_beep_hz = 1000, s_beep_vol = 0.5f, s_beep_sec = 1;
static volatile int64_t s_beep_samples_left = 0;
static float s_phase = 0;
static int64_t s_beep_t = 0;            /* samples since beep start */
typedef enum { PAT_MELODY = 0, PAT_PULSE, PAT_SWEEP, PAT_TONE } pattern_t;
static const char *s_pat_names[] = {"melody", "pulse", "sweep", "tone"};
static pattern_t s_beep_pat = PAT_MELODY;
static volatile bool s_say_test = false;   /* say test: audio is consumed locally, not sent */
static char *s_say_pending = NULL;         /* text to speak once SCO is up */
static volatile bool s_tx_voice = false;   /* true: play embedded voice clip instead of tone */
extern const uint8_t voice_pcm_start[] asm("_binary_voice_16k_pcm_start");
extern const uint8_t voice_pcm_end[] asm("_binary_voice_16k_pcm_end");
#define VOICE_SAMPLES ((int64_t)((voice_pcm_end - voice_pcm_start) / 2))

static int16_t voice_sample(int64_t t, int rate)
{
    const int16_t *v = (const int16_t *)voice_pcm_start;
    if (rate == 16000) return v[t % VOICE_SAMPLES];
    int64_t i = (t * 2) % VOICE_SAMPLES;          /* 8 kHz: average pairs (simple low-pass) */
    int64_t j = (i + 1) % VOICE_SAMPLES;
    return (int16_t)(((int32_t)v[i] + v[j]) / 2);
}

/* pattern -> instantaneous frequency (0 = silent) and envelope gain at time t (sec) */
static float pattern_freq(pattern_t p, float base, float t, float *gain)
{
    const float fade = 0.005f;
    *gain = 1.0f;
    switch (p) {
    case PAT_PULSE: {                     /* 250ms on / 250ms off */
        float u = fmodf(t, 0.5f);
        if (u >= 0.25f) return 0;
        *gain = fminf(1.0f, fminf(u, 0.25f - u) / fade);
        return base;
    }
    case PAT_SWEEP: {                     /* 300 -> 3000 Hz exponential chirp, 1s, repeat */
        float u = fmodf(t, 1.0f);
        *gain = fminf(1.0f, fminf(u, 1.0f - u) / fade);
        return 300.0f * powf(10.0f, u);
    }
    case PAT_MELODY: {                    /* 4 notes x (200ms + 50ms gap): 1, 5/4, 3/2, 2 */
        static const float ratio[] = {1.0f, 1.25f, 1.5f, 2.0f};
        float u = fmodf(t, 1.0f);
        int k = (int)(u / 0.25f);
        float v = u - k * 0.25f;
        if (v >= 0.2f) return 0;
        *gain = fminf(1.0f, fminf(v, 0.2f - v) / fade);
        return base * ratio[k & 3];
    }
    default:
        return base;
    }
}

/* incoming level meters */
typedef struct {
    double sumsq;
    int32_t peak;
    uint32_t samples;
    uint32_t bytes;
    int64_t last_us;
    bool active;
    float last_db;
} meter_t;
static meter_t s_m_sco, s_m_a2d;
static portMUX_TYPE s_meter_mux = portMUX_INITIALIZER_UNLOCKED;

static SemaphoreHandle_t s_out_mtx;

/* ---------------------------------------------------------------- helpers */
static void addr2str(const uint8_t *a, char *s)
{
    sprintf(s, "%02X:%02X:%02X:%02X:%02X:%02X", a[0], a[1], a[2], a[3], a[4], a[5]);
}

static bool str2addr(const char *s, esp_bd_addr_t a)
{
    unsigned v[6];
    if (sscanf(s, "%x:%x:%x:%x:%x:%x", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 6 &&
        sscanf(s, "%x-%x-%x-%x-%x-%x", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 6) {
        return false;
    }
    for (int i = 0; i < 6; i++) {
        a[i] = (uint8_t)v[i];
    }
    return true;
}

static bool addr_is_zero(const uint8_t *a)
{
    for (int i = 0; i < 6; i++) if (a[i]) return false;
    return true;
}

/* JSON builder */
typedef struct {
    char b[OUT_MAX];
    int n;
    bool first;
} jb_t;

static void jb_raw(jb_t *j, const char *fmt, ...)
{
    if (j->n >= OUT_MAX - 1) return;
    va_list ap;
    va_start(ap, fmt);
    int r = vsnprintf(j->b + j->n, OUT_MAX - j->n, fmt, ap);
    va_end(ap);
    if (r > 0) j->n = (j->n + r < OUT_MAX) ? j->n + r : OUT_MAX - 1;
}

static void jb_key(jb_t *j, const char *k)
{
    jb_raw(j, "%s\"%s\":", j->first ? "" : ",", k);
    j->first = false;
}

static void jb_esc(jb_t *j, const char *s)
{
    jb_raw(j, "\"");
    for (; s && *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') jb_raw(j, "\\%c", c);
        else if (c < 0x20) jb_raw(j, "\\u%04x", c);
        else jb_raw(j, "%c", c);
    }
    jb_raw(j, "\"");
}

static void jb_str(jb_t *j, const char *k, const char *v) { jb_key(j, k); if (v) jb_esc(j, v); else jb_raw(j, "null"); }
static void jb_int(jb_t *j, const char *k, long long v) { jb_key(j, k); jb_raw(j, "%lld", v); }
static void jb_bool(jb_t *j, const char *k, bool v) { jb_key(j, k); jb_raw(j, v ? "true" : "false"); }
static void jb_num(jb_t *j, const char *k, double v) { jb_key(j, k); jb_raw(j, "%.1f", v); }
static void jb_obj(jb_t *j, const char *k) { jb_key(j, k); jb_raw(j, "{"); j->first = true; }
static void jb_arr(jb_t *j, const char *k) { jb_key(j, k); jb_raw(j, "["); j->first = true; }
static void jb_end_obj(jb_t *j) { jb_raw(j, "}"); j->first = false; }
static void jb_end_arr(jb_t *j) { jb_raw(j, "]"); j->first = false; }
static void jb_item_obj(jb_t *j) { jb_raw(j, "%s{", j->first ? "" : ","); j->first = true; }

static void out_line(const char *s)
{
    xSemaphoreTake(s_out_mtx, portMAX_DELAY);
    fputs(s, stdout);
    fputs("\r\n", stdout);
    fflush(stdout);
    xSemaphoreGive(s_out_mtx);
}

static void jb_begin(jb_t *j)
{
    j->n = 0;
    j->first = true;
    jb_raw(j, "{");
}

static void jb_send(jb_t *j)
{
    jb_raw(j, "}");
    out_line(j->b);
}

/* event: {"event":kind, ...} printed only when "events on" */
static jb_t s_ev;
static SemaphoreHandle_t s_ev_mtx;
static jb_t *ev_begin(const char *kind)
{
    if (!s_events) return NULL;
    xSemaphoreTake(s_ev_mtx, portMAX_DELAY);
    jb_begin(&s_ev);
    jb_str(&s_ev, "event", kind);
    jb_num(&s_ev, "t", esp_timer_get_time() / 1e6);
    return &s_ev;
}
static void ev_send(jb_t *j)
{
    if (!j) return;
    jb_send(j);
    xSemaphoreGive(s_ev_mtx);
}

/* ------------------------------------------------------------------- NVS */
static void nvs_put_str(const char *k, const char *v)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_str(h, k, v);
        nvs_commit(h);
        nvs_close(h);
    }
}

static bool nvs_get_s(const char *k, char *v, size_t len)
{
    nvs_handle_t h;
    bool ok = false;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        ok = nvs_get_str(h, k, v, &len) == ESP_OK;
        nvs_close(h);
    }
    return ok;
}

static void name_key(const uint8_t *a, char *k)
{
    sprintf(k, "n%02x%02x%02x%02x%02x%02x", a[0], a[1], a[2], a[3], a[4], a[5]);
}

static void save_peer_name(const uint8_t *a, const char *name)
{
    char k[16];
    name_key(a, k);
    if (name && *name) nvs_put_str(k, name);
}

static void peer_name(const uint8_t *a, char *out, size_t len)
{
    char k[16];
    name_key(a, k);
    if (!nvs_get_s(k, out, len)) out[0] = 0;
}

static void save_last(const uint8_t *a)
{
    char s[18];
    addr2str(a, s);
    nvs_put_str("last", s);
}

static bool get_last(esp_bd_addr_t a)
{
    char s[20];
    return nvs_get_s("last", s, sizeof(s)) && str2addr(s, a);
}

/* ---------------------------------------------------------------- meters */
static void meter_feed(meter_t *m, const int16_t *pcm, size_t n)
{
    double ss = 0;
    int32_t pk = 0;
    for (size_t i = 0; i < n; i++) {
        int32_t v = pcm[i];
        ss += (double)v * v;
        if (v < 0) v = -v;
        if (v > pk) pk = v;
    }
    portENTER_CRITICAL(&s_meter_mux);
    m->sumsq += ss;
    if (pk > m->peak) m->peak = pk;
    m->samples += n;
    m->bytes += n * 2;
    m->last_us = esp_timer_get_time();
    portEXIT_CRITICAL(&s_meter_mux);
}

static void meter_report(meter_t *m, const char *what)
{
    double ss;
    int32_t pk;
    uint32_t n, bytes;
    int64_t last;
    portENTER_CRITICAL(&s_meter_mux);
    ss = m->sumsq; pk = m->peak; n = m->samples; bytes = m->bytes; last = m->last_us;
    m->sumsq = 0; m->peak = 0; m->samples = 0; m->bytes = 0;
    portEXIT_CRITICAL(&s_meter_mux);

    if (n > 0) {
        double rms = sqrt(ss / n);
        float db = rms > 0 ? 20 * log10(rms / 32768.0) : -120;
        float pdb = pk > 0 ? 20 * log10(pk / 32768.0) : -120;
        m->last_db = db;
        if (!m->active) {
            m->active = true;
            ESP_LOGI(TAG, "[RX %s] audio data started", what);
            jb_t *e = ev_begin("rx");
            if (e) { jb_str(e, "path", what); jb_bool(e, "active", true); }
            ev_send(e);
        }
        if (s_rx_log) {
            const char *bar = "##########################################";
            int len = db < -60 ? 0 : (int)((db + 60) / 60 * 40);
            ESP_LOGI(TAG, "[RX %s] level %6.1f dBFS peak %6.1f dBFS %5" PRIu32 " B/s %s|%.*s",
                     what, db, pdb, bytes, db < -55 ? "(silence) " : "", len, bar);
        }
    } else if (m->active && esp_timer_get_time() - last > 1500000) {
        m->active = false;
        ESP_LOGI(TAG, "[RX %s] audio data stopped", what);
        jb_t *e = ev_begin("rx");
        if (e) { jb_str(e, "path", what); jb_bool(e, "active", false); }
        ev_send(e);
    }
}

static void meter_task(void *arg)
{
    while (1) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        meter_report(&s_m_sco, "SCO");
        meter_report(&s_m_a2d, "A2DP");
    }
}

/* ------------------------------------------------------------ SCO audio */
static int sco_rate(void)
{
    return s_hf_audio == ESP_HF_CLIENT_AUDIO_STATE_CONNECTED_MSBC ? 16000 : 8000;
}

static void hf_incoming_cb(const uint8_t *buf, uint32_t sz)
{
    meter_feed(&s_m_sco, (const int16_t *)buf, sz / 2);
    esp_hf_client_outgoing_data_ready();
}

static uint32_t hf_outgoing_cb(uint8_t *buf, uint32_t sz)
{
    int16_t *pcm = (int16_t *)buf;
    uint32_t n = sz / 2;
    if (!s_say_test && tts_active() && tts_read(pcm, n)) return sz;
    if (s_beep_on && s_beep_samples_left > 0) {
        int rate = sco_rate();
        float amp = 32767.0f * s_beep_vol;
        for (uint32_t i = 0; i < n; i++) {
            if (s_beep_samples_left-- <= 0) {
                pcm[i] = 0;
                continue;
            }
            if (s_tx_voice) {
                float x = voice_sample(s_beep_t++, rate) * s_beep_vol;
                pcm[i] = (int16_t)(x > 32767 ? 32767 : x < -32768 ? -32768 : x);
                continue;
            }
            float g;
            float f = pattern_freq(s_beep_pat, s_beep_hz, (float)s_beep_t++ / rate, &g);
            if (f <= 0 || f >= rate / 2) {
                pcm[i] = 0;
                continue;
            }
            s_phase += 2 * (float)M_PI * f / rate;
            if (s_phase > 2 * (float)M_PI) s_phase -= 2 * (float)M_PI;
            pcm[i] = (int16_t)(amp * g * sinf(s_phase));
        }
        if (s_beep_samples_left <= 0) {
            s_beep_on = false;
            ESP_LOGI(TAG, "[TX] %s done", s_tx_voice ? "voice" : "beep");
            jb_t *e = ev_begin("playback");
            if (e) jb_bool(e, "done", true);
            ev_send(e);
        }
    } else {
        memset(buf, 0, sz);
    }
    return sz;
}

static void beep_start(void)
{
    s_phase = 0;
    s_beep_t = 0;
    s_beep_samples_left = s_tx_voice ? (int64_t)(s_beep_sec * VOICE_SAMPLES * sco_rate() / 16000)
                                     : (int64_t)(s_beep_sec * sco_rate());
    s_beep_pending = false;
    s_beep_on = true;
    if (s_tx_voice) {
        ESP_LOGI(TAG, "[TX] voice clip x%.0f vol %.0f%% @%d Hz", s_beep_sec, s_beep_vol * 100, sco_rate());
    } else {
        ESP_LOGI(TAG, "[TX] beep %s %.0f Hz %.1f s vol %.0f%% @%d Hz", s_pat_names[s_beep_pat], s_beep_hz,
                 s_beep_sec, s_beep_vol * 100, sco_rate());
    }
}

/* ------------------------------------------------------------ say (speech synthesis) */
static void say_done(const tts_result_t *r)
{
    ESP_LOGI(TAG, "[TX] say %s: %.1f s of speech, synthesized in %.1f s, underruns %d (stack free %d, heap min %d)",
             r->ok ? "done" : "stopped", r->audio_sec, r->synth_sec, r->underruns, r->stack_free, r->heap_min);
    jb_t *e = ev_begin("playback");
    if (e) {
        jb_bool(e, "done", true);
        jb_str(e, "type", "say");
        jb_bool(e, "completed", r->ok);
        jb_num(e, "sec", r->audio_sec);
        jb_num(e, "synth_sec", r->synth_sec);
        jb_int(e, "underruns", r->underruns);
        jb_int(e, "heap_min", r->heap_min);
    }
    ev_send(e);
}

/* say test: stands in for the phone, taking audio at the pace SCO would (10 ms at a time) */
static void say_test_task(void *arg)
{
    int16_t buf[160];
    TickType_t t = xTaskGetTickCount();
    while (tts_active()) {
        tts_read(buf, 160);
        vTaskDelayUntil(&t, pdMS_TO_TICKS(10));
    }
    s_say_test = false;
    vTaskDelete(NULL);
}

static const char *say_start(const char *text, bool test)
{
    int rate = test ? 16000 : sco_rate();
    ESP_LOGI(TAG, "[TX] say%s \"%s\" @%d Hz", test ? " (test: not sent)" : "", text, rate);
    const char *err = tts_start(text, rate, 1.0f, say_done);
    if (!err && test) {
        s_say_test = true;
        xTaskCreate(say_test_task, "saytest", 3072, NULL, 6, NULL);
    }
    return err;
}

static void say_cancel(void)
{
    free(s_say_pending);
    s_say_pending = NULL;
    tts_stop();
}

/* ------------------------------------------------------------ A2DP sink */
static void a2d_data_cb(const uint8_t *buf, uint32_t len)
{
    meter_feed(&s_m_a2d, (const int16_t *)buf, len / 2);
}

static const char *a2d_state_str(int s)
{
    static const char *t[] = {"disconnected", "connecting", "connected", "disconnecting"};
    return (s >= 0 && s < 4) ? t[s] : "?";
}

static void a2d_cb(esp_a2d_cb_event_t ev, esp_a2d_cb_param_t *p)
{
    char as[18];
    switch (ev) {
    case ESP_A2D_CONNECTION_STATE_EVT:
        s_a2d_state = p->conn_stat.state;
        memcpy(s_a2d_peer, p->conn_stat.remote_bda, 6);
        addr2str(p->conn_stat.remote_bda, as);
        ESP_LOGI(TAG, "A2DP %s %s", a2d_state_str(s_a2d_state), as);
        if (s_a2d_state == ESP_A2D_CONNECTION_STATE_DISCONNECTED) s_a2d_streaming = false;
        {
            jb_t *e = ev_begin("a2dp");
            if (e) { jb_str(e, "address", as); jb_str(e, "state", a2d_state_str(s_a2d_state)); }
            ev_send(e);
        }
        break;
    case ESP_A2D_AUDIO_STATE_EVT:
        s_a2d_streaming = p->audio_stat.state == ESP_A2D_AUDIO_STATE_STARTED;
        ESP_LOGI(TAG, "A2DP stream %s", s_a2d_streaming ? "STARTED (phone is playing media)" : "stopped");
        {
            jb_t *e = ev_begin("a2dp");
            if (e) jb_bool(e, "streaming", s_a2d_streaming);
            ev_send(e);
        }
        break;
    case ESP_A2D_AUDIO_CFG_EVT:
        ESP_LOGI(TAG, "A2DP codec configured");
        break;
    default:
        break;
    }
}

/* ------------------------------------------------------------------ HFP */
static const char *hf_state_str(int s)
{
    static const char *t[] = {"disconnected", "connecting", "connected", "slc_connected", "disconnecting"};
    return (s >= 0 && s < 5) ? t[s] : "?";
}

static const char *hf_audio_str(int s)
{
    static const char *t[] = {"disconnected", "connecting", "connected_cvsd", "connected_msbc"};
    return (s >= 0 && s < 4) ? t[s] : "?";
}

static const char *callsetup_str(int s)
{
    static const char *t[] = {"idle", "incoming", "dialing", "alerting"};
    return (s >= 0 && s < 4) ? t[s] : "?";
}

static void hf_cb(esp_hf_client_cb_event_t ev, esp_hf_client_cb_param_t *p)
{
    char as[18];
    jb_t *e;
    switch (ev) {
    case ESP_HF_CLIENT_CONNECTION_STATE_EVT:
        s_hf_state = p->conn_stat.state;
        memcpy(s_hf_peer, p->conn_stat.remote_bda, 6);
        addr2str(p->conn_stat.remote_bda, as);
        ESP_LOGI(TAG, "HFP %s %s (peer_feat 0x%" PRIx32 ")", hf_state_str(s_hf_state), as, p->conn_stat.peer_feat);
        if (s_hf_state == ESP_HF_CLIENT_CONNECTION_STATE_SLC_CONNECTED) {
            save_last(p->conn_stat.remote_bda);
            if (s_a2d_state == ESP_A2D_CONNECTION_STATE_DISCONNECTED) {
                esp_a2d_sink_connect(p->conn_stat.remote_bda);
            }
        }
        if (s_hf_state == ESP_HF_CLIENT_CONNECTION_STATE_DISCONNECTED) {
            s_call = s_callsetup = 0;
        }
        e = ev_begin("hfp");
        if (e) { jb_str(e, "address", as); jb_str(e, "state", hf_state_str(s_hf_state)); }
        ev_send(e);
        break;
    case ESP_HF_CLIENT_AUDIO_STATE_EVT:
        s_hf_audio = p->audio_stat.state;
        ESP_LOGI(TAG, "HFP audio(SCO) %s", hf_audio_str(s_hf_audio));
        if (s_hf_audio == ESP_HF_CLIENT_AUDIO_STATE_CONNECTED ||
            s_hf_audio == ESP_HF_CLIENT_AUDIO_STATE_CONNECTED_MSBC) {
            esp_hf_client_register_data_callback(hf_incoming_cb, hf_outgoing_cb);
            if (s_beep_pending) beep_start();
            if (s_say_pending) {
                const char *err = say_start(s_say_pending, false);
                if (err) ESP_LOGW(TAG, "say: %s", err);
                free(s_say_pending);
                s_say_pending = NULL;
            }
        } else if (s_hf_audio == ESP_HF_CLIENT_AUDIO_STATE_DISCONNECTED) {
            s_beep_on = false;
            say_cancel();
        }
        e = ev_begin("sco");
        if (e) jb_str(e, "state", hf_audio_str(s_hf_audio));
        ev_send(e);
        break;
    case ESP_HF_CLIENT_CIND_CALL_EVT:
        s_call = p->call.status;
        ESP_LOGI(TAG, "CALL %s", s_call ? "in progress" : "none");
        e = ev_begin("call");
        if (e) jb_bool(e, "active", s_call);
        ev_send(e);
        break;
    case ESP_HF_CLIENT_CIND_CALL_SETUP_EVT:
        s_callsetup = p->call_setup.status;
        ESP_LOGI(TAG, "CALL setup: %s", callsetup_str(s_callsetup));
        e = ev_begin("call");
        if (e) jb_str(e, "setup", callsetup_str(s_callsetup));
        ev_send(e);
        break;
    case ESP_HF_CLIENT_RING_IND_EVT:
        ESP_LOGI(TAG, "RING!");
        e = ev_begin("ring");
        ev_send(e);
        break;
    case ESP_HF_CLIENT_CLIP_EVT:
        ESP_LOGI(TAG, "Caller ID: %s", p->clip.number ? p->clip.number : "");
        e = ev_begin("clip");
        if (e) jb_str(e, "number", p->clip.number);
        ev_send(e);
        break;
    case ESP_HF_CLIENT_VOLUME_CONTROL_EVT:
        ESP_LOGI(TAG, "Volume %s = %d/15", p->volume_control.type == ESP_HF_VOLUME_CONTROL_TARGET_SPK ? "speaker" : "mic",
                 p->volume_control.volume);
        break;
    case ESP_HF_CLIENT_BVRA_EVT:
        ESP_LOGI(TAG, "Voice recognition %s", p->bvra.value ? "on" : "off");
        break;
    case ESP_HF_CLIENT_CIND_BATTERY_LEVEL_EVT:
        ESP_LOGI(TAG, "Phone battery %d/5", p->battery_level.value);
        break;
    case ESP_HF_CLIENT_CIND_SIGNAL_STRENGTH_EVT:
        ESP_LOGI(TAG, "Phone signal %d/5", p->signal_strength.value);
        break;
    case ESP_HF_CLIENT_COPS_CURRENT_OPERATOR_EVT:
        ESP_LOGI(TAG, "Operator: %s", p->cops.name ? p->cops.name : "");
        break;
    case ESP_HF_CLIENT_AT_RESPONSE_EVT:
        ESP_LOGI(TAG, "AT response code %d cme %d", p->at_response.code, p->at_response.cme);
        break;
    default:
        break;
    }
}

/* ------------------------------------------------------------------ GAP */
static void set_scan_mode(void)
{
    esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE,
                             s_pairing ? ESP_BT_GENERAL_DISCOVERABLE : ESP_BT_NON_DISCOVERABLE);
}

static void pair_off(void)
{
    if (s_pairing) ESP_LOGI(TAG, "pairing mode OFF");
    s_pairing = false;
    esp_timer_stop(s_pair_timer);
    set_scan_mode();
    jb_t *e = ev_begin("pairing");
    if (e) jb_bool(e, "active", false);
    ev_send(e);
}

static void pair_timer_cb(void *arg)
{
    pair_off();
}

static void pair_on(int sec)
{
    s_pairing = true;
    esp_timer_stop(s_pair_timer);
    s_pair_until_us = sec ? esp_timer_get_time() + (int64_t)sec * 1000000 : 0;
    if (sec) esp_timer_start_once(s_pair_timer, (uint64_t)sec * 1000000);
    set_scan_mode();
    ESP_LOGI(TAG, "pairing mode ON (%s) - look for \"%s\" on the phone", sec ? "timed" : "unlimited", s_name);
    jb_t *e = ev_begin("pairing");
    if (e) { jb_bool(e, "active", true); jb_int(e, "timeout", sec); }
    ev_send(e);
}

static void gap_cb(esp_bt_gap_cb_event_t ev, esp_bt_gap_cb_param_t *p)
{
    char as[18];
    jb_t *e;
    switch (ev) {
    case ESP_BT_GAP_AUTH_CMPL_EVT:
        addr2str(p->auth_cmpl.bda, as);
        if (p->auth_cmpl.stat == ESP_BT_STATUS_SUCCESS) {
            ESP_LOGI(TAG, "paired/authenticated: %s (%s)", as, p->auth_cmpl.device_name);
            save_peer_name(p->auth_cmpl.bda, (const char *)p->auth_cmpl.device_name);
            if (s_pairing) pair_off();   /* behave like a real headset */
        } else {
            ESP_LOGW(TAG, "authentication failed %s status %d", as, p->auth_cmpl.stat);
        }
        e = ev_begin("device");
        if (e) { jb_str(e, "address", as); jb_bool(e, "paired", p->auth_cmpl.stat == ESP_BT_STATUS_SUCCESS); }
        ev_send(e);
        break;
    case ESP_BT_GAP_CFM_REQ_EVT:
        addr2str(p->cfm_req.bda, as);
        ESP_LOGI(TAG, "pairing request from %s (code %06" PRIu32 "): %s", as, p->cfm_req.num_val,
                 s_pairing ? "accept" : "REJECT (not in pairing mode)");
        esp_bt_gap_ssp_confirm_reply(p->cfm_req.bda, s_pairing);
        break;
    case ESP_BT_GAP_PIN_REQ_EVT: {
        esp_bt_pin_code_t pin = {'0', '0', '0', '0'};
        esp_bt_gap_pin_reply(p->pin_req.bda, s_pairing, 4, pin);
        break;
    }
    case ESP_BT_GAP_KEY_NOTIF_EVT:
        ESP_LOGI(TAG, "passkey %06" PRIu32, p->key_notif.passkey);
        break;
    case ESP_BT_GAP_ACL_CONN_CMPL_STAT_EVT:
        addr2str(p->acl_conn_cmpl_stat.bda, as);
        ESP_LOGI(TAG, "ACL connected %s (stat %d)", as, p->acl_conn_cmpl_stat.stat);
        break;
    case ESP_BT_GAP_ACL_DISCONN_CMPL_STAT_EVT:
        addr2str(p->acl_disconn_cmpl_stat.bda, as);
        ESP_LOGI(TAG, "ACL disconnected %s (reason 0x%x)", as, p->acl_disconn_cmpl_stat.reason);
        break;
    case ESP_BT_GAP_READ_REMOTE_NAME_EVT:
        if (p->read_rmt_name.stat == ESP_BT_STATUS_SUCCESS) {
            save_peer_name(p->read_rmt_name.bda, (const char *)p->read_rmt_name.rmt_name);
        }
        break;
    case ESP_BT_GAP_REMOVE_BOND_DEV_COMPLETE_EVT:
        addr2str(p->remove_bond_dev_cmpl.bda, as);
        ESP_LOGI(TAG, "bond removed %s", as);
        break;
    default:
        break;
    }
}

/* ------------------------------------------------------------- commands */
typedef struct {
    const char *cmd;
    const char *id;
    int argc;
    char **argv;
    char *line_end;     /* end of the raw command line (argv points into it) */
    jb_t j;
} ctx_t;

static void reply_begin(ctx_t *c, bool ok)
{
    jb_begin(&c->j);
    jb_bool(&c->j, "ok", ok);
    jb_str(&c->j, "cmd", c->cmd);
    if (c->id) jb_str(&c->j, "id", c->id);
}

static void reply_err(ctx_t *c, const char *fmt, ...)
{
    char msg[160];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    reply_begin(c, false);
    jb_str(&c->j, "error", msg);
    jb_send(&c->j);
}

static bool hf_connected(void)
{
    return s_hf_state == ESP_HF_CLIENT_CONNECTION_STATE_SLC_CONNECTED;
}

static bool sco_up(void)
{
    return s_hf_audio == ESP_HF_CLIENT_AUDIO_STATE_CONNECTED ||
           s_hf_audio == ESP_HF_CLIENT_AUDIO_STATE_CONNECTED_MSBC;
}

static void dev_obj(jb_t *j, const uint8_t *a)
{
    char as[18], nm[64];
    addr2str(a, as);
    peer_name(a, nm, sizeof(nm));
    jb_item_obj(j);
    jb_str(j, "address", as);
    jb_str(j, "name", nm);
    jb_bool(j, "paired", true);
    bool hf = hf_connected() || s_hf_state == ESP_HF_CLIENT_CONNECTION_STATE_CONNECTED;
    bool c_hf = hf && memcmp(a, s_hf_peer, 6) == 0;
    bool c_a2 = s_a2d_state == ESP_A2D_CONNECTION_STATE_CONNECTED && memcmp(a, s_a2d_peer, 6) == 0;
    jb_bool(j, "connected", c_hf || c_a2);
    jb_arr(j, "profiles");
    if (c_hf) jb_raw(j, "\"HFP\"");
    if (c_a2) jb_raw(j, "%s\"A2DP\"", c_hf ? "," : "");
    jb_end_arr(j);
    jb_end_obj(j);
}

static int bonded(esp_bd_addr_t *list, int max)
{
    int n = esp_bt_gap_get_bond_device_num();
    if (n > max) n = max;
    if (n <= 0) return 0;
    esp_bt_gap_get_bond_device_list(&n, list);
    return n;
}

static bool target_addr(ctx_t *c, int idx, esp_bd_addr_t a)
{
    if (c->argc > idx) {
        if (!str2addr(c->argv[idx], a)) {
            reply_err(c, "bad address %s", c->argv[idx]);
            return false;
        }
        return true;
    }
    if (get_last(a)) return true;
    esp_bd_addr_t list[8];
    if (bonded(list, 8) > 0) {
        memcpy(a, list[0], 6);
        return true;
    }
    reply_err(c, "no address given and no paired device");
    return false;
}

static void c_help(ctx_t *c)
{
    static const char *h[] = {
        "status                     state of BT / HFP / A2DP / audio",
        "list                       paired devices",
        "pair on [sec]              pairing mode (default 120s, 0 = unlimited)",
        "pair off",
        "remove <addr|all>          delete pairing",
        "connect [addr]             connect HFP(+A2DP) (default: last device)",
        "disconnect [addr|all]",
        "audio on|off               open/close SCO audio link",
        "beep [hz] [sec] [vol%] [melody|pulse|sweep|tone]  send to phone as mic (default 1000 1 50 melody)",
        "voice [vol%] [repeat]       send embedded Japanese voice clip (3.4s) to phone",
        "say <text>                 speak Japanese text (kana is most reliable; kanji is converted best-effort)",
        "say test <text>            same without sending: works with no phone, reports speed and memory",
        "beep stop                  stop beep/voice/say",
        "rx on|off                  periodic RX level log",
        "dial <number> | answer | hangup | dtmf <digits> | redial",
        "name [alias]               Bluetooth name (saved)",
        "events on|off | echo on|off | ping | version | reboot",
        "prefix '#<id> ' to get \"id\" back",
    };
    reply_begin(c, true);
    jb_arr(&c->j, "help");
    for (size_t i = 0; i < sizeof(h) / sizeof(h[0]); i++) {
        jb_raw(&c->j, "%s", i ? "," : "");
        jb_esc(&c->j, h[i]);
    }
    jb_end_arr(&c->j);
    jb_send(&c->j);
}

static void c_ping(ctx_t *c)
{
    reply_begin(c, true);
    jb_str(&c->j, "version", VERSION);
    jb_num(&c->j, "uptime", esp_timer_get_time() / 1e6);
    jb_int(&c->j, "free_heap", esp_get_free_heap_size());
    jb_send(&c->j);
}

static void c_status(ctx_t *c)
{
    char as[18];
    reply_begin(c, true);
    jb_obj(&c->j, "adapter");
    addr2str(esp_bt_dev_get_address(), as);
    jb_str(&c->j, "address", as);
    jb_str(&c->j, "name", s_name);
    jb_bool(&c->j, "discoverable", s_pairing);
    jb_end_obj(&c->j);

    jb_obj(&c->j, "pairing");
    jb_bool(&c->j, "active", s_pairing);
    if (s_pairing) {
        if (s_pair_until_us) jb_int(&c->j, "remaining", (s_pair_until_us - esp_timer_get_time()) / 1000000);
        else jb_raw(&c->j, ",\"remaining\":null");
    }
    jb_end_obj(&c->j);

    jb_obj(&c->j, "hfp");
    jb_str(&c->j, "state", hf_state_str(s_hf_state));
    if (s_hf_state != ESP_HF_CLIENT_CONNECTION_STATE_DISCONNECTED) {
        addr2str(s_hf_peer, as);
        jb_str(&c->j, "peer", as);
    }
    jb_str(&c->j, "sco", hf_audio_str(s_hf_audio));
    jb_bool(&c->j, "call", s_call);
    jb_str(&c->j, "callsetup", callsetup_str(s_callsetup));
    jb_end_obj(&c->j);

    jb_obj(&c->j, "a2dp");
    jb_str(&c->j, "state", a2d_state_str(s_a2d_state));
    if (s_a2d_state != ESP_A2D_CONNECTION_STATE_DISCONNECTED) {
        addr2str(s_a2d_peer, as);
        jb_str(&c->j, "peer", as);
    }
    jb_bool(&c->j, "streaming", s_a2d_streaming);
    jb_end_obj(&c->j);

    jb_obj(&c->j, "audio");
    jb_bool(&c->j, "tx_ready", sco_up());
    jb_bool(&c->j, "rx_log", s_rx_log);
    jb_bool(&c->j, "sco_rx_active", s_m_sco.active);
    if (s_m_sco.active) jb_num(&c->j, "sco_rx_db", s_m_sco.last_db);
    jb_bool(&c->j, "a2dp_rx_active", s_m_a2d.active);
    if (s_m_a2d.active) jb_num(&c->j, "a2dp_rx_db", s_m_a2d.last_db);
    jb_bool(&c->j, "beeping", s_beep_on || s_beep_pending);
    jb_bool(&c->j, "speaking", tts_active() || s_say_pending);
    jb_end_obj(&c->j);
    jb_int(&c->j, "free_heap", esp_get_free_heap_size());
    jb_send(&c->j);
}

static void c_list(ctx_t *c)
{
    esp_bd_addr_t list[8];
    int n = bonded(list, 8);
    reply_begin(c, true);
    jb_arr(&c->j, "devices");
    for (int i = 0; i < n; i++) dev_obj(&c->j, list[i]);
    jb_end_arr(&c->j);
    jb_send(&c->j);
}

static void c_pair(ctx_t *c)
{
    const char *a = c->argc > 1 ? c->argv[1] : "on";
    if (!strcmp(a, "on") || !strcmp(a, "start")) {
        int sec = c->argc > 2 ? atoi(c->argv[2]) : 120;
        pair_on(sec);
        reply_begin(c, true);
        jb_bool(&c->j, "pairing", true);
        jb_int(&c->j, "timeout", sec);
        jb_send(&c->j);
    } else if (!strcmp(a, "off") || !strcmp(a, "stop")) {
        pair_off();
        reply_begin(c, true);
        jb_bool(&c->j, "pairing", false);
        jb_send(&c->j);
    } else {
        reply_err(c, "usage: pair on [sec] | pair off");
    }
}

static void c_remove(ctx_t *c)
{
    if (c->argc < 2) {
        reply_err(c, "usage: remove <addr|all>");
        return;
    }
    esp_bd_addr_t list[8];
    int n = 0;
    if (!strcmp(c->argv[1], "all")) {
        n = bonded(list, 8);
    } else if (str2addr(c->argv[1], list[0])) {
        n = 1;
    } else {
        reply_err(c, "bad address");
        return;
    }
    reply_begin(c, true);
    jb_arr(&c->j, "removed");
    for (int i = 0; i < n; i++) {
        char as[18];
        if (memcmp(list[i], s_hf_peer, 6) == 0 && s_hf_state != ESP_HF_CLIENT_CONNECTION_STATE_DISCONNECTED) {
            esp_hf_client_disconnect(list[i]);
        }
        if (memcmp(list[i], s_a2d_peer, 6) == 0 && s_a2d_state != ESP_A2D_CONNECTION_STATE_DISCONNECTED) {
            esp_a2d_sink_disconnect(list[i]);
        }
        esp_bt_gap_remove_bond_device(list[i]);
        addr2str(list[i], as);
        jb_raw(&c->j, "%s\"%s\"", i ? "," : "", as);
    }
    jb_end_arr(&c->j);
    jb_send(&c->j);
}

static void c_connect(ctx_t *c)
{
    esp_bd_addr_t a;
    if (!target_addr(c, 1, a)) return;
    char as[18];
    addr2str(a, as);
    esp_err_t r = esp_hf_client_connect(a);
    ESP_LOGI(TAG, "connecting to %s", as);
    if (r != ESP_OK) {
        reply_err(c, "connect failed: %s", esp_err_to_name(r));
        return;
    }
    reply_begin(c, true);
    jb_str(&c->j, "connecting", as);
    jb_str(&c->j, "note", "result is reported asynchronously (status / events)");
    jb_send(&c->j);
}

static void c_disconnect(ctx_t *c)
{
    int cnt = 0;
    bool all = c->argc < 2 || !strcmp(c->argv[1], "all");
    esp_bd_addr_t a = {0};
    if (!all && !str2addr(c->argv[1], a)) {
        reply_err(c, "bad address");
        return;
    }
    if (s_hf_state != ESP_HF_CLIENT_CONNECTION_STATE_DISCONNECTED && (all || !memcmp(a, s_hf_peer, 6))) {
        esp_hf_client_disconnect(s_hf_peer);
        cnt++;
    }
    if (s_a2d_state != ESP_A2D_CONNECTION_STATE_DISCONNECTED && (all || !memcmp(a, s_a2d_peer, 6))) {
        esp_a2d_sink_disconnect(s_a2d_peer);
        cnt++;
    }
    reply_begin(c, true);
    jb_int(&c->j, "disconnected", cnt);
    jb_send(&c->j);
}

static bool need_hf(ctx_t *c)
{
    if (!hf_connected()) {
        reply_err(c, "HFP not connected");
        return false;
    }
    return true;
}

static void c_audio(ctx_t *c)
{
    if (!need_hf(c)) return;
    bool on = c->argc < 2 || !strcmp(c->argv[1], "on");
    esp_err_t r = on ? esp_hf_client_connect_audio(s_hf_peer) : esp_hf_client_disconnect_audio(s_hf_peer);
    if (r != ESP_OK) {
        reply_err(c, "%s", esp_err_to_name(r));
        return;
    }
    reply_begin(c, true);
    jb_str(&c->j, "sco", on ? (sco_up() ? "already active" : "connecting") : "disconnecting");
    jb_send(&c->j);
}

static void c_beep(ctx_t *c)
{
    if (c->argc > 1 && !strcmp(c->argv[1], "stop")) {
        bool was = s_beep_on || s_beep_pending || tts_active() || s_say_pending;
        s_beep_on = s_beep_pending = false;
        say_cancel();
        reply_begin(c, true);
        jb_bool(&c->j, "stopped", was);
        jb_send(&c->j);
        return;
    }
    float num[3] = {1000, 1, 50};
    int ni = 0;
    pattern_t pat = PAT_MELODY;
    for (int i = 1; i < c->argc; i++) {
        const char *a = c->argv[i];
        bool word = false;
        for (int k = 0; k < 4; k++) {
            if (!strcmp(a, s_pat_names[k])) { pat = (pattern_t)k; word = true; }
        }
        if (word || !strcmp(a, "bt")) continue;
        if (!strcmp(a, "jack")) {
            reply_err(c, "only target 'bt' is supported on ESP32 (no local audio output)");
            return;
        }
        char *end;
        float v = strtof(a, &end);
        if (*end || ni >= 3) {
            reply_err(c, "usage: beep [hz] [sec] [vol%%] [melody|pulse|sweep|tone]");
            return;
        }
        num[ni++] = v;
    }
    float hz = num[0], sec = num[1], vol = num[2];
    if (hz < 20 || hz > 7900 || sec <= 0 || sec > 3600 || vol < 0 || vol > 100) {
        reply_err(c, "range: hz 20..7900, sec 0..3600, vol 0..100");
        return;
    }
    if (!need_hf(c)) return;
    s_beep_on = false;
    say_cancel();
    s_beep_hz = hz;
    s_beep_sec = sec;
    s_beep_vol = vol / 100.0f;
    s_beep_pat = pat;
    s_tx_voice = false;
    reply_begin(c, true);
    jb_obj(&c->j, "playing");
    jb_str(&c->j, "type", "beep");
    jb_str(&c->j, "pattern", s_pat_names[pat]);
    jb_num(&c->j, "hz", hz);
    jb_num(&c->j, "sec", sec);
    jb_num(&c->j, "vol", vol);
    if (sco_up()) {
        beep_start();
        jb_str(&c->j, "sco", "active");
    } else {
        s_beep_pending = true;
        esp_hf_client_connect_audio(s_hf_peer);
        jb_str(&c->j, "sco", "connecting (beep starts when SCO is up)");
    }
    jb_end_obj(&c->j);
    jb_send(&c->j);
}

static void c_voice(ctx_t *c)
{
    float vol = c->argc > 1 ? atof(c->argv[1]) : 100;
    int rep = c->argc > 2 ? atoi(c->argv[2]) : 1;
    if (vol < 0 || vol > 400 || rep < 1 || rep > 100) {
        reply_err(c, "usage: voice [vol%% 0..400] [repeat 1..100]");
        return;
    }
    if (!need_hf(c)) return;
    s_beep_on = false;
    say_cancel();
    s_tx_voice = true;
    s_beep_sec = rep;                 /* repeat count in voice mode */
    s_beep_vol = vol / 100.0f;
    reply_begin(c, true);
    jb_obj(&c->j, "playing");
    jb_str(&c->j, "type", "voice");
    jb_str(&c->j, "text", "こちらはテスト用ヘッドセットです。聞こえますか？");
    jb_num(&c->j, "sec", (double)VOICE_SAMPLES / 16000 * rep);
    jb_num(&c->j, "vol", vol);
    if (sco_up()) {
        beep_start();
        jb_str(&c->j, "sco", "active");
    } else {
        s_beep_pending = true;
        esp_hf_client_connect_audio(s_hf_peer);
        jb_str(&c->j, "sco", "connecting (starts when SCO is up)");
    }
    jb_end_obj(&c->j);
    jb_send(&c->j);
}

static void c_say(ctx_t *c)
{
    if (c->argc < 2) {
        reply_err(c, "usage: say [test] <text>");
        return;
    }
    /* the text is the rest of the line: undo the tokenizer's cuts */
    char *text = c->argv[1];
    for (char *p = text; p < c->line_end; p++) {
        if (!*p || *p == '\t') *p = ' ';
    }
    if (!strncmp(text, "jack ", 5)) {
        reply_err(c, "no audio output on this board (say goes to the phone only)");
        return;
    }
    if (!strncmp(text, "bt ", 3)) text += 3;
    bool dry = !strncmp(text, "test ", 5);     /* synthesize only: works without a phone */
    if (dry) text += 5;
    if (!dry && !need_hf(c)) return;
    s_beep_on = s_beep_pending = false;
    say_cancel();
    for (int i = 0; i < 100 && tts_active(); i++) vTaskDelay(pdMS_TO_TICKS(10));
    const char *sco;
    if (dry || sco_up()) {
        const char *err = say_start(text, dry);
        if (err) {
            reply_err(c, "say: %s", err);
            return;
        }
        sco = dry ? "not used (test)" : "active";
    } else {
        s_say_pending = strdup(text);
        esp_hf_client_connect_audio(s_hf_peer);
        sco = "connecting (starts when SCO is up)";
    }
    reply_begin(c, true);
    jb_obj(&c->j, "playing");
    jb_str(&c->j, "type", "say");
    jb_str(&c->j, "text", text);
    jb_str(&c->j, "sco", sco);
    jb_end_obj(&c->j);
    jb_send(&c->j);
}

static void c_rx(ctx_t *c)
{
    if (c->argc > 1) s_rx_log = !strcmp(c->argv[1], "on");
    reply_begin(c, true);
    jb_bool(&c->j, "rx", s_rx_log);
    jb_send(&c->j);
}

static void simple_result(ctx_t *c, esp_err_t r, const char *key, const char *val)
{
    if (r != ESP_OK) {
        reply_err(c, "%s", esp_err_to_name(r));
        return;
    }
    reply_begin(c, true);
    jb_str(&c->j, key, val);
    jb_send(&c->j);
}

static void c_dial(ctx_t *c)
{
    if (c->argc < 2) { reply_err(c, "usage: dial <number>"); return; }
    if (!need_hf(c)) return;
    simple_result(c, esp_hf_client_dial(c->argv[1]), "dialing", c->argv[1]);
}

static void c_redial(ctx_t *c)
{
    if (!need_hf(c)) return;
    simple_result(c, esp_hf_client_dial(NULL), "redial", "last number");
}

static void c_answer(ctx_t *c)
{
    if (!need_hf(c)) return;
    simple_result(c, esp_hf_client_answer_call(), "answer", "sent");
}

static void c_hangup(ctx_t *c)
{
    if (!need_hf(c)) return;
    simple_result(c, esp_hf_client_reject_call(), "hangup", "sent");
}

static void c_dtmf(ctx_t *c)
{
    if (c->argc < 2) { reply_err(c, "usage: dtmf <digits>"); return; }
    if (!need_hf(c)) return;
    for (const char *p = c->argv[1]; *p; p++) {
        esp_hf_client_send_dtmf(*p);
        vTaskDelay(pdMS_TO_TICKS(150));
    }
    simple_result(c, ESP_OK, "dtmf", c->argv[1]);
}

static void c_name(ctx_t *c)
{
    if (c->argc > 1) {
        char buf[64] = "";
        for (int i = 1; i < c->argc; i++) {
            if (i > 1) strlcat(buf, " ", sizeof(buf));
            strlcat(buf, c->argv[i], sizeof(buf));
        }
        strlcpy(s_name, buf, sizeof(s_name));
        esp_bt_gap_set_device_name(s_name);
        nvs_put_str("name", s_name);
    }
    reply_begin(c, true);
    jb_str(&c->j, "name", s_name);
    jb_send(&c->j);
}

static void c_flag(ctx_t *c, volatile bool *flag, const char *key)
{
    if (c->argc > 1) *flag = !strcmp(c->argv[1], "on");
    reply_begin(c, true);
    jb_bool(&c->j, key, *flag);
    jb_send(&c->j);
}

static void c_reboot(ctx_t *c)
{
    reply_begin(c, true);
    jb_bool(&c->j, "rebooting", true);
    jb_send(&c->j);
    vTaskDelay(pdMS_TO_TICKS(200));
    esp_restart();
}

static void handle_line(char *line)
{
    char *argv[12];
    int argc = 0;
    char *line_end = line + strlen(line);
    for (char *t = strtok(line, " \t"); t && argc < 12; t = strtok(NULL, " \t")) argv[argc++] = t;
    if (!argc) return;
    ctx_t c = {0};
    if (argv[0][0] == '#') {
        c.id = argv[0] + 1;
        memmove(argv, argv + 1, sizeof(char *) * (--argc));
        if (!argc) return;
    }
    for (char *p = argv[0]; *p; p++) *p = (char)tolower((unsigned char)*p);
    c.cmd = argv[0];
    c.argc = argc;
    c.argv = argv;
    c.line_end = line_end;
    const char *k = c.cmd;
    if (!strcmp(k, "help")) c_help(&c);
    else if (!strcmp(k, "ping") || !strcmp(k, "version")) c_ping(&c);
    else if (!strcmp(k, "status")) c_status(&c);
    else if (!strcmp(k, "list")) c_list(&c);
    else if (!strcmp(k, "pair")) c_pair(&c);
    else if (!strcmp(k, "remove") || !strcmp(k, "unpair")) c_remove(&c);
    else if (!strcmp(k, "connect")) c_connect(&c);
    else if (!strcmp(k, "disconnect")) c_disconnect(&c);
    else if (!strcmp(k, "audio")) c_audio(&c);
    else if (!strcmp(k, "beep")) c_beep(&c);
    else if (!strcmp(k, "stop")) { char *a[] = {"beep", "stop"}; c.argc = 2; c.argv = a; c_beep(&c); }
    else if (!strcmp(k, "rx")) c_rx(&c);
    else if (!strcmp(k, "voice")) c_voice(&c);
    else if (!strcmp(k, "say")) c_say(&c);
    else if (!strcmp(k, "dial")) c_dial(&c);
    else if (!strcmp(k, "redial")) c_redial(&c);
    else if (!strcmp(k, "answer")) c_answer(&c);
    else if (!strcmp(k, "hangup")) c_hangup(&c);
    else if (!strcmp(k, "dtmf")) c_dtmf(&c);
    else if (!strcmp(k, "name")) c_name(&c);
    else if (!strcmp(k, "events")) c_flag(&c, &s_events, "events");
    else if (!strcmp(k, "echo")) c_flag(&c, &s_echo, "echo");
    else if (!strcmp(k, "reboot")) c_reboot(&c);
    else reply_err(&c, "unknown command '%s' (try help)", k);
}

static void console_task(void *arg)
{
    char line[CMD_LINE_MAX];
    int n = 0;
    uint8_t ch;
    while (1) {
        if (uart_read_bytes(CON_UART, &ch, 1, portMAX_DELAY) != 1) continue;
        if (ch == '\r' || ch == '\n') {
            if (s_echo) out_line("");
            line[n] = 0;
            if (n) handle_line(line);
            n = 0;
        } else if (ch == 8 || ch == 127) {
            if (n) {
                n--;
                if (s_echo) { fputs("\b \b", stdout); fflush(stdout); }
            }
        } else if (ch >= 32 && n < CMD_LINE_MAX - 1) {
            line[n++] = (char)ch;
            if (s_echo) { fputc(ch, stdout); fflush(stdout); }
        }
    }
}

/* ------------------------------------------------------------------ main */
static void autoconnect_task(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS(2000));
    esp_bd_addr_t a;
    if (get_last(a) && !addr_is_zero(a) && s_hf_state == ESP_HF_CLIENT_CONNECTION_STATE_DISCONNECTED) {
        char as[18];
        addr2str(a, as);
        ESP_LOGI(TAG, "auto-connect to last device %s", as);
        esp_hf_client_connect(a);
    }
    vTaskDelete(NULL);
}

void app_main(void)
{
    s_out_mtx = xSemaphoreCreateMutex();
    s_ev_mtx = xSemaphoreCreateMutex();

    esp_err_t r = nvs_flash_init();
    if (r == ESP_ERR_NVS_NO_FREE_PAGES || r == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        r = nvs_flash_init();
    }
    ESP_ERROR_CHECK(r);
    nvs_get_s("name", s_name, sizeof(s_name));

    ESP_ERROR_CHECK(uart_driver_install(CON_UART, 1024, 0, 0, NULL, 0));

    ESP_ERROR_CHECK(esp_bt_controller_mem_release(ESP_BT_MODE_BLE));
    esp_bt_controller_config_t bt_cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_bt_controller_init(&bt_cfg));
    ESP_ERROR_CHECK(esp_bt_controller_enable(ESP_BT_MODE_CLASSIC_BT));
    esp_bluedroid_config_t bd_cfg = BT_BLUEDROID_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_bluedroid_init_with_cfg(&bd_cfg));
    ESP_ERROR_CHECK(esp_bluedroid_enable());

    esp_bt_gap_register_callback(gap_cb);
    esp_bt_gap_set_device_name(s_name);
    esp_bt_sp_param_t pt = ESP_BT_SP_IOCAP_MODE;
    esp_bt_io_cap_t iocap = ESP_BT_IO_CAP_NONE;
    esp_bt_gap_set_security_param(pt, &iocap, sizeof(iocap));

    esp_hf_client_register_callback(hf_cb);
    ESP_ERROR_CHECK(esp_hf_client_init());

    esp_a2d_register_callback(a2d_cb);
    esp_a2d_sink_register_data_callback(a2d_data_cb);
    ESP_ERROR_CHECK(esp_a2d_sink_init());

    esp_bt_cod_t cod = {0};
    cod.major = ESP_BT_COD_MAJOR_DEV_AV;
    cod.minor = 0x01;  /* wearable headset */
    cod.service = (ESP_BT_COD_SRVC_AUDIO | ESP_BT_COD_SRVC_TELEPHONY | ESP_BT_COD_SRVC_RENDERING);
    esp_bt_gap_set_cod(cod, ESP_BT_SET_COD_ALL);

    const esp_timer_create_args_t ta = {.callback = pair_timer_cb, .name = "pair"};
    esp_timer_create(&ta, &s_pair_timer);
    set_scan_mode();

    char as[18];
    addr2str(esp_bt_dev_get_address(), as);
    ESP_LOGI(TAG, "EmuBT %s ready: name \"%s\" address %s. type 'help'", VERSION, s_name, as);

    xTaskCreate(console_task, "console", 7168, NULL, 5, NULL);
    xTaskCreate(meter_task, "meter", 4096, NULL, 4, NULL);
    xTaskCreate(autoconnect_task, "autocon", 3072, NULL, 3, NULL);
}
