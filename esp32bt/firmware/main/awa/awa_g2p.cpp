// Awa-G2P Ultra-Tiny Cross-Platform Japanese Kanji G2P Engine (Zero-STL C++20, ~34 KB!)
// Build-time feature flags:
//   -DG2P_STANDALONE : Cross-platform standalone <=9.5 KB .ag2f model (ZERO OS dependencies!)
//   -DG2P_CFSTRING   : macOS/iOS native CoreFoundation CFStringTokenizer (0-byte model!)
//   -DG2P_WIN_IME    : Windows native IFELanguage (MSIME.Japan COM, 0-byte model!)
//   -DG2P_EXT_CMD    : Linux/POSIX/Windows external G2P command (e.g. mecab -Oyomi, 0-byte model!)
//   -DG2P_HYBRID     : Combines standalone + platform-native + external backend selectable at runtime
// Usage:
//   ./awa-g2p <model.ag2f|cf|win|ext:cmd> <japanese_text>   -> prints accented Katakana to stdout
#ifdef AWA_WASM
#include "awa_wasm_shim.h"
#define HAS_STANDALONE 1
#define HAS_CFSTRING 0
#define HAS_WIN_IME 0
#define HAS_EXT_CMD 0
#else
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#if !defined(G2P_STANDALONE) && !defined(G2P_CFSTRING) && !defined(G2P_WIN_IME) && !defined(G2P_EXT_CMD) && !defined(G2P_HYBRID)
#define G2P_STANDALONE 1
#endif
#if defined(G2P_HYBRID)
#define HAS_STANDALONE 1
#if defined(__APPLE__)
#define HAS_CFSTRING 1
#else
#define HAS_CFSTRING 0
#endif
#if defined(_WIN32)
#define HAS_WIN_IME 1
#else
#define HAS_WIN_IME 0
#endif
#define HAS_EXT_CMD 1
#else
#if defined(G2P_STANDALONE)
#define HAS_STANDALONE 1
#else
#define HAS_STANDALONE 0
#endif
#if defined(G2P_CFSTRING)
#define HAS_CFSTRING 1
#else
#define HAS_CFSTRING 0
#endif
#if defined(G2P_WIN_IME)
#define HAS_WIN_IME 1
#else
#define HAS_WIN_IME 0
#endif
#if defined(G2P_EXT_CMD)
#define HAS_EXT_CMD 1
#else
#define HAS_EXT_CMD 0
#endif
#endif

#if HAS_CFSTRING
#include <CoreFoundation/CoreFoundation.h>
#endif
#if HAS_WIN_IME
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <msime.h>
#endif
#if defined(_WIN32)
#define AWA_POPEN _popen
#define AWA_PCLOSE _pclose
#else
#define AWA_POPEN popen
#define AWA_PCLOSE pclose
#endif
#endif

template <typename T>
struct Vec {
    T* d = nullptr;
    int n = 0, cap = 0;
    ~Vec() { std::free(d); }
    void reserve(int c) {
        if (c > cap) {
            int nc = cap ? cap * 2 : 64;
            while (nc < c) nc *= 2;
            d = (T*)std::realloc(d, (size_t)nc * sizeof(T));
            cap = nc;
        }
    }
    void resize(int m) { reserve(m); if (m > n) std::memset((void*)(d + n), 0, (size_t)(m - n) * sizeof(T)); n = m; }
    void push(T v) { if (n == cap) reserve(n + 1); d[n++] = v; }
    T& operator[](int i) { return d[i]; }
    const T& operator[](int i) const { return d[i]; }
};

static void utf8_to_cp(const char* s, Vec<uint32_t>& out) {
    const uint8_t* p = (const uint8_t*)s;
    while (*p) {
        uint32_t c = *p;
        if (c < 0x80) { out.push(c); p++; }
        else if ((c & 0xE0) == 0xC0 && p[1]) { out.push(((c & 0x1F) << 6) | (p[1] & 0x3F)); p += 2; }
        else if ((c & 0xF0) == 0xE0 && p[1] && p[2]) { out.push(((c & 0x0F) << 12) | ((p[1] & 0x3F) << 6) | (p[2] & 0x3F)); p += 3; }
        else if ((c & 0xF8) == 0xF0 && p[1] && p[2] && p[3]) { out.push(((c & 0x07) << 18) | ((p[1] & 0x3F) << 12) | ((p[2] & 0x3F) << 6) | (p[3] & 0x3F)); p += 4; }
        else p++;
    }
}

static void cp_to_utf8(uint32_t c, Vec<char>& out) {
    if (c < 0x80) { out.push((char)c); }
    else if (c < 0x800) { out.push((char)(0xC0 | (c >> 6))); out.push((char)(0x80 | (c & 0x3F))); }
    else if (c < 0x10000) { out.push((char)(0xE0 | (c >> 12))); out.push((char)(0x80 | ((c >> 6) & 0x3F))); out.push((char)(0x80 | (c & 0x3F))); }
    else { out.push((char)(0xF0 | (c >> 18))); out.push((char)(0x80 | ((c >> 12) & 0x3F))); out.push((char)(0x80 | ((c >> 6) & 0x3F))); out.push((char)(0x80 | (c & 0x3F))); }
}

static bool is_kanji(uint32_t c) { return (c >= 0x4E00 && c <= 0x9FFF) || c == 0x3005; }
static bool is_hira(uint32_t c) { return c >= 0x3041 && c <= 0x3096; }
static bool is_kata(uint32_t c) { return (c >= 0x30A1 && c <= 0x30FA) || c == 0x30FC; }
static bool is_alpha_u(uint32_t c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); }
static char to_lower_c(uint32_t c) { return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : (char)c; }
static bool is_vowel_c(char c) { return c=='a'||c=='e'||c=='i'||c=='o'||c=='u'||c=='y'; }
static int vowel_idx(char c) {
    if (c=='a') return 0; if (c=='i') return 1; if (c=='u') return 2; if (c=='e') return 3; if (c=='o') return 4;
    return -1;
}

static void push_utf8_cp(const char* s, Vec<uint32_t>& out) {
    Vec<uint32_t> tmp; utf8_to_cp(s, tmp);
    for (int i = 0; i < tmp.n; i++) out.push(tmp[i]);
}

