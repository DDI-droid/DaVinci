#pragma once
// The pad kinds the node knows, and what their protocols share. Library code: a new kind is a new file here.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <string>

#include "davinci/process/pad.hpp"

namespace dv::process::pads {

const PadKind& generic_gamepad();
const PadKind& dualsense();
const PadKind& switch_pro();

constexpr unsigned kByteBits = 8;
constexpr unsigned kByteMask = 0xFF;
constexpr float kStandardGravity = 9.80665f;
constexpr float kDegreesPerRadian = 57.2957795f;
// A hat's directions: up first, then clockwise in eighths; kHatCentred when no d-pad button is down.
constexpr uint8_t kHatCentred = 8;

inline void put16(uint8_t* at, uint16_t v) {
    at[0] = uint8_t(v & kByteMask);
    at[1] = uint8_t(v >> kByteBits);
}

inline int16_t clamp16(float v) {
    return int16_t(std::clamp(std::lround(v), long(INT16_MIN), long(INT16_MAX)));
}

inline uint8_t hat_of(const GamepadState& s) {
    bool up = s.pressed(PadButton::DpadUp), down = s.pressed(PadButton::DpadDown);
    bool left = s.pressed(PadButton::DpadLeft), right = s.pressed(PadButton::DpadRight);
    constexpr uint8_t kUp = 0, kUpRight = 1, kRight = 2, kDownRight = 3, kDown = 4, kDownLeft = 5, kLeft = 6, kUpLeft = 7;
    if (up && right) return kUpRight;
    if (up && left) return kUpLeft;
    if (down && right) return kDownRight;
    if (down && left) return kDownLeft;
    if (up) return kUp;
    if (down) return kDown;
    if (left) return kLeft;
    if (right) return kRight;
    return kHatCentred;
}

// A stick axis as one byte with the centre at 0x80.
inline uint8_t stick_byte(int16_t v) { return uint8_t((int(v) + 0x8000) >> kByteBits); }

// A trigger as one byte.
inline uint8_t trigger_byte(uint16_t v) {
    return uint8_t(std::min<uint32_t>(v, GamepadState::kTriggerMax) * kByteMask / GamepadState::kTriggerMax);
}

// A locally administered MAC address for a pad, the same for the same unique name (FNV-1a).
inline std::array<uint8_t, 6> mac_of(const std::string& unique) {
    constexpr uint64_t kOffset = 0xcbf29ce484222325ull, kPrime = 0x100000001b3ull;
    constexpr uint8_t kLocal = 0x02, kMulticast = 0x01;
    uint64_t h = kOffset;
    for (unsigned char c : unique) h = (h ^ c) * kPrime;
    std::array<uint8_t, 6> mac{};
    for (auto& b : mac) {
        b = uint8_t(h & kByteMask);
        h >>= kByteBits;
    }
    mac[0] = uint8_t((mac[0] | kLocal) & ~kMulticast);
    return mac;
}

} // namespace dv::process::pads
