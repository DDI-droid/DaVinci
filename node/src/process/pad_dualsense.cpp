// A DualSense on USB, as hid-playstation and SDL expect it (survey-process.md section 11).
#include <chrono>

#include "pad_kinds.hpp"

namespace dv::process::pads {

namespace {

using Clock = std::chrono::steady_clock;

constexpr uint16_t kSonyVendor = 0x054C;
constexpr uint16_t kDualSenseProduct = 0x0CE6;
constexpr uint32_t kDualSenseVersion = 0x0100;
// hid-playstation makes the pad, its motion sensors and its touchpad.
constexpr size_t kDualSenseInputs = 3;

// A real DualSense's USB report descriptor, as inputtino has it from github.com/nondebug/dualsense.
const std::vector<uint8_t> kDescriptor = {
    0x05, 0x01, 0x09, 0x05, 0xA1, 0x01, 0x85, 0x01, 0x09, 0x30, 0x09, 0x31, 0x09, 0x32, 0x09, 0x35,
    0x09, 0x33, 0x09, 0x34, 0x15, 0x00, 0x26, 0xFF, 0x00, 0x75, 0x08, 0x95, 0x06, 0x81, 0x02, 0x06,
    0x00, 0xFF, 0x09, 0x20, 0x95, 0x01, 0x81, 0x02, 0x05, 0x01, 0x09, 0x39, 0x15, 0x00, 0x25, 0x07,
    0x35, 0x00, 0x46, 0x3B, 0x01, 0x65, 0x14, 0x75, 0x04, 0x95, 0x01, 0x81, 0x42, 0x65, 0x00, 0x05,
    0x09, 0x19, 0x01, 0x29, 0x0F, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x0F, 0x81, 0x02, 0x06,
    0x00, 0xFF, 0x09, 0x21, 0x95, 0x0D, 0x81, 0x02, 0x06, 0x00, 0xFF, 0x09, 0x22, 0x15, 0x00, 0x26,
    0xFF, 0x00, 0x75, 0x08, 0x95, 0x34, 0x81, 0x02, 0x85, 0x02, 0x09, 0x23, 0x95, 0x2F, 0x91, 0x02,
    0x85, 0x05, 0x09, 0x33, 0x95, 0x28, 0xB1, 0x02, 0x85, 0x08, 0x09, 0x34, 0x95, 0x2F, 0xB1, 0x02,
    0x85, 0x09, 0x09, 0x24, 0x95, 0x13, 0xB1, 0x02, 0x85, 0x0A, 0x09, 0x25, 0x95, 0x1A, 0xB1, 0x02,
    0x85, 0x20, 0x09, 0x26, 0x95, 0x3F, 0xB1, 0x02, 0x85, 0x21, 0x09, 0x27, 0x95, 0x04, 0xB1, 0x02,
    0x85, 0x22, 0x09, 0x40, 0x95, 0x3F, 0xB1, 0x02, 0x85, 0x80, 0x09, 0x28, 0x95, 0x3F, 0xB1, 0x02,
    0x85, 0x81, 0x09, 0x29, 0x95, 0x3F, 0xB1, 0x02, 0x85, 0x82, 0x09, 0x2A, 0x95, 0x09, 0xB1, 0x02,
    0x85, 0x83, 0x09, 0x2B, 0x95, 0x3F, 0xB1, 0x02, 0x85, 0x84, 0x09, 0x2C, 0x95, 0x3F, 0xB1, 0x02,
    0x85, 0x85, 0x09, 0x2D, 0x95, 0x02, 0xB1, 0x02, 0x85, 0xA0, 0x09, 0x2E, 0x95, 0x01, 0xB1, 0x02,
    0x85, 0xE0, 0x09, 0x2F, 0x95, 0x3F, 0xB1, 0x02, 0x85, 0xF0, 0x09, 0x30, 0x95, 0x3F, 0xB1, 0x02,
    0x85, 0xF1, 0x09, 0x31, 0x95, 0x3F, 0xB1, 0x02, 0x85, 0xF2, 0x09, 0x32, 0x95, 0x0F, 0xB1, 0x02,
    0x85, 0xF4, 0x09, 0x35, 0x95, 0x3F, 0xB1, 0x02, 0x85, 0xF5, 0x09, 0x36, 0x95, 0x03, 0xB1, 0x02,
    0xC0,
};

// The feature reports hid-playstation and SDL read, with inputtino's contents: calibration (no gyro bias, +-10000
// for the gyro's and accelerometer's ranges), pairing information (the MAC goes at kMacAt), firmware information.
const PadReport kCalibration = {
    0x05, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x27, 0xF0, 0xD8, 0x10, 0x27, 0xF0, 0xD8, 0x10,
    0x27, 0xF0, 0xD8, 0xF4, 0x01, 0xF4, 0x01, 0x10, 0x27, 0xF0, 0xD8, 0x10, 0x27, 0xF0, 0xD8, 0x10,
    0x27, 0xF0, 0xD8, 0x0B, 0x00, 0x00, 0x00, 0x00, 0x00,
};
const PadReport kPairing = {
    0x09, 0x74, 0xE7, 0xD6, 0x3A, 0x53, 0x35, 0x08, 0x25, 0x00, 0x1E, 0x00, 0xEE, 0x74, 0xD0, 0xBC,
    0x00, 0x00, 0x00, 0x00,
};
const PadReport kFirmware = {
    0x20, 0x4A, 0x75, 0x6E, 0x20, 0x31, 0x39, 0x20, 0x32, 0x30, 0x32, 0x33, 0x31, 0x34, 0x3A, 0x34,
    0x37, 0x3A, 0x33, 0x34, 0x03, 0x00, 0x44, 0x00, 0x08, 0x02, 0x00, 0x01, 0x36, 0x00, 0x00, 0x01,
    0xC1, 0xC8, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x54, 0x01, 0x00, 0x00,
    0x14, 0x00, 0x00, 0x00, 0x0B, 0x00, 0x01, 0x00, 0x06, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};
constexpr uint8_t kCalibrationId = 0x05, kPairingId = 0x09, kFirmwareId = 0x20;
constexpr size_t kMacAt = 1;

// Input report 0x01, laid out as hid-playstation's dualsense_input_report.
constexpr uint8_t kInputId = 0x01;
constexpr size_t kInputSize = 64;
constexpr size_t kLeftXAt = 1, kLeftYAt = 2, kRightXAt = 3, kRightYAt = 4, kLeftTriggerAt = 5, kRightTriggerAt = 6;
constexpr size_t kSequenceAt = 7, kButtonsAt = 8, kGyroAt = 16, kAccelAt = 22, kTimestampAt = 28, kTouchAt = 33, kStatusAt = 53;
constexpr size_t kAxisSize = 2, kTouchSize = 4;
constexpr uint8_t kTouchInactive = 0x80, kTouchIdMask = 0x7F, kNibble = 0x0F, kNibbleBits = 4;
constexpr float kTouchWidth = 1920, kTouchHeight = 1080;
constexpr uint8_t kStatusFull = 0x2A; // charging status 2 (full), capacity 10
// The calibration above makes 20 raw units a degree per second and 10000 a g.
constexpr float kGyroPerDegree = 20.0f, kAccelPerG = 10000.0f;
constexpr uint64_t kTimestampPerMicrosecond = 3;

struct Bit {
    PadButton button;
    uint8_t byte, mask;
};
// buttons[0] holds the hat in its low nibble.
constexpr Bit kButtons[] = {
    {PadButton::West, 0, 0x10},         {PadButton::South, 0, 0x20},      {PadButton::East, 0, 0x40},
    {PadButton::North, 0, 0x80},        {PadButton::LeftShoulder, 1, 0x01}, {PadButton::RightShoulder, 1, 0x02},
    {PadButton::Back, 1, 0x10},         {PadButton::Start, 1, 0x20},      {PadButton::LeftStick, 1, 0x40},
    {PadButton::RightStick, 1, 0x80},   {PadButton::Guide, 2, 0x01},      {PadButton::Touchpad, 2, 0x02},
    {PadButton::Misc, 2, 0x04},
};
constexpr uint8_t kLeftTriggerBit = 0x04, kRightTriggerBit = 0x08;

// Output report 0x02, laid out as hid-playstation's dualsense_output_report_common.
constexpr uint8_t kOutputId = 0x02;
constexpr size_t kFlag0At = 1, kFlag1At = 2, kMotorRightAt = 3, kMotorLeftAt = 4, kFlag2At = 39, kPlayerLedsAt = 44, kLightbarAt = 45;
constexpr uint8_t kFlag0Vibration = 0x01, kFlag1Lightbar = 0x04, kFlag1PlayerLeds = 0x10, kFlag2Vibration = 0x04;
constexpr uint8_t kPlayerLedsMask = 0x1F;
constexpr uint16_t kMotorScale = 257;

class DualSense : public PadProtocol {
public:
    explicit DualSense(const std::string& unique) : mac_(mac_of(unique)), start_(Clock::now()) {}