// Algorithmic Katakana CV syllable emitter (zero pointer-table bloat!)
// c: 'k','g','s','z','t','d','n','h','b','p','m','r','y','w','f','v','j','c','l','x'
static bool emit_cv(char c, int v, Vec<uint32_t>& out) {
    if (v < 0 || v > 4) return false;
    static const uint16_t ROWS[12][5] = {
        {0x30AB,0x30AD,0x30AF,0x30B1,0x30B3}, // 0: k カキクケコ
        {0x30AC,0x30AE,0x30B0,0x30B2,0x30B4}, // 1: g ガギグゲゴ
        {0x30B5,0x30B7,0x30B9,0x30BB,0x30BD}, // 2: s サシスセソ
        {0x30B6,0x30B8,0x30BA,0x30BC,0x30BE}, // 3: z ザジズゼゾ
        {0x30BF,0x30C1,0x30C4,0x30C6,0x30C8}, // 4: t タチツテト
        {0x30C0,0x30C2,0x30C5,0x30C7,0x30C9}, // 5: d ダヂヅデド
        {0x30CA,0x30CB,0x30CC,0x30CD,0x30CE}, // 6: n ナニヌネノ
        {0x30CF,0x30D2,0x30D5,0x30D8,0x30DB}, // 7: h ハヒフヘホ
        {0x30D0,0x30D3,0x30D6,0x30D9,0x30DC}, // 8: b バビブベボ
        {0x30D1,0x30D4,0x30D7,0x30DA,0x30DD}, // 9: p パピプペポ
        {0x30DE,0x30DF,0x30E0,0x30E1,0x30E2}, // 10: m マミムメモ
        {0x30E9,0x30EA,0x30EB,0x30EC,0x30ED}, // 11: r/l ラリルレロ
    };
    static const uint16_t SM_V[5] = {0x30A1,0x30A3,0x30A5,0x30A7,0x30A9}; // ァィゥェォ
    if (c == 'c') c = (v == 1 || v == 3) ? 's' : 'k';
    if (c == 'l') c = 'r';
    if (c == 't' && v == 1) { out.push(0x30C6); out.push(0x30A3); return true; } // ti -> ティ
    if (c == 't' && v == 2) { out.push(0x30C8); out.push(0x30A5); return true; } // tu -> トゥ
    if (c == 'd' && v == 1) { out.push(0x30C7); out.push(0x30A3); return true; } // di -> ディ
    if (c == 'd' && v == 2) { out.push(0x30C9); out.push(0x30A5); return true; } // du -> ドゥ
    if (c == 'y') {
        static const uint16_t YV[5] = {0x30E4,0x30A4,0x30E6,0x30A4,0x30E8};
        out.push(YV[v]); if (v == 3) out.push(0x30A7); return true;
    }
    if (c == 'w') {
        if (v == 0) out.push(0x30EF);
        else if (v == 2) out.push(0x30A6);
        else { out.push(0x30A6); out.push(SM_V[v]); }
        return true;
    }
    if (c == 'f') { out.push(0x30D5); if (v != 2) out.push(SM_V[v]); return true; }
    if (c == 'v') { out.push(0x30F4); if (v != 2) out.push(SM_V[v]); return true; }
    if (c == 'j') {
        out.push(0x30B8);
        if (v == 0) out.push(0x30E3); else if (v == 2) out.push(0x30E5); else if (v == 3) out.push(0x30A7); else if (v == 4) out.push(0x30E7);
        return true;
    }
    if (c == 'x') { out.push(0x30AF); return emit_cv('s', v, out); }
    static const char KEYS[12] = {'k','g','s','z','t','d','n','h','b','p','m','r'};
    for (int r = 0; r < 12; r++) if (KEYS[r] == c) { out.push(ROWS[r][v]); return true; }
    return false;
}

static bool emit_yoon(char c, int v, Vec<uint32_t>& out) {
    static const uint16_t SM_Y[5] = {0x30E3,0,0x30E5,0x30A7,0x30E7}; // ャ, -, ュ, ェ, ョ
    if (v == 1 || v < 0 || v > 4) return false;
    if (c == 'j') return emit_cv('j', v, out);
    if (c == 'c') c = 't';
    if (c == 'l') c = 'r';
    if (c == 'f' || c == 'v') { out.push(c=='f'?0x30D5:0x30F4); out.push(SM_Y[v]); return true; }
    if (c == 't') { out.push(0x30C1); out.push(SM_Y[v]); return true; }
    if (c == 'd') { out.push(0x30C2); out.push(SM_Y[v]); return true; }
    if (!emit_cv(c, 1, out)) return false;
    out.push(SM_Y[v]);
    return true;
}

