// expect: long and size_t have another size on an iPad
#include "agent/api.hpp"

struct Sizes {
    size_t n[4] = {};
};
DV_FIELDS(Sizes, n)

dv::code_process::system("sizes", [](dv::World& w) { w.query<Sizes>().each([](dv::Id, Sizes& s) { ++s.n[0]; }); });
