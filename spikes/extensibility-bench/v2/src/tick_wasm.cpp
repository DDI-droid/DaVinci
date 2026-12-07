// Same tick compiled to wasm32; bodies live in linear memory.
#include "bodies.h"
#include "tick_body.inc"

static Body g_b[10000];
static Seg g_s[1000];

extern "C" void wasm_init(int nb, int ns) { dv_init(g_b, nb, g_s, ns); }
extern "C" void wasm_tick(int nb, int ns, float dt) { dv_tick(g_b, nb, g_s, ns, dt); }
extern "C" double wasm_checksum(int nb) { return dv_checksum(g_b, nb); }
