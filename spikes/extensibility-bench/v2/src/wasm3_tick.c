#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include "wasm3.h"

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

static int cmp(const void* a, const void* b) {
    double x = *(const double*)a, y = *(const double*)b;
    return x < y ? -1 : x > y;
}

#define CHECK(r) do { if (r) { fprintf(stderr, "wasm3 error: %s line %d\n", r, __LINE__); return 1; } } while (0)

int main(int argc, char** argv) {
    int ticks = argc > 2 ? atoi(argv[2]) : 10;
    FILE* f = fopen(argv[1], "rb");
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    unsigned char* buf = malloc(size);
    fread(buf, 1, size, f);
    fclose(f);

    double t0 = now_ms();
    IM3Environment env = m3_NewEnvironment();
    IM3Runtime rt = m3_NewRuntime(env, 1 << 20, NULL);
    IM3Module mod;
    CHECK(m3_ParseModule(env, &mod, buf, size));
    CHECK(m3_LoadModule(rt, mod));
    IM3Function finit, ftick, fcs;
    CHECK(m3_FindFunction(&finit, rt, "wasm_init"));
    CHECK(m3_FindFunction(&ftick, rt, "wasm_tick"));
    CHECK(m3_FindFunction(&fcs, rt, "wasm_checksum"));
    CHECK(m3_CallV(finit, 10000, 1000));
    double load = now_ms() - t0;

    double* ms = malloc(sizeof(double) * ticks);
    double cs5 = 0, sum = 0;
    for (int t = 0; t < ticks; ++t) {
        double a = now_ms();
        CHECK(m3_CallV(ftick, 10000, 1000, (double)(1.0f / 60.0f)));
        ms[t] = now_ms() - a;
        sum += ms[t];
        if (t == 4) {
            CHECK(m3_CallV(fcs, 10000));
            CHECK(m3_GetResultsV(fcs, &cs5));
        }
    }
    qsort(ms, ticks, sizeof(double), cmp);
    int i99 = (int)(0.99 * ticks + 0.999999) - 1;
    if (i99 >= ticks) i99 = ticks - 1;
    printf("TICK %-14s ticks=%d p50=%.3fms p99=%.3fms mean=%.3fms checksum5=%.4f load+init=%.2fms wasm=%ldB\n",
           "wasm3", ticks, ms[(ticks - 1) / 2], ms[i99], sum / ticks, cs5, load, size);
    return 0;
}