// Compact 0-byte-model English/Romaji/Acronym -> Katakana converter
static void ascii_subword_to_kata(const char* orig, int n, Vec<uint32_t>& out) {
    if (n <= 0) return;
    static const char* const ALPHA_SPELL[26] = {
        "エー","ビー","シー","ディー","イー","エフ","ジー","エイチ","アイ","ジェー","ケー","エル","エム",
        "エヌ","オー","ピー","キュー","アール","エス","ティー","ユー","ブイ","ダブリュー","エックス","ワイ","ゼット"
    };
    bool has_v = false, all_up = true;
    for (int i = 0; i < n; i++) {
        char lc = to_lower_c((uint32_t)(unsigned char)orig[i]);
        if (is_vowel_c(lc)) has_v = true;
        if (!(orig[i] >= 'A' && orig[i] <= 'Z')) all_up = false;
    }
    if (n == 1 || !has_v || (all_up && n <= 3)) {
        for (int i = 0; i < n; i++) {
            int idx = to_lower_c((uint32_t)(unsigned char)orig[i]) - 'a';
            if (idx >= 0 && idx < 26) push_utf8_cp(ALPHA_SPELL[idx], out);
        }
        return;
    }

    char w[128];
    int wn = n < 127 ? n : 127;
    for (int i = 0; i < wn; i++) w[i] = to_lower_c((uint32_t)(unsigned char)orig[i]);
    w[wn] = '\0';

    static const uint16_t VOWEL_K[5] = {0x30A2,0x30A4,0x30A6,0x30A8,0x30AA};
    static const uint16_t CODA_K[26] = {
        0x30A2,0x30D6,0x30AF,0x30C9,0x30A8,0x30D5,0x30B0,0,0x30A4,0x30B8,0x30AF,0x30EB,0x30E0,
        0x30F3,0x30AA,0x30D7,0x30AF,0x30EB,0x30B9,0x30C8,0x30A6,0x30D6,0x30A6,0,0x30A4,0x30BA
    };

    for (int i = 0; i < wn; ) {
        int rem = wn - i;
        char c0 = w[i], c1 = rem > 1 ? w[i+1] : 0, c2 = rem > 2 ? w[i+2] : 0;
        // 4-char: tion/sion -> ション, ltsu/xtsu -> ッ
        if (rem >= 4 && (c0=='t'||c0=='s') && std::memcmp(w+i+1, "ion", 3)==0) { push_utf8_cp("ション", out); i += 4; continue; }
        if (rem >= 4 && (c0=='l'||c0=='x') && std::memcmp(w+i+1, "tsu", 3)==0) { out.push(0x30C3); i += 4; continue; }
        // tch -> ッ + ch
        if (rem >= 3 && c0=='t' && c1=='c' && c2=='h') { out.push(0x30C3); i++; continue; }
        // ght -> ト
        if (rem >= 3 && c0=='g' && c1=='h' && c2=='t') { out.push(0x30C8); i += 3; continue; }
        if (rem >= 3 && (c0=='l'||c0=='x') && c1=='t' && c2=='u') { out.push(0x30C3); i += 3; continue; }
        // Double consonants
        if (rem >= 2 && c0 == c1 && !is_vowel_c(c0)) {
            if (c0 == 'n') { out.push(0x30F3); i++; continue; }
            if (c0 == 'l' || c0 == 'm' || c0 == 'r' || c0 == 'f') { i++; continue; }
            if (rem >= 3 && (is_vowel_c(c2) || c2=='h' || c2=='y' || c2=='r')) out.push(0x30C3);
            i++; continue;
        }
        // Digraph + vowel: sh/ch/ts/th/ph/wh/qu
        if (rem >= 2) {
            int v2 = vowel_idx(c2);
            if (c0=='s' && c1=='h') {
                if (v2 >= 0) { if (v2==1) out.push(0x30B7); else emit_yoon('s', v2, out); i += 3; continue; }
                push_utf8_cp("シュ", out); i += 2; continue;
            }
            if (c0=='c' && c1=='h') {
                if (v2 >= 0) { if (v2==1) out.push(0x30C1); else emit_yoon('t', v2, out); i += 3; continue; }
                out.push(0x30C1); i += 2; continue;
            }
            if (c0=='t' && c1=='s' && v2 >= 0) {
                static const uint16_t SM_V[5] = {0x30A1,0x30A3,0,0x30A7,0x30A9};
                out.push(0x30C4); if (SM_V[v2]) out.push(SM_V[v2]); i += 3; continue;
            }
            if (c0=='t' && c1=='h') {
                if (v2 >= 0) { emit_cv(v2==3 && rem==3 ? 'z' : 's', v2==3 && rem==3 ? 0 : v2, out); i += 3; continue; }
                out.push(0x30B9); i += 2; continue;
            }
            if (c0=='p' && c1=='h') {
                if (v2 >= 0) { emit_cv('f', v2, out); i += 3; continue; }
                out.push(0x30D5); i += 2; continue;
            }
            if (c0=='w' && c1=='h' && v2 >= 0) {
                if (v2 == 4) out.push(0x30DB); else emit_cv('w', v2, out);
                i += 3; continue;
            }
            if (c0=='q' && c1=='u') {
                out.push(0x30AF);
                if (v2 >= 0 && v2 != 2) emit_cv('w', v2, out);
                i += (v2 >= 0 ? 3 : 2); continue;
            }
            // Yōon: C + y + V
            if (c1=='y' && v2 >= 0 && emit_yoon(c0, v2, out)) { i += 3; continue; }
            // Consonant + y (as vowel 'i', e.g. python -> ピソン, tiny -> ティニ, happy -> ハッピ)
            if (c1=='y' && v2 < 0 && emit_cv(c0, 1, out)) { i += 2; continue; }
            // English digraphs: ck, ng, ee, oo
            if (c0=='c' && c1=='k') { out.push(0x30AF); i += 2; continue; }
            if (c0=='n' && c1=='g' && v2 < 0) { out.push(0x30F3); out.push(0x30B0); i += 2; continue; }
            if (c0=='e' && c1=='e') { out.push(0x30A4); out.push(0x30FC); i += 2; continue; }
            if (c0=='o' && c1=='o') { out.push(0x30A6); out.push(0x30FC); i += 2; continue; }
            // Standard CV syllable
            int v1 = vowel_idx(c1);
            if (v1 >= 0 && emit_cv(c0, v1, out)) { i += 2; continue; }
        }
        // Single vowel or coda consonant
        int v0 = vowel_idx(c0);
        if (v0 >= 0) { out.push(VOWEL_K[v0]); i++; continue; }
        if (c0 == 'r' && i > 0 && is_vowel_c(w[i-1]) && (i + 1 >= wn || !is_vowel_c(w[i+1]))) {
            out.push(0x30FC); i++; continue;
        }
        if (c0 == 'x') { out.push(0x30AF); out.push(0x30B9); i++; continue; }
        int idx = c0 - 'a';
        if (idx >= 0 && idx < 26 && CODA_K[idx]) out.push(CODA_K[idx]);
        i++;
    }
}

// Compact Japanese Arabic numerals -> Katakana + English/Romaji -> Katakana + 々 expansion
static void norm_text(const char* in_utf8, Vec<uint32_t>& out) {
    Vec<uint32_t> raw; utf8_to_cp(in_utf8, raw);
    for (int i = 0; i < raw.n; i++) {
        uint32_t c = raw[i];
        if (c >= 0xFF10 && c <= 0xFF19) raw[i] = '0' + (c - 0xFF10);
        else if (c >= 0xFF21 && c <= 0xFF3A) raw[i] = 'A' + (c - 0xFF21);
        else if (c >= 0xFF41 && c <= 0xFF5A) raw[i] = 'a' + (c - 0xFF41);
    }
    static const char* const DIG_K[10] = {"ゼロ","イチ","ニ","サン","ヨン","ゴ","ロク","ナナ","ハチ","キュー"};
    auto push_four = [&](int v) {
        static const int U[4] = {1000,100,10,1};
        static const char* const UK[4] = {"セン","ヒャク","ジュー",""};
        for (int i = 0; i < 4; i++) {
            int q = v / U[i]; v %= U[i];
            if (q) { if (!(q == 1 && UK[i][0])) push_utf8_cp(DIG_K[q], out); if (UK[i][0]) push_utf8_cp(UK[i], out); }
        }
    };
    for (int i = 0; i < raw.n; ) {
        uint32_t c = raw[i];
        if (c >= '0' && c <= '9') {
            uint64_t val = 0; int len = 0; bool lead0 = (c == '0');
            int j = i;
            while (j < raw.n) {
                uint32_t x = raw[j];
                if (x >= '0' && x <= '9') { if (len < 12) val = val * 10 + (x - '0'); len++; j++; }
                else if (x == ',' && j + 1 < raw.n && raw[j + 1] >= '0' && raw[j + 1] <= '9') j++;
                else break;
            }
            if (len > 12 || (len > 1 && lead0)) {
                for (int k = i; k < j; k++) if (raw[k] >= '0' && raw[k] <= '9') push_utf8_cp(DIG_K[raw[k] - '0'], out);
            } else if (val == 0) { push_utf8_cp(DIG_K[0], out); }
            else {
                uint64_t oku = val / 100000000ULL; val %= 100000000ULL;
                uint64_t man = val / 10000ULL; val %= 10000ULL;
                if (oku) { push_four((int)oku); push_utf8_cp("オク", out); }
                if (man) { push_four((int)man); push_utf8_cp("マン", out); }
                if (val) push_four((int)val);
            }
            if (j + 1 < raw.n && raw[j] == '.' && raw[j + 1] >= '0' && raw[j + 1] <= '9') {
                push_utf8_cp("テン", out);
                j++;
                while (j < raw.n && raw[j] >= '0' && raw[j] <= '9') { push_utf8_cp(DIG_K[raw[j] - '0'], out); j++; }
            }
            i = j; continue;
        }
        if (is_alpha_u(c)) {
            int j = i;
            while (j < raw.n && is_alpha_u(raw[j])) j++;
            int s = i;
            while (s < j) {
                int e = s + 1;
                while (e < j) {
                    bool prev_lo = (raw[e - 1] >= 'a' && raw[e - 1] <= 'z');
                    bool cur_up  = (raw[e] >= 'A' && raw[e] <= 'Z');
                    bool nxt_lo  = (e + 1 < j && raw[e + 1] >= 'a' && raw[e + 1] <= 'z');
                    if (prev_lo && cur_up) break;
                    if (cur_up && nxt_lo && e - s >= 2) break;
                    e++;
                }
                char buf[128];
                int n = (e - s < 127) ? (e - s) : 127;
                for (int k = 0; k < n; k++) buf[k] = (char)raw[s + k];
                ascii_subword_to_kata(buf, n, out);
                s = e;
            }
            if (j + 1 < raw.n && (raw[j] == ' ' || raw[j] == '-') && is_alpha_u(raw[j + 1])) {
                out.push('/');
                j++;
            }
            i = j; continue;
        }
        if (c == 0x3005 && out.n > 0 && is_kanji(out[out.n - 1])) out.push(out[out.n - 1]);
        else out.push(c);
        i++;
    }
}

