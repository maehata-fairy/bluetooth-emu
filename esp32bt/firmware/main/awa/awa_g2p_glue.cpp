// Wraps awa_g2p.cpp (standalone kanji -> kana reading engine) as a C function.
#include <cstdint>
#include <cstdlib>
#include <cstring>

#include "awa_glue.h"

#define G2P_STANDALONE 1
#define main awa_g2p_cli_main   /* upstream's command line entry point; unused, dropped by the linker */
#ifdef ESP_PLATFORM
// Upstream's command line code calls these; the ESP32 C library does not declare them. That code
// is never referenced here, so the linker drops it and no definition is needed.
#include <cstdio>
extern "C" { FILE *popen(const char *, const char *); int pclose(FILE *); }
#endif
#include "awa_g2p.cpp"

extern "C" char *awa_g2p_convert(const uint8_t *model, int len, const char *utf8)
{
    G2PModel m;
    if (!m.load_mem(model, len)) return nullptr;
    Vec<char> out;
    if (!run_standalone_model(m, utf8, out) || out.n < 1) return nullptr;
    if (out[out.n - 1] != '\0') out.push('\0');
    char *r = out.d;
    out.d = nullptr; out.n = out.cap = 0;
    return r;
}
