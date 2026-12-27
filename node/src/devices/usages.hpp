#pragma once
#include <cstdint>

// HID usages, with their page, of what Linux names by codes of its own (linux/input-event-codes.h).
namespace dv::device {

// Of a key or a button; 0 when it has none here.
uint32_t usage_of_key(uint16_t code);

// Of an absolute axis; 0 when it has none here. A hat's two axes are one usage.
uint32_t usage_of_axis(uint16_t code);

} // namespace dv::device
