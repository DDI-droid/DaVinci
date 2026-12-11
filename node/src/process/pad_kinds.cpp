#include "pad_kinds.hpp"

#include <optional>

namespace dv::process {

namespace pads {

namespace {

// pid.codes, the open-source vendor id, and its first test product id.
constexpr uint16_t kOpenVendor = 0x1209;
constexpr uint16_t kTestProduct = 0x0001;
constexpr uint32_t kGenericVersion = 1;

// Game Pad: buttons 1-16, a hat (4 bits and 4 of padding), X Y Rx Ry as 16-bit signed, Z Rz as 8-bit unsigned.
const std::vector<uint8_t> kGenericDescriptor = {
    0x05, 0x01, 0x09, 0x05, 0xA1, 0x01,                         // Generic Desktop, Game Pad, Application
    0x05, 0x09, 0x19, 0x01, 0x29, 0x10, 0x15, 0x00, 0x25, 0x01, // Buttons 1-16, 0..1
    0x75, 0x01, 0x95, 0x10, 0x81, 0x02,                         // 16 x 1 bit, Input
    0x05, 0x01, 0x09, 0x39, 0x15, 0x00, 0x25, 0x07,             // Hat switch, 0..7
    0x35, 0x00, 0x46, 0x3B, 0x01, 0x65, 0x14,                   // 0..315 degrees
    0x75, 0x04, 0x95, 0x01, 0x81, 0x42,                         // 4 bits, Input with a null state
    0x45, 0x00, 0x65, 0x00,                                     // physical range and unit reset
    0x75, 0x04, 0x95, 0x01, 0x81, 0x03,                         // 4 bits of padding
    0x09, 0x30, 0x09, 0x31, 0x09, 0x33, 0x09, 0x34,             // X, Y, Rx, Ry
    0x16, 0x00, 0x80, 0x26, 0xFF, 0x7F,                         // -32768..32767
    0x75, 0x10, 0x95, 0x04, 0x81, 0x02,                         // 4 x 16 bits, Input
    0x09, 0x32, 0x09, 0x35, 0x15, 0x00, 0x26, 0xFF, 0x00,       // Z, Rz, 0..255
    0x75, 0x08, 0x95, 0x02, 0x81, 0x02,                         // 2 x 8 bits, Input
    0xC0,                                                       // End Collection
};

// HID buttons 1-16 in the order hid-input turns gamepad buttons into evdev codes: BTN_SOUTH, BTN_EAST, BTN_C,
// BTN_NORTH, BTN_WEST, BTN_Z, BTN_TL, BTN_TR, BTN_TL2, BTN_TR2, BTN_SELECT, BTN_START, BTN_MODE, BTN_THUMBL,
// BTN_THUMBR, and one more. Empty places are the triggers' digital buttons, filled from the triggers.
constexpr std::optional<PadButton> kGenericButtons[] = {
    PadButton::South, PadButton::East,  PadButton::Misc,      PadButton::North,      PadButton::West,      PadButton::Touchpad,
    PadButton::LeftShoulder, PadButton::RightShoulder, std::nullopt, std::nullopt, PadButton::Back, PadButton::Start,
    PadButton::Guide, PadButton::LeftStick, PadButton::RightStick, PadButton::Paddle1,
};
constexpr unsigned kLeftTriggerButton = 8, kRightTriggerButton = 9;

class Generic : public PadProtocol {
public:
    PadReport input(const GamepadState& s) override {
        uint16_t buttons = 0;
        for (unsigned i = 0; i < std::size(kGenericButtons); ++i) {
            if (kGenericButtons[i] && s.pressed(*kGenericButtons[i])) buttons |= uint16_t(1u << i);
        }
        if (s.left_trigger > 0) buttons |= uint16_t(1u << kLeftTriggerButton);
        if (s.right_trigger > 0) buttons |= uint16_t(1u << kRightTriggerButton);
        PadReport r(kReportSize);
        put16(&r[0], buttons);
        r[2] = hat_of(s);
        put16(&r[3], uint16_t(s.left_x));
        put16(&r[5], uint16_t(s.left_y));
        put16(&r[7], uint16_t(s.right_x));
        put16(&r[9], uint16_t(s.right_y));
        r[11] = trigger_byte(s.left_trigger);
        r[12] = trigger_byte(s.right_trigger);
        return r;
    }

private:
    static constexpr size_t kReportSize = 13;
};

} // namespace

const PadKind& generic_gamepad() {
    static const PadKind kind{"gamepad", kOpenVendor, kTestProduct, kGenericVersion, kGenericDescriptor, 1,
                              std::chrono::milliseconds{0},
                              [](const std::string&) -> std::unique_ptr<PadProtocol> { return std::make_unique<Generic>(); }};
    return kind;
}

} // namespace pads

const PadKind* find_pad_kind(const std::string& name) {
    for (const PadKind* kind : {&pads::generic_gamepad(), &pads::dualsense(), &pads::switch_pro()}) {
        if (kind->name == name) return kind;
    }
    return nullptr;
}

} // namespace dv::process