#if HAS_STANDALONE
// ---------------- Standalone Ultra-Tiny .ag2f (<= 9.5 KB) Backend ----------------
static constexpr int N_KANA = 92;
static constexpr int CDF_TOT = 16384;
static uint32_t kana_id_to_cp(int id) { return id == 91 ? 0x30FCu : (0x30A0u + (uint32_t)id); }

static void build_cdf_from_w(const double* w, int n, int64_t* cdf) {
    double tot = 0; for (int i = 0; i < n; i++) tot += w[i];
    Vec<int64_t> f; f.resize(n);
    int64_t s = 0; int best = 0;
    for (int i = 0; i < n; i++) {
        int64_t c = (tot > 0) ? (int64_t)std::llround(w[i] / tot * (CDF_TOT - n)) : 1;
        if (c < 1) c = 1;
        f[i] = c; s += c;
        if (c > f[best]) best = i;
    }
    f[best] += CDF_TOT - s;
    if (f[best] < 1) {
        s = 0;
        for (int i = 0; i < n; i++) { if (f[i] < 1) f[i] = 1; s += f[i]; if (f[i] > f[best]) best = i; }
        f[best] += CDF_TOT - s;
    }
    cdf[0] = 0;
    for (int i = 0; i < n; i++) cdf[i + 1] = cdf[i] + f[i];
}

static void build_u8_cdf(const uint8_t* q, int n, int64_t* cdf) {
    Vec<double> w; w.resize(n);
    for (int i = 0; i < n; i++) w[i] = (double)q[i] * (double)q[i];
    build_cdf_from_w(w.d, n, cdf);
}

static void build_geom_cdf(int n, uint8_t ab, int64_t* cdf) {
    double alpha = 0.002 * std::exp(((double)ab / 255.0) * std::log(250.0));
    Vec<double> w; w.resize(n);
    for (int i = 0; i < n; i++) w[i] = std::exp(-alpha * i);
    build_cdf_from_w(w.d, n, cdf);
}

struct ArithDec {
    const uint8_t* buf;
    int bi = 0, nb = 0;
    int64_t lo = 0, hi = (1LL << 30) - 1, val = 0;
    void init(const uint8_t* b, int len) {
        buf = b; bi = 0; nb = len * 8; lo = 0; hi = (1LL << 30) - 1; val = 0;
        for (int i = 0; i < 30; i++) val = (val << 1) | next_bit();
    }
    int64_t next_bit() {
        if (bi < nb) { int bit = (buf[bi >> 3] >> (7 - (bi & 7))) & 1; bi++; return bit; }
        return 0;
    }
    int decode(const int64_t* cdf, int ns) {
        constexpr int64_t HALF = 1LL << 29, QTR = 1LL << 28;
        int64_t rng = hi - lo + 1;
        int64_t sc = ((val - lo + 1) * CDF_TOT - 1) / rng;
        int l = 0, r = ns - 1;
        while (l < r) { int mid = (l + r + 1) >> 1; if (cdf[mid] <= sc) l = mid; else r = mid - 1; }
        hi = lo + (rng * cdf[l + 1]) / CDF_TOT - 1;
        lo = lo + (rng * cdf[l]) / CDF_TOT;
        for (;;) {
            if (hi < HALF) {}
            else if (lo >= HALF) { val -= HALF; lo -= HALF; hi -= HALF; }
            else if (lo >= QTR && hi < 3 * QTR) { val -= QTR; lo -= QTR; hi -= QTR; }
            else break;
            lo <<= 1; hi = (hi << 1) | 1; val = (val << 1) | next_bit();
        }
        return l;
    }
};

static uint16_t rd16(const uint8_t* b, int& at) { uint16_t v = (uint16_t)b[at] | ((uint16_t)b[at + 1] << 8); at += 2; return v; }

static uint32_t ctx_hash16(int tag, uint32_t cp_p, uint32_t cp_c, uint32_t cp_n) {
    uint64_t h = (uint64_t)tag * 0x9E3779B97F4A7C15ULL
               + (uint64_t)(cp_p + 1) * 0xBF58476D1CE4E5B9ULL
               + (uint64_t)(cp_c + 1) * 0x94D049BB133111EBULL
               + (uint64_t)(cp_n + 1) * 0x517CC1B727220A95ULL;
    h ^= h >> 30; h *= 0xBF58476D1CE4E5B9ULL;
    h ^= h >> 27; h *= 0x94D049BB133111EBULL;
    h ^= h >> 31;
    return (uint32_t)(h & 0xFFFFu);
}

struct BitReader {
    const uint8_t* d;
    int bi = 0, nb = 0;
    void init(const uint8_t* p, int len) { d = p; bi = 0; nb = len * 8; }
    int get_bit() { if (bi < nb) { int b = (d[bi >> 3] >> (7 - (bi & 7))) & 1; bi++; return b; } return 0; }
    uint32_t get_bits(int n) { uint32_t v = 0; for (int i = 0; i < n; i++) v = (v << 1) | (uint32_t)get_bit(); return v; }
    void get_gr(int cnt, int k, uint32_t base_off, Vec<uint32_t>& out) {
        out.resize(cnt);
        int prev = -1;
        for (int i = 0; i < cnt; i++) {
            int q = 0; while (get_bit() == 1) q++;
            int r = (int)get_bits(k);
            prev += 1 + ((q << k) | r);
            out[i] = (uint32_t)prev + base_off;
        }
    }
};

