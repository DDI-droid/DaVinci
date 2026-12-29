#pragma once
#include "davinci/framework.hpp"

namespace falling {
struct Falls {
    float speed = 0;
    float bounce = 0.8f;
};
} // namespace falling

DV_FIELDS(falling::Falls, speed, bounce)

// This falls and bounces.
inline void fall(dv::World& w) {
    const float seconds = 1 / dv::own_steps_per_second(w);
    w.query<dv::Placement, falling::Falls>().each([seconds](dv::Id, dv::Placement& p, falling::Falls& f) {
        if (p.pos.y <= 0 && f.speed == 0) return;
        f.speed -= 980 * seconds;
        p.pos.y += f.speed * seconds;
        if (p.pos.y > 0) return;
        p.pos.y = 0;
        f.speed = f.speed < -20 ? -f.speed * f.bounce : 0;
    });
}
