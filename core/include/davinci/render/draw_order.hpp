#pragma once
#include "davinci/lib/order.hpp"
#include "davinci/render/world_data.hpp"

namespace dv::render {

// Draw order: lower layers first, then tree order (a parent before its children, siblings by key), then id.
struct DrawKey {
    int32_t layer = 0;
    uint64_t rank = 0;
    Id id;
    bool screen = false;
    bool operator==(const DrawKey&) const = default;
};
bool drawn_before(const DrawKey& a, const DrawKey& b);
DrawKey draw_key(const WorldPlacement& at, Id id, const order::Index& order);

} // namespace dv::render
