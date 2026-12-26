#pragma once
#include "davinci/framework.hpp"

// Two loops compiled into the program and into a snippet from this one text; Tag keeps each compiler's copy its own.
namespace bench {

struct Glide {
    float x = 0, y = 0, z = 0;
    int32_t steps = 0;
};

// Arithmetic on every row.
template <class Tag> DV_INLINE void glide(dv::World& w) {
    w.query<dv::Placement, Glide>().each([](dv::Id, dv::Placement& p, Glide& g) {
        constexpr double kDt = 1.0 / 120;
        p.pos.x += g.x * kDt;
        p.pos.y += g.y * kDt;
        p.pos.z += g.z * kDt;
        ++g.steps;
    });
}

// A call into the program for every row.
template <class Tag> DV_INLINE void touch(dv::World& w) {
    dv::TypeId type = w.type<Glide>();
    w.query<const Glide>().each([&](dv::Handle h, const Glide&) { w.touch(h, type); });
}

} // namespace bench
DV_FIELDS(bench::Glide, x, y, z, steps)
