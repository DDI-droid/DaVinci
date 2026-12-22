#pragma once
// Shared by AOT, JIT and wasm builds; no std headers so it compiles for wasm32 bare.

struct Body { float x, y, vx, vy, r; };
struct Seg { float ax, ay, bx, by; };

static unsigned int dv_seed = 12345u;
static inline float dv_rnd() {
    dv_seed = dv_seed * 1664525u + 1013904223u;
    return (float)(dv_seed >> 8) / 16777216.0f;
}

static inline void dv_init(Body* b, int nb, Seg* s, int ns) {
    dv_seed = 12345u;
    for (int i = 0; i < nb; ++i) {
        b[i].x = dv_rnd() * 1000.f;
        b[i].y = dv_rnd() * 1000.f;
        b[i].vx = (dv_rnd() - 0.5f) * 10.f;
        b[i].vy = 0.f;
        b[i].r = 2.f + dv_rnd() * 3.f;
    }
    for (int j = 0; j < ns; ++j) {
        s[j].ax = dv_rnd() * 1000.f;
        s[j].ay = dv_rnd() * 1000.f;
        s[j].bx = s[j].ax + (dv_rnd() - 0.5f) * 100.f;
        s[j].by = s[j].ay + (dv_rnd() - 0.5f) * 100.f;
    }
}

static inline double dv_checksum(const Body* b, int nb) {
    double sum = 0;
    for (int i = 0; i < nb; ++i) sum += (double)b[i].x + (double)b[i].y;
    return sum;
}
