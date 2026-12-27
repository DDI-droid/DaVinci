// expect: say what a component holds: DV_FIELDS
#include "agent/api.hpp"

struct Plain {
    int n = 0;
};

dv::code_process::system("plain", [](dv::World& w) { w.query<Plain>().each([](dv::Id, Plain& p) { ++p.n; }); });
