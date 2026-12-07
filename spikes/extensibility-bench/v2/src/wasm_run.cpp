// Runs tick2.wasm (scalar brute/grid) or bulk.wasm (orchestrating host column ops) under wasm3, or WAMR with -DUSE_WAMR.
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>
#include "bench2.h"
#include "bulk_api.h"

extern "C" {
void bulk_setup(int, int);
double bulk_checksum();
long bulk_calls();
}

static uint32_t fbits(float v) {
    uint32_t u;
    memcpy(&u, &v, 4);
    return u;
}

#ifdef USE_WAMR
#include "wasm_export.h"
#define ENGINE "wamr-fast"
static wasm_module_inst_t g_inst;
static wasm_exec_env_t g_env;

static void x_add_s(wasm_exec_env_t, int32_t d, float s) { dv_add_s(d, s); }
static void x_axpy(wasm_exec_env_t, int32_t d, float a, int32_t s) { dv_axpy(d, a, s); }
static void x_sub(wasm_exec_env_t, int32_t d, int32_t a, int32_t b) { dv_sub(d, a, b); }
static void x_add(wasm_exec_env_t, int32_t d, int32_t a, int32_t b) { dv_add(d, a, b); }
static void x_mul(wasm_exec_env_t, int32_t d, int32_t a, int32_t b) { dv_mul(d, a, b); }
static void x_div(wasm_exec_env_t, int32_t d, int32_t a, int32_t b) { dv_div(d, a, b); }
static void x_scale(wasm_exec_env_t, int32_t d, int32_t a, float s) { dv_scale(d, a, s); }
static void x_clamp(wasm_exec_env_t, int32_t d, float lo, float hi) { dv_clamp(d, lo, hi); }
static void x_sqrt(wasm_exec_env_t, int32_t d, int32_t a) { dv_sqrt(d, a); }
static void x_gather(wasm_exec_env_t, int32_t d, int32_t s, int32_t i) { dv_gather(d, s, i); }
static void x_scatter_add(wasm_exec_env_t, int32_t d, int32_t i, int32_t s) { dv_scatter_add(d, i, s); }
static void x_select_lt0(wasm_exec_env_t, int32_t d, int32_t c, int32_t a) { dv_select_lt0(d, c, a); }
static int32_t x_select_idx(wasm_exec_env_t, int32_t o, int32_t a, float lo, int32_t hi) { return dv_select_idx(o, a, lo, hi); }
static int32_t x_grid_make(wasm_exec_env_t, int32_t a, int32_t b, int32_t c, int32_t d) { return dv_grid_make(a, b, c, d); }
static int32_t x_grid_pairs(wasm_exec_env_t, int32_t x, int32_t y, int32_t r, int32_t b, int32_t s) { return dv_grid_pairs(x, y, r, b, s); }
static int32_t x_noop(wasm_exec_env_t, int32_t a) { return dv_noop(a); }

static NativeSymbol g_syms[] = {
    {"dv_add_s", (void*)x_add_s, "(if)", nullptr},
    {"dv_axpy", (void*)x_axpy, "(ifi)", nullptr},
    {"dv_sub", (void*)x_sub, "(iii)", nullptr},
    {"dv_add", (void*)x_add, "(iii)", nullptr},
    {"dv_mul", (void*)x_mul, "(iii)", nullptr},
    {"dv_div", (void*)x_div, "(iii)", nullptr},
    {"dv_scale", (void*)x_scale, "(iif)", nullptr},
    {"dv_clamp", (void*)x_clamp, "(iff)", nullptr},
    {"dv_sqrt", (void*)x_sqrt, "(ii)", nullptr},
    {"dv_gather", (void*)x_gather, "(iii)", nullptr},
    {"dv_scatter_add", (void*)x_scatter_add, "(iii)", nullptr},
    {"dv_select_lt0", (void*)x_select_lt0, "(iii)", nullptr},
    {"dv_select_idx", (void*)x_select_idx, "(iifi)i", nullptr},
    {"dv_grid_make", (void*)x_grid_make, "(iiii)i", nullptr},
    {"dv_grid_pairs", (void*)x_grid_pairs, "(iiiii)i", nullptr},
    {"dv_noop", (void*)x_noop, "(i)i", nullptr},
};

static bool engineLoad(std::vector<unsigned char>& buf) {
    RuntimeInitArgs a;
    memset(&a, 0, sizeof a);
    a.mem_alloc_type = Alloc_With_System_Allocator;
    if (!wasm_runtime_full_init(&a)) return false;
    wasm_runtime_register_natives("env", g_syms, sizeof g_syms / sizeof g_syms[0]);
    char err[256];
    wasm_module_t m = wasm_runtime_load(buf.data(), (uint32_t)buf.size(), err, sizeof err);
    if (!m) { fprintf(stderr, "load: %s\n", err); return false; }
    g_inst = wasm_runtime_instantiate(m, 1 << 20, 0, err, sizeof err);
    if (!g_inst) { fprintf(stderr, "instantiate: %s\n", err); return false; }
    g_env = wasm_runtime_create_exec_env(g_inst, 1 << 20);
    return g_env != nullptr;
}

