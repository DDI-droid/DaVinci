#pragma once
#include <vector>

#include "davinci/bulk.hpp"
#include "davinci/framework.hpp"

namespace bodies {
struct Body {
    float x = 0, y = 0;
    float vx = 0, vy = 0;
    float radius = 1;
};

constexpr float kWide = 1000, kGravity = -98;
} // namespace bodies

DV_FIELDS(bodies::Body, x, y, vx, vy, radius)

// Bodies that fall, bounce off the floor and push each other apart, all by bulk operations.
inline void move_bodies(dv::World& w) {
    using namespace dv::bulk;
    using bodies::Body;
    const float seconds = 1 / dv::own_steps_per_second(w);
    w.query<Body>().each_chunk([seconds](size_t n, const dv::Id*, Body* b) {
        const F32 x = field(b, n, &Body::x), y = field(b, n, &Body::y), vx = field(b, n, &Body::vx), vy = field(b, n, &Body::vy), r = field(b, n, &Body::radius);
        add_s(vy, bodies::kGravity * seconds);
        axpy(x, seconds, vx);
        axpy(y, seconds, vy);
        std::vector<float> back(n);
        const F32 bounced{back.data(), n};
        scale(bounced, vy, -0.5f);
        select_lt0(vy, y, bounced);
        clamp(y, 0, bodies::kWide);
        clamp(x, 0, bodies::kWide);

        std::vector<int32_t> first, second;
        const size_t pairs = point_pairs(x, y, r, 4, first, second);
        const I32 a{first.data(), pairs}, c{second.data(), pairs};
        std::vector<float> room(pairs * 4);
        const auto column = [&](size_t k) { return F32{room.data() + k * pairs, pairs}; };
        const F32 apart = column(0), other = column(1), change = column(2), back_change = column(3);
        for (const F32 along : {x, y}) {
            gather(apart, along, a);
            gather(other, along, c);
            sub(apart, apart, other);
            scale(change, apart, 0.125f);
            scale(back_change, apart, -0.125f);
            scatter_add(along, a, change);
            scatter_add(along, c, back_change);
        }
    });
}