static int bsearch_u32(const Vec<uint32_t>& a, uint32_t key) {
    int l = 0, r = a.n - 1;
    while (l <= r) { int m = (l + r) >> 1; if (a[m] == key) return m; if (a[m] < key) l = m + 1; else r = m - 1; }
    return -1;
}

struct G2PModel {
    Vec<uint32_t> cps, r_buf, ov2_keys, ov3_keys, ac_keys;
    Vec<uint8_t> k_nc, ov3_vals, ac_vals;
    Vec<int> k_off, r_off, r_len;
    Vec<uint16_t> k_rids;

    bool load_mem(const uint8_t* dp, int sz) {
        if (sz < 44 || std::memcmp(dp, "AG2U", 4) != 0) return false;
        int at = 4;
        int n_k = rd16(dp, at);
        int ns[4] = { rd16(dp, at), rd16(dp, at), rd16(dp, at), rd16(dp, at) };
        int n_suf = rd16(dp, at), n_rid = rd16(dp, at);
        int n_ib[4]; n_ib[0] = rd16(dp, at); n_ib[1] = rd16(dp, at); n_ib[2] = rd16(dp, at);
        n_ib[3] = n_rid - n_ib[0] - n_ib[1] - n_ib[2];
        int n_ov2 = rd16(dp, at), n_ov3 = rd16(dp, at), n_ac = rd16(dp, at), n_gr = rd16(dp, at);
        (void)rd16(dp, at);
        int k_cp = dp[at++], k_ov2 = dp[at++], k_ov3 = dp[at++], k_ac = dp[at++];

        const uint8_t* pr_q = dp + at; at += 8;
        const uint8_t* sf_q = dp + at; at += N_KANA;
        const uint8_t* nc_q = dp + at; at += 4;
        const uint8_t* tr_q = dp + at; at += 4;
        const uint8_t* gr_p = dp + at; at += n_gr;

        BitReader br; br.init(gr_p, n_gr);
        br.get_gr(n_k, k_cp, 0x4E00u, cps);
        br.get_gr(n_ov2, k_ov2, 0u, ov2_keys);
        br.get_gr(n_ov3, k_ov3, 0u, ov3_keys);
        ov3_vals.resize(n_ov3); for (int i = 0; i < n_ov3; i++) ov3_vals[i] = (uint8_t)br.get_bits(2);
        br.get_gr(n_ac, k_ac, 0u, ac_keys);
        ac_vals.resize(n_ac); for (int i = 0; i < n_ac; i++) ac_vals[i] = (uint8_t)br.get_bits(3);

        int64_t pr_cdf[9], sf_cdf[N_KANA + 1], nc_cdf[5], tr_cdf[5];
        build_u8_cdf(pr_q, 8, pr_cdf);
        build_u8_cdf(sf_q, N_KANA, sf_cdf);
        build_u8_cdf(nc_q, 4, nc_cdf);
        build_u8_cdf(tr_q, 4, tr_cdf);
        Vec<int64_t> tcdf[4];
        for (int t = 0; t < 4; t++) {
            int sz_t = ns[t] > 0 ? ns[t] : 1;
            tcdf[t].resize(sz_t + 1);
            Vec<double> o; o.resize(sz_t); for (int i = 0; i < sz_t; i++) o[i] = 1.0;
            build_cdf_from_w(o.d, sz_t, tcdf[t].d);
        }

        ArithDec ad; ad.init(dp + at, sz - at);
        int n_rv = ns[0] + ns[1] + ns[2] + ns[3];
        Vec<int> pref_s, suf_s;
        pref_s.resize(n_rv); suf_s.resize(n_suf);
        for (int i = 0; i < n_rv; i++) pref_s[i] = ad.decode(pr_cdf, 8);
        for (int i = 0; i < n_suf; i++) suf_s[i] = ad.decode(sf_cdf, N_KANA);

        r_off.resize(n_rv); r_len.resize(n_rv);
        int si = 0, pi = 0;
        for (int t = 0; t < 4; t++) {
            int prev_off = 0, prev_len = 0;
            for (int k = 0; k < ns[t]; k++, pi++) {
                int p = pref_s[pi]; if (p > prev_len) p = prev_len;
                r_off[pi] = r_buf.n;
                for (int j = 0; j < p; j++) r_buf.push(r_buf[prev_off + j]);
                while (si < n_suf && suf_s[si] != 0) r_buf.push(kana_id_to_cp(suf_s[si++]));
                si++;
                r_len[pi] = r_buf.n - r_off[pi];
                prev_off = r_off[pi]; prev_len = r_len[pi];
            }
        }
        k_nc.resize(n_k); k_off.resize(n_k);
        for (int i = 0; i < n_k; i++) k_nc[i] = (uint8_t)(ad.decode(nc_cdf, 4) + 1);
        Vec<uint8_t> tr_s; tr_s.resize(n_rid);
        for (int i = 0; i < n_rid; i++) tr_s[i] = (uint8_t)ad.decode(tr_cdf, 4);
        Vec<uint16_t> ib[4];
        for (int t = 0; t < 4; t++) {
            ib[t].resize(n_ib[t]);
            int sz_t = ns[t] > 0 ? ns[t] : 1;
            for (int i = 0; i < n_ib[t]; i++) ib[t][i] = (uint16_t)ad.decode(tcdf[t].d, sz_t);
        }
        int offs[4] = { 0, ns[0], ns[0] + ns[1], ns[0] + ns[1] + ns[2] };
        int ptrs[4] = { 0, 0, 0, 0 };
        k_rids.resize(n_rid);
        int ri = 0;
        for (int i = 0; i < n_k; i++) {
            k_off[i] = ri;
            for (int j = 0; j < k_nc[i]; j++) {
                int t = tr_s[ri];
                k_rids[ri] = (uint16_t)(offs[t] + ib[t][ptrs[t]++]);
                ri++;
            }
        }
        return true;
    }

#ifndef AWA_WASM
    bool load(const char* path) {
        FILE* fp = std::fopen(path, "rb");
        if (!fp) return false;
        std::fseek(fp, 0, SEEK_END); long sz = std::ftell(fp); std::fseek(fp, 0, SEEK_SET);
        Vec<uint8_t> d; d.resize((int)sz);
        if ((long)std::fread(d.d, 1, (size_t)sz, fp) != sz) { std::fclose(fp); return false; }
        std::fclose(fp);
        return load_mem(d.d, (int)sz);
    }
#endif
};

