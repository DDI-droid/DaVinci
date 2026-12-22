// December's collision step as a loop over each body, with all its state inside the module.
#include "grid.h"
#include "grid_tick.inc"
#include "nolibc.h"
#include "program.h"

static Body bodies[DV_MAXB];
static Seg segments[DV_NS];
static SegX prepared[DV_NS];
static int cell_start[DV_NC + 1], cell_items[DV_MAXITEMS], cursor[DV_NC];
static unsigned stamps[DV_NS], query;

DV_PROGRAM(grid, setup)(int rows, float) {
    dv_init(bodies, rows, segments, DV_NS);
    dv_segx(prepared, segments, DV_NS);
    return dv_grid_build(cell_start, cell_items, cursor, prepared, DV_NS);
}

DV_PROGRAM(grid, step)(int rows, float dt) {
    dv_grid_tick(bodies, rows, prepared, cell_start, cell_items, stamps, &query, dt);
    return rows;
}

DV_PROGRAM(grid, checksum)(int rows, float) { return dv_checksum(bodies, rows); }
