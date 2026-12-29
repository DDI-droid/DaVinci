#include "agent/api.hpp"
#include "davinci/framework.hpp"

static void fall(dv::World& w) {
    w.query<dv::Placement>().each([](dv::Id, dv::Placement& p) { p.pos.y -= 1; });
}

// Compiled for an iPad too, with what the archive carries for that. No iPad is here, which the answer says once it has compiled.
dv::code_process::once([](dv::World& w) { w.system(dv::Machine{dv::Id(7)}, "fall", fall); });
