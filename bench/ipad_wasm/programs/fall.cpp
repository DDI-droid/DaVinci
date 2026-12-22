#include "fall.h"
#include "nolibc.h"
#include "program.h"

static Position positions[kBlockRows];
static Velocity velocities[kBlockRows];

DV_PROGRAM(fall, step)(int, float dt) {
    int total = 0;
    while (int rows = dv_query_next(positions, velocities)) {
        for (int i = 0; i < rows; ++i) fall_and_bounce(positions[i], velocities[i], dt);
        total += rows;
    }
    return total;
}
