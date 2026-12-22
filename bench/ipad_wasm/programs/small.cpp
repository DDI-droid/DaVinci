// The size of a usual behavior, about 1.5 KB: gravity, collisions against a few segments, and bodies that push each other apart.
#include "bodies.h"
#include "tick_body.inc"
#include "nolibc.h"
#include "program.h"

static Body bodies[64];
static Seg segments[16];

static void push_apart(int rows) {
    for (int i = 0; i < rows; ++i)
        for (int j = i + 1; j < rows; ++j) {
            Body &a = bodies[i], &b = bodies[j];
            float dx = b.x - a.x, dy = b.y - a.y, reach = a.r + b.r, d2 = dx * dx + dy * dy;
            if (d2 >= reach * reach || d2 <= 1e-12f) continue;
            float d = __builtin_sqrtf(d2), push = 0.5f * (reach - d) / d;
            a.x -= dx * push;
            a.y -= dy * push;
            b.x += dx * push;
            b.y += dy * push;
        }
}

DV_PROGRAM(small, setup)(int, float) {
    dv_init(bodies, 64, segments, 16);
    return 0;
}

DV_PROGRAM(small, step)(int rows, float dt) {
    dv_tick(bodies, rows, segments, 16, dt);
    push_apart(rows);
    return rows;
}

DV_PROGRAM(small, checksum)(int, float) { return dv_checksum(bodies, 64); }
