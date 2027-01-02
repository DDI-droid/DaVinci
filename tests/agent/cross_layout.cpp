#include <atomic>
#include <cstddef>
#include <cstdio>
#include <string>
#include <vector>
#include <type_traits>

#include "davinci/arena.hpp"
#include "davinci/framework.hpp"
#include "davinci/payloads.hpp"

static_assert(sizeof(dv::Id) == 8 && alignof(dv::Id) == 8);
static_assert(sizeof(dv::Hash128) == 16 && alignof(dv::Hash128) == 8);
static_assert(sizeof(dv::Vec3) == 12 && alignof(dv::Vec3) == 4);
static_assert(std::is_standard_layout_v<dv::Placement>);
static_assert(sizeof(dv::World) == 1616 && alignof(dv::World) == 8);
static_assert(sizeof(dv::Arena) == 10992 && alignof(dv::Arena) == 8);
static_assert(char(-1) < 0);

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
    SHOW(dv::World);
    SHOW(dv::Arena);
    SHOW(dv::Store);
    SHOW(dv::Payloads);
    SHOW(dv::Handle);
    SHOW(dv::Commands);
    SHOW(dv::Query<dv::StepRate>);
    SHOW(std::atomic<uint8_t>);
    SHOW(std::atomic<uint32_t>);
    SHOW(std::atomic<uint64_t>);
    SHOW(std::atomic<void*>);
    SHOW(std::string);
    SHOW(std::vector<dv::Id>);
    SHOW(size_t);
    SHOW(void*);
    SHOW(char);
    std::printf("char_signed %d\n", char(-1) < 0);
    FIELD(dv::Placement, pos);
    FIELD(dv::Placement, rot);
    FIELD(dv::Placement, scale);
    FIELD(dv::Placement, layer);
    FIELD(dv::Placement, order);
    FIELD(dv::Placement, mask);
}
