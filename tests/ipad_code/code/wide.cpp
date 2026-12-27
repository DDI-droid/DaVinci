#include "agent/api.hpp"

// Aligned to more than a store can.
struct alignas(8192) Wide {
    int32_t n[2048] = {};
};
DV_FIELDS(Wide, n)

dv::code_process::system("wide", [](dv::World& w) { w.query<Wide>().each([](dv::Id, Wide& wide) { ++wide.n[0]; }); });
