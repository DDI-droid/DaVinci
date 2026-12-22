// What an agent would send: declarations, then a statement at the top level that registers a system.
#ifdef WITH_STANDARD_LIBRARY
#include <algorithm>
#include <cmath>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>
#endif
#include "davinci.hpp"

using namespace dv;

constexpr float kGravity = -9.8f;
constexpr float kBounce = -0.6f;

dv::system("fall and bounce", [](float dt) {
    each([dt](Position& position, Velocity& velocity) {
        velocity.y += kGravity * dt;
        position.x += velocity.x * dt;
        position.y += velocity.y * dt;
        if (position.y < 0.f) {
            position.y = 0.f;
            velocity.y *= kBounce;
        }
    });
});
