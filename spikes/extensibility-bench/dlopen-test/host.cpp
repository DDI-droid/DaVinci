#include "element.h"
#include <dlfcn.h>
#include <chrono>
#include <cstdio>
#include <cstdlib>

extern "C" void static_apply(Element* e);

using Clock = std::chrono::steady_clock;
static double ms(Clock::time_point a, Clock::time_point b) {
    return std::chrono::duration<double, std::milli>(b - a).count();
}

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    Element e;

    // --- dlopen + dlsym latency ---
    auto t0 = Clock::now();
    void* h1 = dlopen("./component_v1.so", RTLD_NOW);
    auto t1 = Clock::now();
    if (!h1) { fprintf(stderr, "dlopen v1 failed: %s\n", dlerror()); return 1; }
    auto apply1 = (void(*)(Element*))dlsym(h1, "apply");
    auto t2 = Clock::now();
    if (!apply1) { fprintf(stderr, "dlsym failed\n"); return 1; }
    apply1(&e);
    printf("dlopen(v1) latency: %.4f ms\n", ms(t0, t1));
    printf("dlsym(v1) latency:  %.4f ms\n", ms(t1, t2));
    printf("after v1 apply: x=%.1f y=%.1f tagCount=%d\n", e.x, e.y, e.tagCount);

    // --- call overhead: dlopen'd fn vs statically linked fn, tight loop ---
    const int N = 1000000;
    Element e2;
    auto s0 = Clock::now();
    for (int i = 0; i < N; i++) apply1(&e2);
    auto s1 = Clock::now();
    for (int i = 0; i < N; i++) static_apply(&e2);
    auto s2 = Clock::now();
    printf("dlopen'd call: %.2f ns/call (total %.3f ms for %d calls)\n",
           ms(s0, s1) * 1e6 / N, ms(s0, s1), N);
    printf("static call:   %.2f ns/call (total %.3f ms for %d calls)\n",
           ms(s1, s2) * 1e6 / N, ms(s1, s2), N);

    // --- hot-swap to v2 ---
    auto t3 = Clock::now();
    void* h2 = dlopen("./component_v2.so", RTLD_NOW);
    auto t4 = Clock::now();
    auto apply2 = (void(*)(Element*))dlsym(h2, "apply");
    apply2(&e);
    printf("dlopen(v2) latency: %.4f ms\n", ms(t3, t4));
    printf("after v2 apply: x=%.1f y=%.1f tagCount=%d\n", e.x, e.y, e.tagCount);

    return 0;
}
