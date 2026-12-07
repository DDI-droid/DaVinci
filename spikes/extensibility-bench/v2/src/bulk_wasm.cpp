// Orchestrator module: only handles and scalars cross the boundary.
#include "bulk_api.h"
#include "bulk_program.inc"

extern "C" int dv_call_bench(int n) {
    int s = 0;
    for (int i = 0; i < n; ++i) s += dv_noop(i);
    return s;
}
