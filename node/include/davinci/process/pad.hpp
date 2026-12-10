#pragma once
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "davinci/process/fd.hpp"

// Virtual gamepads through uhid: the kernel's own HID drivers make them real joysticks, which only their tree sees.
namespace dv::process {

// A pad's controls; sticks run -32768..32767, triggers 0..255.
struct GamepadState {
    uint16_t buttons = 0;     // bit n is button n + 1 (BTN_SOUTH first)
    uint8_t hat = kHatCentred; // 0 up, then clockwise in eighths
    int16_t left_x = 0, left_y = 0, right_x = 0, right_y = 0;
    uint8_t left_trigger = 0, right_trigger = 0;
    static constexpr uint8_t kHatCentred = 8;
};

// A pad kind is data: the HID report descriptor drivers bind to, its ids, and how a state becomes an input report.
struct PadKind {
    std::string name;
    uint16_t vendor = 0, product = 0;
    uint32_t version = 0;
    std::vector<uint8_t> descriptor;
    std::vector<uint8_t> (*encode)(const GamepadState&) = nullptr;
};

// A plain gamepad the kernel's generic HID driver binds: 16 buttons, a hat, two sticks and two triggers.
const PadKind& generic_gamepad();
// The kind with that name, or nullptr.
const PadKind* find_pad_kind(const std::string& name);

constexpr const char* kUhidPath = "/dev/uhid";
// How long a launch waits for the kernel and udev to make a pad's device nodes usable.
constexpr std::chrono::milliseconds kPadReadyTimeout{3000};

// One uhid device; closing it unplugs the pad.
class Pad {
public:
    // Creates the device; `unique` names it among all pads on the machine.
    static std::unique_ptr<Pad> create(const PadKind& kind, const std::string& unique, std::string* error);
    bool send(const GamepadState& state) const;
    // Its joystick nodes under /dev/input once each exists and this user may open it, waiting up to `limit`.
    std::vector<std::string> wait_for_nodes(std::chrono::milliseconds limit) const;
    const std::string& unique() const { return unique_; }

private:
    Pad(const PadKind& kind, Fd fd, std::string unique) : kind_(kind), fd_(std::move(fd)), unique_(std::move(unique)) {}
    std::vector<std::string> nodes() const;

    const PadKind& kind_;
    Fd fd_;
    std::string unique_;
};

} // namespace dv::process
