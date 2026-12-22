#pragma once
#include <cstdint>
#include "../programs/bulk_api.h"
#include "../programs/fall.h"

double now_us();

extern "C" {
void bulk_setup(int bodies, int segments);
double bulk_checksum();

int dv_query_next_at(uint8_t* memory, uint64_t size, uint32_t positions, uint32_t velocities);
// True once the time given to dv_stop_after has passed: every call from the code into the app looks at it.
bool dv_late();
}

void dv_stop_after(double us);  // 0 turns it off
void fall_setup(int rows, int);
double fall_checksum();
void fall_in_place(float dt);