struct Juku { const char* k; const char* r; };
static const Juku JUKUS[] = {
    {"二十歳","ハタチ"},{"二十日","ハツカ"},{"可愛い","カワイー"},{"面白い","オモシロイ"},{"大丈夫","ダイジョーブ"},
    {"今日","キョー"},{"明日","アシタ"},{"昨日","キノー"},{"今年","コトシ"},{"日本","ニホン"},
    {"大人","オトナ"},{"一人","ヒトリ"},{"二人","フタリ"},{"友達","トモダチ"},{"時計","トケー"},
    {"眼鏡","メガネ"},{"上手","ジョーズ"},{"下手","ヘタ"},{"今朝","ケサ"},{"田舎","イナカ"},
    {"土産","ミヤゲ"},{"部屋","ヘヤ"},{"笑顔","エガオ"},{"紅葉","モミジ"},{"梅雨","ツユ"},
    {"相撲","スモー"},{"浴衣","ユカタ"},{"素敵","ステキ"},{"綺麗","キレー"},
    {"以下","イカ"},{"以上","イジョー"},{"以外","イガイ"},{"以内","イナイ"},
    {"音声","オンセー"},{"合成","ゴーセー"},{"場合","バアイ"},{"大声","オーゴエ"},
    {"二日","フツカ"},{"三日","ミッカ"},{"四日","ヨッカ"},{"五日","イツカ"},{"六日","ムイカ"},
    {"七日","ナノカ"},{"八日","ヨーカ"},{"九日","ココノカ"},{"十日","トーカ"},
};

static bool run_standalone_model(const G2PModel& M, const char* text, Vec<char>& out_utf8) {
    Vec<uint32_t> s; norm_text(text, s);

    struct Tok { uint32_t ch; int off, len; bool pause; };
    Vec<Tok> toks; Vec<uint32_t> tbuf;
    for (int i = 0; i < s.n; ) {
        bool hit = false;
        for (const auto& jk : JUKUS) {
            Vec<uint32_t> kc; utf8_to_cp(jk.k, kc);
            if (i + kc.n <= s.n) {
                bool eq = true;
                for (int j = 0; j < kc.n; j++) if (s[i + j] != kc[j]) { eq = false; break; }
                if (eq) {
                    Vec<uint32_t> rc; utf8_to_cp(jk.r, rc);
                    int off = tbuf.n; for (int j = 0; j < rc.n; j++) tbuf.push(rc[j]);
                    toks.push({s[i], off, rc.n, false});
                    i += kc.n; hit = true; break;
                }
            }
        }
        if (hit) continue;
        uint32_t ch = s[i];
        if (ch == '/') {
            toks.push({ch, 0, 0, false}); i++; continue;
        }
        if (ch==0x3001||ch==','||ch==0x3002||ch=='.'||ch==0xFF01||ch=='!'||ch==0xFF1F||ch=='?') {
            toks.push({ch, 0, 0, true}); i++; continue;
        }
        if (is_hira(ch)) {
            uint32_t k = ch + 0x60;
            if (ch == 0x306F) {
                uint32_t pr = i > 0 ? s[i - 1] : 0, nx = i + 1 < s.n ? s[i + 1] : 0;
                bool p_part = is_kanji(pr) || is_kata(pr) || pr==0x3057||pr==0x308C||pr==0x306E||pr==0x3053||pr==0x305D||pr==0x3042||
                              pr==0x306B||pr==0x3067||pr==0x3066||pr==0x3068||pr==0x3082||pr==0x3093||pr==0x304B||pr==0x306A;
                bool n_part = nx==0x3001||nx==0x3002||nx==' '||is_kanji(nx);
                if (i > 0 && (p_part || n_part) && !((pr==0x304A||pr==0x3053) && nx==0x3088)) k = 0x30EF;
            } else if (ch == 0x3078 && i > 0 && (is_kanji(s[i - 1]) || is_kata(s[i - 1]) || s[i - 1]==0x306E || s[i - 1]==0x3068)) {
                k = 0x30A8;
            } else if (ch == 0x3092) k = 0x30AA;
            int off = tbuf.n; tbuf.push(k);
            toks.push({ch, off, 1, false});
        } else if (is_kata(ch)) {
            int off = tbuf.n; tbuf.push(ch);
            toks.push({ch, off, 1, false});
        } else if (is_kanji(ch)) {
            int ki = bsearch_u32(M.cps, ch);
            if (ki >= 0) {
                int nc = M.k_nc[ki], chosen = 0;
                if (nc > 1) {
                    bool adj_k = (i > 0 && is_kanji(s[i - 1])) || (i + 1 < s.n && is_kanji(s[i + 1]));
                    int def_ci = adj_k ? 0 : 1;
                    chosen = def_ci;
                    uint32_t cp_p = i > 0 ? s[i - 1] : 0, cp_n = i + 1 < s.n ? s[i + 1] : 0;
                    uint32_t hs[3] = { ctx_hash16(3, cp_p, ch, cp_n), ctx_hash16(2, 0, ch, cp_n), ctx_hash16(1, cp_p, ch, 0) };
                    if (nc == 2) {
                        for (int t = 0; t < 3; t++) {
                            if (bsearch_u32(M.ov2_keys, hs[t]) >= 0) { chosen = 1 - def_ci; break; }
                        }
                    } else {
                        for (int t = 0; t < 3; t++) {
                            int pos = bsearch_u32(M.ov3_keys, hs[t]);
                            if (pos >= 0 && M.ov3_vals[pos] < nc) { chosen = M.ov3_vals[pos]; break; }
                        }
                    }
                }
                int rid = M.k_rids[M.k_off[ki] + chosen];
                int off = tbuf.n, rl = M.r_len[rid];
                for (int j = 0; j < rl; j++) tbuf.push(M.r_buf[M.r_off[rid] + j]);
                toks.push({ch, off, rl, false});
            }
        }
        i++;
    }

    Vec<uint32_t> cur; int cur_fall = -1; bool pending_pause = false, has_out = false;
    auto flush = [&]() {
        if (cur.n == 0) return;
        if (has_out) out_utf8.push(pending_pause ? '_' : '/');
        for (int k = 0; k < cur.n; k++) {
            if (cur_fall > 0 && k == cur_fall) out_utf8.push('\'');
            cp_to_utf8(cur[k], out_utf8);
        }
        if (cur_fall > 0 && cur_fall == cur.n) out_utf8.push('\'');
        has_out = true; pending_pause = false; cur.n = 0; cur_fall = -1;
    };
    auto is_small = [](uint32_t c) { return c==0x30A1||c==0x30A3||c==0x30A5||c==0x30A7||c==0x30A9||c==0x30E3||c==0x30E5||c==0x30E7||c==0x30EE; };
    for (int idx = 0; idx < toks.n; idx++) {
        if (toks[idx].pause) { flush(); pending_pause = true; continue; }
        if (toks[idx].ch == '/') { flush(); continue; }
        if (toks[idx].len == 0) continue;
        uint32_t ch = toks[idx].ch;
        uint32_t cp_p = idx > 0 ? toks[idx - 1].ch : 0, cp_n = idx + 1 < toks.n ? toks[idx + 1].ch : 0;
        int act = 0;
        uint32_t hs[3] = { ctx_hash16(6, cp_p, ch, cp_n), ctx_hash16(5, 0, ch, cp_n), ctx_hash16(4, cp_p, ch, 0) };
        for (int t = 0; t < 3; t++) {
            int pos = bsearch_u32(M.ac_keys, hs[t]);
            if (pos >= 0) { act = M.ac_vals[pos]; break; }
        }
        int is_head = (act >> 2) & 1, fall = act & 3;
        if (idx > 0 && cur.n > 0 && (is_kanji(ch) || is_kata(ch))) {
            uint32_t p = toks[idx - 1].ch;
            if (p==0x306F||p==0x304C||p==0x3092||p==0x306B||p==0x3067||p==0x3068||p==0x3078||p==0x3082) is_head = 1;
        }
        if (ch == 0x307E && idx + 1 < toks.n && (toks[idx + 1].ch == 0x3059 || toks[idx + 1].ch == 0x3057)) fall = 1;
        else if (ch == 0x305B && idx > 0 && toks[idx - 1].ch == 0x307E && idx + 1 < toks.n && toks[idx + 1].ch == 0x3093) fall = 1;
        if (is_head && cur.n > 0) { flush(); pending_pause = false; }
        if (fall > 0 && cur_fall < 0) {
            int k = fall < toks[idx].len ? fall : toks[idx].len;
            if (k < toks[idx].len && is_small(tbuf[toks[idx].off + k])) k++;
            cur_fall = cur.n + k;
        }
        for (int j = 0; j < toks[idx].len; j++) cur.push(tbuf[toks[idx].off + j]);
    }
    flush();
    for (int i = s.n - 1; i >= 0; i--) {
        if (s[i]=='?'||s[i]==0xFF1F) { cp_to_utf8(0xFF1F, out_utf8); break; }
        if (s[i]=='!'||s[i]==0xFF01) { cp_to_utf8(0xFF01, out_utf8); break; }
        if (s[i]!=' '&&s[i]!='\n'&&s[i]!='\r') break;
    }
    out_utf8.push('\0');
    return true;
}

