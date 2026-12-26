#pragma once
#include <cstdint>

// Which way this tree finds the values agents' code really changed; the measurement writes the number into its copies.
#define DV_WAY 1

namespace dv {
// Compared when the turn ends, when the main process collects changes, or as a loop leaves each block and at the turn's end.
enum class Way : uint8_t { EndOfTurn = 1, AtCollect = 2, EndOfLoop = 3 };
inline constexpr Way kWay = Way(DV_WAY);
} // namespace dv