    PadReport input(const GamepadState& s) override {
        PadReport r(kInputSize);
        r[0] = kInputId;
        r[kLeftXAt] = stick_byte(s.left_x);
        r[kLeftYAt] = stick_byte(s.left_y);
        r[kRightXAt] = stick_byte(s.right_x);
        r[kRightYAt] = stick_byte(s.right_y);
        r[kLeftTriggerAt] = trigger_byte(s.left_trigger);
        r[kRightTriggerAt] = trigger_byte(s.right_trigger);
        r[kSequenceAt] = sequence_++;
        put_buttons(s, &r[kButtonsAt]);
        for (size_t i = 0; i < s.gyro.size(); ++i) {
            put16(&r[kGyroAt + i * kAxisSize], uint16_t(clamp16(s.gyro[i] * kDegreesPerRadian * kGyroPerDegree)));
            put16(&r[kAccelAt + i * kAxisSize], uint16_t(clamp16(s.accel[i] / kStandardGravity * kAccelPerG)));
        }
        auto micros = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start_).count();
        uint32_t stamp = uint32_t(uint64_t(micros) * kTimestampPerMicrosecond);
        put16(&r[kTimestampAt], uint16_t(stamp));
        put16(&r[kTimestampAt + kAxisSize], uint16_t(stamp >> (2 * kByteBits)));
        for (size_t i = 0; i < s.touch.size(); ++i) put_touch(i, s.touch[i], &r[kTouchAt + i * kTouchSize]);
        r[kStatusAt] = kStatusFull;
        return r;
    }

