// Code that never ends, in four kinds.
#include "bulk_api.h"
#include "fall.h"
#include "nolibc.h"
#include "program.h"

static Position positions[kBlockRows];
static Velocity velocities[kBlockRows];

DV_PROGRAM(loops, empty)(int, float) {
    for (;;) asm volatile("");
}

DV_PROGRAM(loops, work)(int, float dt) {
    for (;;) {
        for (int i = 0; i < kBlockRows; ++i) fall_and_bounce(positions[i], velocities[i], dt);
        asm volatile("" ::: "memory");
    }
}

DV_PROGRAM(loops, calls)(int, float) {
    for (int i = 0;;) i = dv_noop(i);
}

DV_PROGRAM(loops, bulk)(int, float) {
    for (;;) dv_axpy(X, 1e-9f, VX);
}
