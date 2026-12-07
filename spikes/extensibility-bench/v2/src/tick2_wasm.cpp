// Scalar brute-force and scalar grid ticks in wasm32; all state in linear memory.
#include "grid.h"
#include "tick_body.inc"
#include "grid_tick.inc"

// -nostdlib: the loops above lower to these; only hit at init.
extern "C" __attribute__((no_builtin("memset", "memcpy"))) void* memset(void* d, int c, unsigned long n) {
    unsigned char* p = (unsigned char*)d;
    while (n--) *p++ = (unsigned char)c;
    return d;
}
extern "C" __attribute__((no_builtin("memset", "memcpy"))) void* memcpy(void* d, const void* s, unsigned long n) {
    unsigned char* p = (unsigned char*)d;
    const unsigned char* q = (const unsigned char*)s;
    while (n--) *p++ = *q++;
    return d;
}

static Body g_b[DV_MAXB];
static Seg g_s[DV_NS];
static SegX g_sx[DV_NS];
static int g_start[DV_NC + 1], g_items[DV_MAXITEMS], g_cursor[DV_NC];
static unsigned g_stamp[DV_NS], g_q;

extern "C" int wasm_init(int nb, int ns) {
    dv_init(g_b, nb, g_s, ns);
    dv_segx(g_sx, g_s, ns);
    return dv_grid_build(g_start, g_items, g_cursor, g_sx, ns);
}
extern "C" void wasm_tick(int nb, int ns, float dt) { dv_tick(g_b, nb, g_s, ns, dt); }
extern "C" void wasm_grid_tick(int nb, float dt) { dv_grid_tick(g_b, nb, g_sx, g_start, g_items, g_stamp, &g_q, dt); }
extern "C" double wasm_checksum(int nb) { return dv_checksum(g_b, nb); }
