#pragma once
// Column-op API of the host library. In wasm builds these are imports from module "env".
#ifdef __wasm__
#define DV_IMPORT(name) __attribute__((import_module("env"), import_name(#name)))
#else
#define DV_IMPORT(name)
#endif

// Column handles: bodies, segments, pair scratch, contact scratch.
enum DvCol {
    X, Y, VX, VY, R,
    SAX, SAY, SBX, SBY, SDX, SDY, SL2,
    PB, PS, PX, PY, PR, QAX, QAY, QDX, QDY, QL2, UX, UY, T, CX, CY, NX, NY, D2, TMP, R2,
    CI, CB, CNX, CNY, CD2, CR, CD, PEN, CVX, CVY, VN, IMP,
    DV_NCOLS
};

extern "C" {
DV_IMPORT(dv_add_s) void dv_add_s(int dst, float s);
DV_IMPORT(dv_axpy) void dv_axpy(int dst, float a, int src);
DV_IMPORT(dv_sub) void dv_sub(int dst, int a, int b);
DV_IMPORT(dv_add) void dv_add(int dst, int a, int b);
DV_IMPORT(dv_mul) void dv_mul(int dst, int a, int b);
DV_IMPORT(dv_div) void dv_div(int dst, int a, int b);
DV_IMPORT(dv_scale) void dv_scale(int dst, int a, float s);
DV_IMPORT(dv_clamp) void dv_clamp(int dst, float lo, float hi);
DV_IMPORT(dv_sqrt) void dv_sqrt(int dst, int a);
DV_IMPORT(dv_gather) void dv_gather(int dst, int src, int idx);
DV_IMPORT(dv_scatter_add) void dv_scatter_add(int dst, int idx, int src);
DV_IMPORT(dv_select_lt0) void dv_select_lt0(int dst, int cond, int a);
DV_IMPORT(dv_select_idx) int dv_select_idx(int out, int a, float lo, int hi);
DV_IMPORT(dv_grid_make) int dv_grid_make(int ax, int ay, int dx, int dy);
DV_IMPORT(dv_grid_pairs) int dv_grid_pairs(int x, int y, int r, int outB, int outS);
DV_IMPORT(dv_noop) int dv_noop(int a);
}
