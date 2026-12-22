// The app's side of a query: columns of components, copied out and back in blocks, with the written rows marked changed.
#include <algorithm>
#include <chrono>
#include <cstring>
#include "host.h"

namespace {
constexpr int kMaxRows = 100000;
Position positions[kMaxRows];
Velocity velocities[kMaxRows];
uint64_t changed[kMaxRows / 64 + 1];
int row_count, block_start, block_rows;
double stop_at;

void mark_changed(int start, int rows) {
    for (int word = start / 64; word * 64 < start + rows; ++word) changed[word] = ~0ull;
}
}  // namespace

double now_us() {
    return std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

void dv_stop_after(double us) { stop_at = us ? now_us() + us : 0; }
bool dv_late() { return stop_at && now_us() > stop_at; }

void fall_setup(int rows, int) {
    row_count = rows;
    block_start = block_rows = 0;
    for (int i = 0; i < rows; ++i) {
        positions[i] = {float(i % 100), float(i % 37) * 0.25f, 0.f};
        velocities[i] = {float(i % 7) - 3.f, float(i % 5), 0.f};
    }
}

double fall_checksum() {
    double sum = 0;
    for (int i = 0; i < row_count; ++i) sum += double(positions[i].x) + positions[i].y + velocities[i].y;
    return sum;
}

void fall_in_place(float dt) {
    for (int i = 0; i < row_count; ++i) fall_and_bounce(positions[i], velocities[i], dt);
    mark_changed(0, row_count);
}

int dv_query_next_at(uint8_t* memory, uint64_t size, uint32_t to_positions, uint32_t to_velocities) {
    if (to_positions + sizeof(Position) * kBlockRows > size || to_velocities + sizeof(Velocity) * kBlockRows > size) return 0;
    if (block_rows) {
        std::memcpy(positions + block_start, memory + to_positions, sizeof(Position) * block_rows);
        std::memcpy(velocities + block_start, memory + to_velocities, sizeof(Velocity) * block_rows);
        mark_changed(block_start, block_rows);
    }
    block_start += block_rows;
    block_rows = std::min<int>(kBlockRows, row_count - block_start);
    if (!block_rows) return block_start = 0;
    std::memcpy(memory + to_positions, positions + block_start, sizeof(Position) * block_rows);
    std::memcpy(memory + to_velocities, velocities + block_start, sizeof(Velocity) * block_rows);
    return block_rows;
}
