#include <cstdlib>
#include "harness.h"

extern "C" void dv_tick(Body* b, int nb, const Seg* s, int ns, float dt);

int main(int argc, char** argv) {
    int ticks = argc > 2 ? atoi(argv[2]) : 50;
    dv_run_ticks(argc > 1 ? argv[1] : "aot", dv_tick, ticks);
}
