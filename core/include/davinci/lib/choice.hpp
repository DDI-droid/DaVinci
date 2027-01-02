#pragma once
#include "davinci/world.hpp"

namespace dv {

// Under the thing it's about: something that nobody asked for as it is, so the person gets to see it. Written by the companion of that work.
struct Choice {
    Id work;
    // Texts: "colour", "grey".
    Hash128 what, value;
};

} // namespace dv

DV_FIELDS(dv::Choice, work, what, value)
DV_DELIVERY(dv::Choice, ::dv::Delivery::Pushed, what, value)
DV_SPARSE(dv::Choice)
