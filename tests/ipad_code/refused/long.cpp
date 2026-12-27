// expect: long and size_t have another size on an iPad
#include "agent/api.hpp"

struct Counted {
    long n = 0;
};
DV_FIELDS(Counted, n)

dv::code_process::system("count", [](dv::World& w) { w.query<Counted>().each([](dv::Id, Counted& c) { ++c.n; }); });