#ifndef AWA_WASM
static bool run_standalone(const char* model_path, const char* text, Vec<char>& out_utf8) {
    G2PModel M;
    if (!M.load(model_path)) return false;
    return run_standalone_model(M, text, out_utf8);
}
#endif
#endif

#if HAS_CFSTRING
// ---------------- macOS / iOS Native CoreFoundation CFStringTokenizer Backend (0-byte model!) ----------------
static bool run_cfstring(const char* text, Vec<char>& out_utf8) {
    Vec<uint32_t> ncps; norm_text(text, ncps);
    Vec<char> ntxt; for (int i = 0; i < ncps.n; i++) cp_to_utf8(ncps[i], ntxt); ntxt.push('\0');

    CFStringRef str = CFStringCreateWithCString(kCFAllocatorDefault, ntxt.d, kCFStringEncodingUTF8);
    if (!str) return false;
    CFLocaleRef loc = CFLocaleCreate(kCFAllocatorDefault, CFSTR("ja_JP"));
    CFRange full = CFRangeMake(0, CFStringGetLength(str));
    CFStringTokenizerRef tok = CFStringTokenizerCreate(kCFAllocatorDefault, str, full, kCFStringTokenizerUnitWord, loc);

    CFIndex prev_end = 0;
    bool has_out = false, pending_pause = false, pending_break = false;
    while (CFStringTokenizerAdvanceToNextToken(tok) != kCFStringTokenizerTokenNone) {
        CFRange r = CFStringTokenizerGetCurrentTokenRange(tok);
        if (r.location > prev_end) {
            for (CFIndex g = prev_end; g < r.location; g++) {
                UniChar gc = CFStringGetCharacterAtIndex(str, g);
                if (gc==0x3001||gc==','||gc==0x3002||gc=='.'||gc=='!'||gc==0xFF01||gc=='?'||gc==0xFF1F) pending_pause = true;
            }
        }
        prev_end = r.location + r.length;

        CFStringRef sub = CFStringCreateWithSubstring(kCFAllocatorDefault, str, r);
        char wbuf[256] = {0};
        CFStringGetCString(sub, wbuf, sizeof(wbuf), kCFStringEncodingUTF8);
        bool is_part = (std::strcmp(wbuf, "は") == 0 || std::strcmp(wbuf, "が") == 0 || std::strcmp(wbuf, "を") == 0 ||
                        std::strcmp(wbuf, "に") == 0 || std::strcmp(wbuf, "で") == 0 || std::strcmp(wbuf, "と") == 0 ||
                        std::strcmp(wbuf, "へ") == 0 || std::strcmp(wbuf, "も") == 0 || std::strcmp(wbuf, "の") == 0);
        CFMutableStringRef ms = nullptr;
        if (std::strcmp(wbuf, "は") == 0) ms = CFStringCreateMutableCopy(kCFAllocatorDefault, 0, CFSTR("ワ"));
        else if (std::strcmp(wbuf, "へ") == 0) ms = CFStringCreateMutableCopy(kCFAllocatorDefault, 0, CFSTR("エ"));
        else if (std::strcmp(wbuf, "を") == 0) ms = CFStringCreateMutableCopy(kCFAllocatorDefault, 0, CFSTR("オ"));
        else {
            CFTypeRef lat = CFStringTokenizerCopyCurrentTokenAttribute(tok, kCFStringTokenizerAttributeLatinTranscription);
            if (lat) {
                ms = CFStringCreateMutableCopy(kCFAllocatorDefault, 0, (CFStringRef)lat);
                CFStringTransform(ms, nullptr, kCFStringTransformLatinKatakana, false);
                CFRelease(lat);
            } else {
                ms = CFStringCreateMutableCopy(kCFAllocatorDefault, 0, sub);
                CFStringTransform(ms, nullptr, kCFStringTransformHiraganaKatakana, false);
            }
        }
        CFRelease(sub);
        char kbuf[256] = {0};
        if (ms && CFStringGetCString(ms, kbuf, sizeof(kbuf), kCFStringEncodingUTF8)) {
            Vec<uint32_t> kcps; utf8_to_cp(kbuf, kcps);
            bool any_k = false;
            for (int i = 0; i < kcps.n; i++) if (is_kata(kcps[i])) any_k = true;
            if (any_k) {
                if (has_out && pending_pause) { out_utf8.push('_'); pending_pause = false; pending_break = false; }
                else if (has_out && pending_break && !is_part) { out_utf8.push('/'); pending_break = false; }
                for (int i = 0; i < kcps.n; i++) if (is_kata(kcps[i])) cp_to_utf8(kcps[i], out_utf8);
                has_out = true;
                if (is_part) pending_break = true;
            }
        }
        if (ms) CFRelease(ms);
    }
    for (CFIndex g = full.length - 1; g >= 0; g--) {
        UniChar gc = CFStringGetCharacterAtIndex(str, g);
        if (gc=='?'||gc==0xFF1F) { cp_to_utf8(0xFF1F, out_utf8); break; }
        if (gc=='!'||gc==0xFF01) { cp_to_utf8(0xFF01, out_utf8); break; }
        if (gc!=' '&&gc!='\n'&&gc!='\r') break;
    }
    CFRelease(tok); CFRelease(loc); CFRelease(str);
    out_utf8.push('\0');
    return true;
}
#endif

