// December's collision step as 54 bulk operations; only handles and numbers cross into the app.
#include "bulk_api.h"
#include "bulk_program.inc"
#include "program.h"

DV_PROGRAM(bulk, setup)(int, float) {
    dv_bulk_prepare();
    return 0;
}

DV_PROGRAM(bulk, step)(int, float dt) {
    dv_bulk_tick(dt);
    return 0;
}

DV_PROGRAM(bulk, calls)(int count, float) {
    int sum = 0;
    for (int i = 0; i < count; ++i) sum += dv_noop(i);
    return sum;
}
