// Host column store + bulk ops: plain native C++ standing in for the iPad app's compiled-in library.
// No std headers so it can be cross-compiled for aarch64 without a sysroot.
#include "bulk_api.h"
#include "grid.h"

extern "C" void* realloc(void*, unsigned long);

struct Column {
    float* f = nullptr;
    int* i = nullptr;
    int n = 0, fcap = 0, icap = 0;
    bool isInt = false;
};

static Column cols[DV_NCOLS];
static long g_calls = 0;
static int g_start[DV_NC + 1], g_items[DV_MAXITEMS], g_cursor[DV_NC];
static unsigned g_stamp[DV_NS], g_q = 0;
static SegX g_seg[DV_NS];

static float* fcol(int h, int n) {
    Column& c = cols[h];
    if (n > c.fcap) { c.fcap = n + n / 2 + 16; c.f = (float*)realloc(c.f, c.fcap * 4ul); }
    c.n = n;
    c.isInt = false;
    return c.f;
}

static int* icol(int h, int n) {
    Column& c = cols[h];
    if (n > c.icap) { c.icap = n + n / 2 + 16; c.i = (int*)realloc(c.i, c.icap * 4ul); }
    c.n = n;
    c.isInt = true;
    return c.i;
}

extern "C" {

void dv_add_s(int d, float s) {
    ++g_calls;
    Column& c = cols[d];
    for (int k = 0; k < c.n; ++k) c.f[k] += s;
}

void dv_axpy(int d, float a, int s) {
    ++g_calls;
    Column& c = cols[d];
    const float* x = cols[s].f;
    for (int k = 0; k < c.n; ++k) c.f[k] += a * x[k];
}

#define DV_BIN(name, op)                                          \
    void name(int d, int a, int b) {                              \
        ++g_calls;                                                \
        int n = cols[a].n;                                        \
        float* o = fcol(d, n);                                    \
        const float* x = cols[a].f;                               \
        const float* y = cols[b].f;                               \
        for (int k = 0; k < n; ++k) o[k] = x[k] op y[k];          \
    }
DV_BIN(dv_sub, -)
DV_BIN(dv_add, +)
DV_BIN(dv_mul, *)
DV_BIN(dv_div, /)

void dv_scale(int d, int a, float s) {
    ++g_calls;
    int n = cols[a].n;
    float* o = fcol(d, n);
    const float* x = cols[a].f;
    for (int k = 0; k < n; ++k) o[k] = x[k] * s;
}

void dv_clamp(int d, float lo, float hi) {
    ++g_calls;
    Column& c = cols[d];
    for (int k = 0; k < c.n; ++k) {
        float t = c.f[k];
        c.f[k] = t < lo ? lo : (t > hi ? hi : t);
    }
}

void dv_sqrt(int d, int a) {
    ++g_calls;
    int n = cols[a].n;
    float* o = fcol(d, n);
    const float* x = cols[a].f;
    for (int k = 0; k < n; ++k) o[k] = __builtin_sqrtf(x[k]);
}

void dv_gather(int d, int s, int idx) {
    ++g_calls;
    int n = cols[idx].n;
    if (cols[s].isInt) {
        int* o = icol(d, n);
        const int* ix = cols[idx].i;
        const int* x = cols[s].i;
        for (int k = 0; k < n; ++k) o[k] = x[ix[k]];
    } else {
        float* o = fcol(d, n);
        const int* ix = cols[idx].i;
        const float* x = cols[s].f;
        for (int k = 0; k < n; ++k) o[k] = x[ix[k]];
    }
}

void dv_scatter_add(int d, int idx, int s) {
    ++g_calls;
    int n = cols[idx].n;
    const int* ix = cols[idx].i;
    const float* x = cols[s].f;
    float* o = cols[d].f;
    for (int k = 0; k < n; ++k) o[ix[k]] += x[k];
}

void dv_select_lt0(int d, int cond, int a) {
    ++g_calls;
    int n = cols[cond].n;
    float* o = fcol(d, n);
    const float* c = cols[cond].f;
    const float* x = cols[a].f;
    for (int k = 0; k < n; ++k) o[k] = c[k] < 0.f ? x[k] : 0.f;
}

int dv_select_idx(int out, int a, float lo, int hi) {
    ++g_calls;
    int n = cols[a].n;
    int* o = icol(out, n);
    const float* x = cols[a].f;
    const float* h = cols[hi].f;
    int m = 0;
    for (int k = 0; k < n; ++k)
        if (x[k] < h[k] && x[k] > lo) o[m++] = k;
    cols[out].n = m;
    return m;
}

int dv_grid_make(int ax, int ay, int dx, int dy) {
    ++g_calls;
    int ns = cols[ax].n;
    for (int j = 0; j < ns; ++j) g_seg[j] = {cols[ax].f[j], cols[ay].f[j], cols[dx].f[j], cols[dy].f[j], 0.f};
    return dv_grid_build(g_start, g_items, g_cursor, g_seg, ns);
}

int dv_grid_pairs(int x, int y, int r, int ob, int os) {
    ++g_calls;
    int nb = cols[x].n;
    const float* X_ = cols[x].f;
    const float* Y_ = cols[y].f;
    const float* R_ = cols[r].f;
    Column& B = cols[ob];
    Column& S = cols[os];
    int m = 0;
    for (int i = 0; i < nb; ++i) {
        dv_grid_query(g_start, g_items, g_stamp, ++g_q, X_[i], Y_[i], R_[i], [&](int j) {
            if (m >= B.icap) { icol(ob, m + 1); icol(os, m + 1); }
            B.i[m] = i;
            S.i[m] = j;
            ++m;
        });
    }
    icol(ob, m);
    icol(os, m);
    return m;
}

void bulk_setup(int nb, int ns) {
    static Body tb[DV_MAXB];
    static Seg ts[DV_NS];
    dv_init(tb, nb, ts, ns);
    float* x = fcol(X, nb); float* y = fcol(Y, nb); float* vx = fcol(VX, nb); float* vy = fcol(VY, nb); float* r = fcol(R, nb);
    for (int i = 0; i < nb; ++i) { x[i] = tb[i].x; y[i] = tb[i].y; vx[i] = tb[i].vx; vy[i] = tb[i].vy; r[i] = tb[i].r; }
    float* ax = fcol(SAX, ns); float* ay = fcol(SAY, ns); float* bx = fcol(SBX, ns); float* by = fcol(SBY, ns);
    for (int j = 0; j < ns; ++j) { ax[j] = ts[j].ax; ay[j] = ts[j].ay; bx[j] = ts[j].bx; by[j] = ts[j].by; }
}

double bulk_checksum() {
    double s = 0;
    for (int k = 0; k < cols[X].n; ++k) s += (double)cols[X].f[k] + (double)cols[Y].f[k];
    return s;
}

int dv_noop(int a) { return a + 1; }
long bulk_calls() { return g_calls; }
int bulk_pairs() { return cols[PB].n; }
int bulk_contacts() { return cols[CB].n; }
}
