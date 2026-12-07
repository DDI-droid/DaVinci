#pragma once
#include "davinci/world.hpp"

namespace t {
struct Pos {
    float x, y;
};
struct Vel {
    float x, y;
};
struct Mass {
    double kg;
};
struct Link {
    dv::Id target;
    dv::Id more[2];
};
struct Selected {
    uint32_t by;
};
struct Frozen {};
struct Hit {
    float force;
};
struct Big {
    float m[64];
};
} // namespace t

DV_FIELDS(t::Pos, x, y)
DV_FIELDS(t::Vel, x, y)
DV_FIELDS(t::Mass, kg)
DV_FIELDS(t::Link, target, more)
DV_FIELDS(t::Selected, by)
DV_SPARSE(t::Selected)
DV_TAG(t::Frozen)
DV_FIELDS(t::Hit, force)
DV_FIELDS(t::Big, m)