    std::optional<PadReport> feature(uint8_t id) override {
        if (id == kCalibrationId) return kCalibration;
        if (id == kFirmwareId) return kFirmware;
        if (id != kPairingId) return std::nullopt;
        PadReport pairing = kPairing;
        std::copy(mac_.begin(), mac_.end(), pairing.begin() + kMacAt);
        return pairing;
    }

    std::vector<PadReport> output(std::span<const uint8_t> r, const GamepadState&, PadFeedback& f) override {
        if (r.size() <= kMotorLeftAt || r[0] != kOutputId) return {};
        bool vibration = (r[kFlag0At] & kFlag0Vibration) || (r.size() > kFlag2At && (r[kFlag2At] & kFlag2Vibration));
        if (vibration) {
            f.rumble_strong = uint16_t(r[kMotorLeftAt] * kMotorScale);
            f.rumble_weak = uint16_t(r[kMotorRightAt] * kMotorScale);
        }
        if (r.size() < kLightbarAt + 3) return {};
        if (r[kFlag1At] & kFlag1Lightbar) f.light = std::array<uint8_t, 3>{r[kLightbarAt], r[kLightbarAt + 1], r[kLightbarAt + 2]};
        if (r[kFlag1At] & kFlag1PlayerLeds) f.player_lights = uint8_t(r[kPlayerLedsAt] & kPlayerLedsMask);
        return {};
    }

private:
    static void put_buttons(const GamepadState& s, uint8_t* b) {
        b[0] = hat_of(s);
        for (const Bit& bit : kButtons) {
            if (s.pressed(bit.button)) b[bit.byte] |= bit.mask;
        }
        if (s.left_trigger > 0) b[1] |= kLeftTriggerBit;
        if (s.right_trigger > 0) b[1] |= kRightTriggerBit;
    }

    // A contact keeps its id while down; a new one takes the next id, as the pad numbers touches.
    void put_touch(size_t i, const PadTouch& t, uint8_t* p) {
        if (t.down && !down_[i]) ids_[i] = uint8_t(next_id_++ & kTouchIdMask);
        down_[i] = t.down;
        if (!t.down) {
            p[0] = uint8_t(kTouchInactive | ids_[i]);
            return;
        }
        auto x = uint16_t(std::lround(std::clamp(t.x, 0.0f, 1.0f) * (kTouchWidth - 1)));
        auto y = uint16_t(std::lround(std::clamp(t.y, 0.0f, 1.0f) * (kTouchHeight - 1)));
        p[0] = ids_[i];
        p[1] = uint8_t(x & kByteMask);
        p[2] = uint8_t(((x >> kByteBits) & kNibble) | ((y & kNibble) << kNibbleBits));
        p[3] = uint8_t(y >> kNibbleBits);
    }

    std::array<uint8_t, 6> mac_;
    Clock::time_point start_;
    uint8_t sequence_ = 0;
    uint8_t next_id_ = 0;
    std::array<uint8_t, 2> ids_{};
    std::array<bool, 2> down_{};
};

} // namespace

const PadKind& dualsense() {
    static const PadKind kind{"dualsense", kSonyVendor, kDualSenseProduct, kDualSenseVersion, kDescriptor, kDualSenseInputs,
                              std::chrono::milliseconds{0},
                              [](const std::string& unique) -> std::unique_ptr<PadProtocol> { return std::make_unique<DualSense>(unique); }};
    return kind;
}

} // namespace dv::process::pads
