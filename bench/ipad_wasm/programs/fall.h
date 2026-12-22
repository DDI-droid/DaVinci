#pragma once
// "This falls and bounces": two components of 12 bytes, 24 bytes an element.
struct Position { float x, y, z; };
struct Velocity { float x, y, z; };

enum { kBlockRows = 512 };

static inline void fall_and_bounce(Position& position, Velocity& velocity, float dt) {
    velocity.y -= 9.8f * dt;
    position.x += velocity.x * dt;
    position.y += velocity.y * dt;
    if (position.y < 0.f) {
        position.y = 0.f;
        velocity.y *= -0.6f;
    }
}

#ifdef __wasm__
// Writes the last block back, fills the next one and returns its rows; 0 ends the query.
extern "C" __attribute__((import_module("env"), import_name("dv_query_next"))) int dv_query_next(Position*, Velocity*);
#endif
