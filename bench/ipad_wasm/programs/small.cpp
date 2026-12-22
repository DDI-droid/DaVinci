// The size of a usual behavior, about 1.5 KB: gravity and collisions against a few segments.
#include "bodies.h"
#include "tick_body.inc"
#include "nolibc.h"
#include "program.h"

static Body bodies[64];
static Seg segments[16];

DV_PROGRAM(small, setup)(int, float) {
    dv_init(bodies, 64, segments, 16);
    return 0;
}

DV_PROGRAM(small, step)(int rows, float dt) {
    dv_tick(bodies, rows, segments, 16, dt);
    return rows;
}

DV_PROGRAM(small, checksum)(int, float) { return dv_checksum(bodies, 64); }
