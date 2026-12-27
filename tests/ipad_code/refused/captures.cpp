// expect: captures nothing: what it keeps belongs in components
#include "agent/api.hpp"

void add(int by) {
    dv::code_process::system("captures", [by](dv::World& w) { w.query<dv::ParentGone>().each([&](dv::Id, dv::ParentGone& p) { p.parent.v += by; }); });
}