#if HAS_WIN_IME
// ---------------- Windows Native IFELanguage (MSIME.Japan) Backend (0-byte model!) ----------------
static bool run_win_ime(const char* text, Vec<char>& out_utf8) {
    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) return false;
    CLSID clsid;
    if (FAILED(CLSIDFromString(L"MSIME.Japan", &clsid))) { CoUninitialize(); return false; }
    IFELanguage* fe = nullptr;
    if (FAILED(CoCreateInstance(clsid, nullptr, CLSCTX_INPROC_SERVER, IID_IFELanguage, (void**)&fe)) || !fe) {
        CoUninitialize(); return false;
    }
    if (FAILED(fe->Open())) { fe->Release(); CoUninitialize(); return false; }
    int wlen = MultiByteToWideChar(CP_UTF8, 0, text, -1, nullptr, 0);
    Vec<wchar_t> wbuf; wbuf.resize(wlen);
    MultiByteToWideChar(CP_UTF8, 0, text, -1, wbuf.d, wlen);
    MORRSLT* mr = nullptr;
    HRESULT hr = fe->GetJMorphResult(FELANG_REQ_REV, FELANG_CMODE_KATAKANAOUT | FELANG_CMODE_NOINVISIBLECHAR,
                                     wlen - 1, wbuf.d, nullptr, &mr);
    bool ok = false;
    if (SUCCEEDED(hr) && mr && mr->pwchOutput && mr->cchOutput > 0) {
        for (int i = 0; i < mr->cchOutput; i++) {
            uint32_t c = (uint32_t)mr->pwchOutput[i];
            if (is_hira(c)) c += 0x60;
            if (is_kata(c)) cp_to_utf8(c, out_utf8);
            else if (c==0x3001||c==','||c==0x3002||c=='.') out_utf8.push('_');
            else if (c=='?'||c==0xFF1F) cp_to_utf8(0xFF1F, out_utf8);
            else if (c=='!'||c==0xFF01) cp_to_utf8(0xFF01, out_utf8);
        }
        CoTaskMemFree(mr);
        ok = out_utf8.n > 0;
    }
    fe->Close(); fe->Release(); CoUninitialize();
    out_utf8.push('\0');
    return ok;
}
#endif

#if HAS_EXT_CMD
// ---------------- Linux / Cross-Platform External G2P Command Backend (e.g. mecab -Oyomi) ----------------
static bool run_ext_cmd(const char* cmd_spec, const char* text, Vec<char>& out_utf8) {
    const char* ext_cmd = (cmd_spec && std::strncmp(cmd_spec, "ext:", 4) == 0 && cmd_spec[4])
                          ? (cmd_spec + 4) : "mecab -Oyomi";
    Vec<char> cmd;
    auto push_s = [&](const char* s) { while (*s) cmd.push(*s++); };
#if defined(_WIN32)
    push_s("echo "); push_s(text); push_s(" | "); push_s(ext_cmd);
#else
    push_s("printf '%s\\n' '");
    for (const char* p = text; *p; p++) { if (*p == '\'') push_s("'\\''"); else cmd.push(*p); }
    push_s("' | "); push_s(ext_cmd);
#endif
    cmd.push('\0');
    FILE* pp = AWA_POPEN(cmd.d, "r");
    if (!pp) return false;
    Vec<char> raw; char buf[512];
    while (size_t n = std::fread(buf, 1, sizeof(buf), pp))
        for (size_t i = 0; i < n; i++) raw.push(buf[i]);
    int rc = AWA_PCLOSE(pp);
    raw.push('\0');
    if (rc != 0 || raw.n <= 1) return false;
    Vec<uint32_t> cps; utf8_to_cp(raw.d, cps);
    for (int i = 0; i < cps.n; i++) {
        uint32_t c = cps[i];
        if (is_hira(c)) c += 0x60;
        if (is_kata(c) || c == '\'' || c == '/' || c == '_') cp_to_utf8(c, out_utf8);
        else if (c==0x3001||c==','||c==0x3002||c=='.') out_utf8.push('_');
        else if (c=='?'||c==0xFF1F) cp_to_utf8(0xFF1F, out_utf8);
        else if (c=='!'||c==0xFF01) cp_to_utf8(0xFF01, out_utf8);
    }
    out_utf8.push('\0');
    return out_utf8.n > 1;
}
#endif

#ifdef AWA_WASM
static G2PModel* g_g2p = nullptr;
static char* g_out = nullptr;
static int g_out_n = 0;

extern "C" {
__attribute__((export_name("g2p_load")))
int g2p_load(const uint8_t* data, int sz) {
    g_g2p = (G2PModel*)awa_malloc(sizeof(G2PModel));
    std::memset((void*)g_g2p, 0, sizeof(G2PModel));
    bool ok = g_g2p->load_mem(data, sz);
    if (ok) wasm_mark();
    return ok ? 1 : 0;
}

__attribute__((export_name("g2p_convert")))
int g2p_convert(const char* text) {
    if (!g_g2p) return 0;
    Vec<char> out;
    if (!run_standalone_model(*g_g2p, text, out)) { g_out = nullptr; g_out_n = 0; return 0; }
    g_out = out.d; g_out_n = out.n > 0 ? out.n - 1 : 0;
    out.d = nullptr; out.n = out.cap = 0;
    return g_out_n;
}

__attribute__((export_name("g2p_out_ptr")))
char* g2p_out_ptr() { return g_out; }
}
#else
int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "Usage: %s [model.ag2f|cf|win|ext:cmd] <text>\n", argv[0]);
        return 1;
    }
    const char* model_arg = (argc >= 3) ? argv[1] : "auto";
    const char* text = (argc >= 3) ? argv[2] : argv[1];
    Vec<char> out;
    bool ok = false;
#if HAS_CFSTRING
    if (!ok && (std::strcmp(model_arg, "cf") == 0 || std::strcmp(model_arg, "auto") == 0 || std::strcmp(model_arg, "-") == 0))
        ok = run_cfstring(text, out);
#endif
#if HAS_WIN_IME
    if (!ok && (std::strcmp(model_arg, "win") == 0 || std::strcmp(model_arg, "auto") == 0 || std::strcmp(model_arg, "-") == 0))
        ok = run_win_ime(text, out);
#endif
#if HAS_EXT_CMD
    if (!ok && (std::strncmp(model_arg, "ext", 3) == 0 || std::strcmp(model_arg, "auto") == 0))
        ok = run_ext_cmd(model_arg, text, out);
#endif
#if HAS_STANDALONE
    if (!ok) ok = run_standalone(model_arg, text, out);
#endif
    if (!ok) { std::fprintf(stderr, "awa-g2p failed\n"); return 2; }
    std::printf("%s\n", out.d);
    return 0;
}
#endif
