#include <cstddef>
#include <cstdio>
#include <type_traits>

#include "davinci/framework.hpp"

static_assert(sizeof(dv::Id) == 8 && alignof(dv::Id) == 8);
static_assert(sizeof(dv::Hash128) == 16 && alignof(dv::Hash128) == 8);
static_assert(sizeof(dv::Vec3) == 12 && alignof(dv::Vec3) == 4);
static_assert(std::is_standard_layout_v<dv::Placement>);

#define SHOW(T) std::printf(#T " %zu %zu\n", sizeof(T), alignof(T))
#define FIELD(T, F) std::printf(#T "." #F " %zu\n", offsetof(T, F))

int main() {
    SHOW(dv::Id);
    SHOW(dv::Author);
    SHOW(dv::Hash128);
    SHOW(dv::Vec2);
    SHOW(dv::Vec3);
    SHOW(dv::Vec4);
    SHOW(dv::Vec2d);
    SHOW(dv::Vec3d);
    SHOW(dv::Quat);
    SHOW(dv::Placement);
    SHOW(dv::StepRate);
    SHOW(dv::SyncRate);
    FIELD(dv::Placement, pos);
    FIELD(dv::Placement, rot);
    FIELD(dv::Placement, scale);
    FIELD(dv::Placement, layer);
    FIELD(dv::Placement, order);
    FIELD(dv::Placement, mask);
}
