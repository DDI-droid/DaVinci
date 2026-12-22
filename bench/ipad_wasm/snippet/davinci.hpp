#pragma once
// Stands in for the header agent code would include: enough of it to declare systems and run one query in copied blocks.
#include "fall.h"

namespace dv {

using Run = void (*)(float dt);

struct Systems {
    Run run[32];
    int count;
};
inline Systems systems;

inline void system(const char*, Run run) { systems.run[systems.count++] = run; }

template <class Each>
void each(Each&& body) {
    static Position positions[kBlockRows];
    static Velocity velocities[kBlockRows];
    while (int rows = dv_query_next(positions, velocities))
        for (int i = 0; i < rows; ++i) body(positions[i], velocities[i]);
}

}  // namespace dv

extern "C" void __wasm_call_ctors();

// The app calls this one itself, so the snippet's top-level statements run under the limit too.
extern "C" __attribute__((export_name("setup"))) double dv_setup(int, float) {
    __wasm_call_ctors();
    return dv::systems.count;
}

extern "C" __attribute__((export_name("step"))) double dv_step(int, float dt) {
    for (int i = 0; i < dv::systems.count; ++i) dv::systems.run[i](dt);
    return dv::systems.count;
}
