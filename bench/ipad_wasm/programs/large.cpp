// A module of about 20 KB: many different behaviors, all run by one step.
#include "bodies.h"
#include "nolibc.h"
#include "program.h"

static Body bodies[64];
static Seg segments[16];

template <int K>
__attribute__((noinline)) static void behave(int rows, float dt) {
    const float gravity = -9.8f + 0.1f * K, bounce = 0.3f + 0.01f * K;
    for (int i = 0; i < rows; ++i) {
        Body& p = bodies[i];
        p.vy += gravity * dt;
        p.x += p.vx * dt;
        p.y += p.vy * dt;
        for (int j = K % 5; j < 16; j += 1 + K % 3) {
            const Seg& q = segments[j];
            float dx = q.bx - q.ax, dy = q.by - q.ay;
            float t = ((p.x - q.ax) * dx + (p.y - q.ay) * dy) / (dx * dx + dy * dy);
            t = t < 0.f ? 0.f : (t > 1.f ? 1.f : t);
            float nx = p.x - (q.ax + t * dx), ny = p.y - (q.ay + t * dy);
            float d2 = nx * nx + ny * ny;
            if (d2 >= p.r * p.r || d2 <= 1e-12f) continue;
            float d = __builtin_sqrtf(d2), pen = (p.r - d) / d;
            p.x += nx * pen;
            p.y += ny * pen;
            float vn = (p.vx * nx + p.vy * ny) / d;
            if (vn < 0.f) {
                p.vx -= (1.f + bounce) * vn * nx / d;
                p.vy -= (1.f + bounce) * vn * ny / d;
            }
        }
    }
}

template <int... K>
static void behave_all(int rows, float dt) {
    (behave<K>(rows, dt), ...);
}

DV_PROGRAM(large, setup)(int, float) {
    dv_init(bodies, 64, segments, 16);
    return 0;
}

DV_PROGRAM(large, step)(int rows, float dt) {
    behave_all<0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36, 37, 38, 39, 40>(rows, dt);
    return rows;
}

DV_PROGRAM(large, checksum)(int, float) { return dv_checksum(bodies, 64); }