using Fn = wasm_function_inst_t;
static Fn find(const char* n) {
    Fn f = wasm_runtime_lookup_function(g_inst, n);
    if (!f) { fprintf(stderr, "missing export %s\n", n); exit(1); }
    return f;
}
static void run(Fn f, uint32_t* v, int argc) {
    if (!wasm_runtime_call_wasm(g_env, f, argc, v)) { fprintf(stderr, "trap: %s\n", wasm_runtime_get_exception(g_inst)); exit(1); }
}
static void call_ii(Fn f, int a, int b) { uint32_t v[2] = {(uint32_t)a, (uint32_t)b}; run(f, v, 2); }
static void call_iif(Fn f, int a, int b, float c) { uint32_t v[3] = {(uint32_t)a, (uint32_t)b, fbits(c)}; run(f, v, 3); }
static void call_if(Fn f, int a, float c) { uint32_t v[2] = {(uint32_t)a, fbits(c)}; run(f, v, 2); }
static void call_f(Fn f, float c) { uint32_t v[2] = {fbits(c), 0}; run(f, v, 1); }
static void call_v(Fn f) { uint32_t v[2] = {0, 0}; run(f, v, 0); }
static int call_i_i(Fn f, int a) { uint32_t v[2] = {(uint32_t)a, 0}; run(f, v, 1); return (int)v[0]; }
static double call_i_d(Fn f, int a) { uint32_t v[2] = {(uint32_t)a, 0}; run(f, v, 1); double d; memcpy(&d, v, 8); return d; }

#else
#include "wasm3.h"
#define ENGINE "wasm3"
static IM3Environment g_e;
static IM3Runtime g_rt;
static IM3Module g_mod;

#define AI(n) m3ApiGetArg(int32_t, n)
#define AF(n) m3ApiGetArg(float, n)
m3ApiRawFunction(w_add_s) { AI(d); AF(s); dv_add_s(d, s); m3ApiSuccess(); }
m3ApiRawFunction(w_axpy) { AI(d); AF(a); AI(s); dv_axpy(d, a, s); m3ApiSuccess(); }
m3ApiRawFunction(w_sub) { AI(d); AI(a); AI(b); dv_sub(d, a, b); m3ApiSuccess(); }
m3ApiRawFunction(w_add) { AI(d); AI(a); AI(b); dv_add(d, a, b); m3ApiSuccess(); }
m3ApiRawFunction(w_mul) { AI(d); AI(a); AI(b); dv_mul(d, a, b); m3ApiSuccess(); }
m3ApiRawFunction(w_div) { AI(d); AI(a); AI(b); dv_div(d, a, b); m3ApiSuccess(); }
m3ApiRawFunction(w_scale) { AI(d); AI(a); AF(s); dv_scale(d, a, s); m3ApiSuccess(); }
m3ApiRawFunction(w_clamp) { AI(d); AF(lo); AF(hi); dv_clamp(d, lo, hi); m3ApiSuccess(); }
m3ApiRawFunction(w_sqrt) { AI(d); AI(a); dv_sqrt(d, a); m3ApiSuccess(); }
m3ApiRawFunction(w_gather) { AI(d); AI(s); AI(i); dv_gather(d, s, i); m3ApiSuccess(); }
m3ApiRawFunction(w_scatter_add) { AI(d); AI(i); AI(s); dv_scatter_add(d, i, s); m3ApiSuccess(); }
m3ApiRawFunction(w_select_lt0) { AI(d); AI(c); AI(a); dv_select_lt0(d, c, a); m3ApiSuccess(); }
m3ApiRawFunction(w_select_idx) { m3ApiReturnType(int32_t); AI(o); AI(a); AF(lo); AI(hi); m3ApiReturn(dv_select_idx(o, a, lo, hi)); }
m3ApiRawFunction(w_grid_make) { m3ApiReturnType(int32_t); AI(a); AI(b); AI(c); AI(d); m3ApiReturn(dv_grid_make(a, b, c, d)); }
m3ApiRawFunction(w_grid_pairs) { m3ApiReturnType(int32_t); AI(x); AI(y); AI(r); AI(b); AI(s); m3ApiReturn(dv_grid_pairs(x, y, r, b, s)); }
m3ApiRawFunction(w_noop) { m3ApiReturnType(int32_t); AI(a); m3ApiReturn(dv_noop(a)); }

