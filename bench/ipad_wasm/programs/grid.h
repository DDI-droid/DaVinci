#pragma once
// Uniform grid over the static segments; shared verbatim by the scalar (AOT/JIT/wasm) and bulk (host op) paths.
#include "bodies.h"

struct SegX { float ax, ay, dx, dy, len2; };

enum { DV_GW = 75, DV_NC = DV_GW * DV_GW, DV_MAXITEMS = 32768, DV_MAXB = 100000, DV_NS = 1000 };

static inline int dv_cell(float v) {
    float f = (v + 100.f) * (1.f / 16.f);
    f = f < 0.f ? 0.f : (f > (float)(DV_GW - 1) ? (float)(DV_GW - 1) : f);
    return (int)f;
}

static inline void dv_segx(SegX* sx, const Seg* s, int ns) {
    for (int j = 0; j < ns; ++j) {
        sx[j].ax = s[j].ax;
        sx[j].ay = s[j].ay;
        sx[j].dx = s[j].bx - s[j].ax;
        sx[j].dy = s[j].by - s[j].ay;
        sx[j].len2 = sx[j].dx * sx[j].dx + sx[j].dy * sx[j].dy;
    }
}

// CSR grid: start[c]..start[c+1] index items[] (segment ids) binned by segment AABB.
static inline int dv_grid_build(int* start, int* items, int* cursor, const SegX* s, int ns) {
    for (int c = 0; c <= DV_NC; ++c) start[c] = 0;
    for (int pass = 0; pass < 2; ++pass) {
        for (int j = 0; j < ns; ++j) {
            float ex = s[j].ax + s[j].dx, ey = s[j].ay + s[j].dy;
            int x0 = dv_cell(s[j].ax < ex ? s[j].ax : ex), x1 = dv_cell(s[j].ax < ex ? ex : s[j].ax);
            int y0 = dv_cell(s[j].ay < ey ? s[j].ay : ey), y1 = dv_cell(s[j].ay < ey ? ey : s[j].ay);
            for (int cy = y0; cy <= y1; ++cy)
                for (int cx = x0; cx <= x1; ++cx) {
                    int c = cy * DV_GW + cx;
                    if (pass == 0) ++start[c + 1];
                    else items[cursor[c]++] = j;
                }
        }
        if (pass == 0) {
            for (int c = 0; c < DV_NC; ++c) start[c + 1] += start[c];
            if (start[DV_NC] > DV_MAXITEMS) return -1;
            for (int c = 0; c < DV_NC; ++c) cursor[c] = start[c];
        }
    }
    return start[DV_NC];
}

// Candidate segments for one body, body's cells row-major, deduplicated by a per-query stamp.
template <class F>
static inline void dv_grid_query(const int* start, const int* items, unsigned* stamp, unsigned q, float x, float y, float r, F&& f) {
    int x0 = dv_cell(x - r), x1 = dv_cell(x + r), y0 = dv_cell(y - r), y1 = dv_cell(y + r);
    for (int cy = y0; cy <= y1; ++cy)
        for (int cx = x0; cx <= x1; ++cx) {
            int c = cy * DV_GW + cx;
            for (int k = start[c]; k < start[c + 1]; ++k) {
                int j = items[k];
                if (stamp[j] == q) continue;
                stamp[j] = q;
                f(j);
            }
        }
}