struct Link { const char* name; const char* sig; M3RawCall fn; };
static const Link g_links[] = {
    {"dv_add_s", "v(if)", w_add_s}, {"dv_axpy", "v(ifi)", w_axpy}, {"dv_sub", "v(iii)", w_sub}, {"dv_add", "v(iii)", w_add},
    {"dv_mul", "v(iii)", w_mul}, {"dv_div", "v(iii)", w_div}, {"dv_scale", "v(iif)", w_scale}, {"dv_clamp", "v(iff)", w_clamp},
    {"dv_sqrt", "v(ii)", w_sqrt}, {"dv_gather", "v(iii)", w_gather}, {"dv_scatter_add", "v(iii)", w_scatter_add},
    {"dv_select_lt0", "v(iii)", w_select_lt0}, {"dv_select_idx", "i(iifi)", w_select_idx}, {"dv_grid_make", "i(iiii)", w_grid_make},
    {"dv_grid_pairs", "i(iiiii)", w_grid_pairs}, {"dv_noop", "i(i)", w_noop},
};

static void chk(M3Result r) {
    if (r) { fprintf(stderr, "wasm3: %s\n", r); exit(1); }
}
static bool engineLoad(std::vector<unsigned char>& buf) {
    g_e = m3_NewEnvironment();
    g_rt = m3_NewRuntime(g_e, 1 << 20, nullptr);
    chk(m3_ParseModule(g_e, &g_mod, buf.data(), (uint32_t)buf.size()));
    chk(m3_LoadModule(g_rt, g_mod));
    for (const Link& l : g_links) {
        M3Result r = m3_LinkRawFunction(g_mod, "env", l.name, l.sig, l.fn);
        if (r && r != m3Err_functionLookupFailed) chk(r);
    }
    return true;
}
using Fn = IM3Function;
static Fn find(const char* n) {
    IM3Function f;
    chk(m3_FindFunction(&f, g_rt, n));
    return f;
}
static void call_ii(Fn f, int a, int b) { chk(m3_CallV(f, a, b)); }
static void call_iif(Fn f, int a, int b, float c) { chk(m3_CallV(f, a, b, (double)c)); }
static void call_if(Fn f, int a, float c) { chk(m3_CallV(f, a, (double)c)); }
static void call_f(Fn f, float c) { chk(m3_CallV(f, (double)c)); }
static void call_v(Fn f) { chk(m3_CallV(f)); }
static int call_i_i(Fn f, int a) { chk(m3_CallV(f, a)); int32_t r = 0; chk(m3_GetResultsV(f, &r)); return r; }
static double call_i_d(Fn f, int a) { chk(m3_CallV(f, a)); double d = 0; chk(m3_GetResultsV(f, &d)); return d; }
#endif

int main(int argc, char** argv) {
    if (argc < 5) { fprintf(stderr, "usage: wasm_run file.wasm brute|grid|bulk|callbench nb ticks\n"); return 2; }
    FILE* fp = fopen(argv[1], "rb");
    if (!fp) { perror(argv[1]); return 1; }
    std::vector<unsigned char> buf;
    unsigned char tmp[65536];
    for (size_t n; (n = fread(tmp, 1, sizeof tmp, fp)) > 0;) buf.insert(buf.end(), tmp, tmp + n);
    fclose(fp);
    std::string mode = argv[2];
    int nb = atoi(argv[3]), ticks = atoi(argv[4]);
    if (!engineLoad(buf)) return 1;
    const float DT = 1.f / 60.f;
    std::string label = std::string(ENGINE) + "-" + mode;
    if (mode == "callbench") {
        Fn f = find("dv_call_bench");
        call_i_i(f, 1000);
        double t0 = dv_now_ms();
        int s = call_i_i(f, nb);
        double ms = dv_now_ms() - t0;
        printf("CALL %-20s %d wasm->host calls: %.1f ns/call (sum %d)\n", label.c_str(), nb, ms * 1e6 / nb, s);
    } else if (mode == "bulk") {
        Fn prep = find("dv_bulk_prepare"), tick = find("dv_bulk_tick");
        dv_bench(label, nb, ticks, [&] { bulk_setup(nb, 1000); call_v(prep); }, [&] { call_f(tick, DT); },
                 [] { return bulk_checksum(); }, bulk_calls);
    } else {
        Fn init = find("wasm_init"), cs = find("wasm_checksum");
        Fn tick = find(mode == "grid" ? "wasm_grid_tick" : "wasm_tick");
        bool grid = mode == "grid";
        dv_bench(label, nb, ticks, [&] { call_ii(init, nb, 1000); },
                 [&] { if (grid) call_if(tick, nb, DT); else call_iif(tick, nb, 1000, DT); }, [&] { return call_i_d(cs, nb); });
    }
    return 0;
}
