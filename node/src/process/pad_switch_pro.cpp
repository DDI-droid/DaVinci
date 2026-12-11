// A Switch Pro Controller on USB: the conversation hid-nintendo and SDL hold with it (survey-process.md section 11).
#include "pad_kinds.hpp"

namespace dv::process::pads {

namespace {

constexpr uint16_t kNintendoVendor = 0x057E;
constexpr uint16_t kProControllerProduct = 0x2009;
constexpr uint32_t kProControllerVersion = 0x0210;
// hid-nintendo makes the pad and its IMU.
constexpr size_t kProControllerInputs = 2;
// A real controller reports on its own; hid-nintendo paces subcommands and rumble by reports 8 to 17 ms apart.
constexpr std::chrono::milliseconds kCadence{12};

// A real Pro Controller's USB report descriptor, as libvirtualhid has it (github.com/LizardByte/libvirtualhid).
const std::vector<uint8_t> kDescriptor = {
    0x05, 0x01, 0x15, 0x00, 0x09, 0x04, 0xA1, 0x01, 0x85, 0x30, 0x05, 0x01, 0x05, 0x09, 0x19, 0x01,
    0x29, 0x0A, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x0A, 0x55, 0x00, 0x65, 0x00, 0x81, 0x02,
    0x05, 0x09, 0x19, 0x0B, 0x29, 0x0E, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x04, 0x81, 0x02,
    0x75, 0x01, 0x95, 0x02, 0x81, 0x03, 0x0B, 0x01, 0x00, 0x01, 0x00, 0xA1, 0x00, 0x0B, 0x30, 0x00,
    0x01, 0x00, 0x0B, 0x31, 0x00, 0x01, 0x00, 0x0B, 0x32, 0x00, 0x01, 0x00, 0x0B, 0x35, 0x00, 0x01,
    0x00, 0x15, 0x00, 0x27, 0xFF, 0xFF, 0x00, 0x00, 0x75, 0x10, 0x95, 0x04, 0x81, 0x02, 0xC0, 0x0B,
    0x39, 0x00, 0x01, 0x00, 0x15, 0x00, 0x25, 0x07, 0x35, 0x00, 0x46, 0x3B, 0x01, 0x65, 0x14, 0x75,
    0x04, 0x95, 0x01, 0x81, 0x02, 0x05, 0x09, 0x19, 0x0F, 0x29, 0x12, 0x15, 0x00, 0x25, 0x01, 0x75,
    0x01, 0x95, 0x04, 0x81, 0x02, 0x75, 0x08, 0x95, 0x34, 0x81, 0x03, 0x06, 0x00, 0xFF, 0x85, 0x21,
    0x09, 0x01, 0x75, 0x08, 0x95, 0x3F, 0x81, 0x03, 0x85, 0x81, 0x09, 0x02, 0x75, 0x08, 0x95, 0x3F,
    0x81, 0x03, 0x85, 0x01, 0x09, 0x03, 0x75, 0x08, 0x95, 0x3F, 0x91, 0x83, 0x85, 0x10, 0x09, 0x04,
    0x75, 0x08, 0x95, 0x3F, 0x91, 0x83, 0x85, 0x80, 0x09, 0x05, 0x75, 0x08, 0x95, 0x3F, 0x91, 0x83,
    0x85, 0x82, 0x09, 0x06, 0x75, 0x08, 0x95, 0x3F, 0x91, 0x83, 0xC0,
};

constexpr size_t kReportSize = 64;
constexpr uint8_t kUsbCommand = 0x80, kUsbReply = 0x81, kSubcommand = 0x01, kRumbleOnly = 0x10;
constexpr uint8_t kSubcommandReply = 0x21, kFullReport = 0x30;
constexpr uint8_t kUsbStatus = 0x01, kUsbNoTimeout = 0x04, kUsbTimeout = 0x05;
constexpr uint8_t kDeviceInfo = 0x02, kSpiRead = 0x10, kPlayerLights = 0x30, kImu = 0x40;
constexpr uint8_t kAck = 0x80, kAckDeviceInfo = 0x82, kAckSpiRead = 0x90;
constexpr uint8_t kProControllerType = 0x03;
constexpr uint8_t kBatteryFullUsb = 0x91; // full, charging, powered over USB
// hid-nintendo sends queued rumble only after a report whose vibrator byte is set.
constexpr uint8_t kVibratorReady = 0x70;

// Output reports: [1] a packet counter, [2..9] rumble, left side then right, [10] a subcommand, [11..] its data.
constexpr size_t kRumbleAt = 2, kRumbleSide = 4, kSubcommandAt = 10, kSubDataAt = 11, kUsbCommandAt = 1;
// Input reports: [1] timer, [2] battery, [3..5] buttons, [6..8] and [9..11] the sticks, then IMU samples or a reply.
constexpr size_t kTimerAt = 1, kBatteryAt = 2, kButtonsAt = 3, kLeftStickAt = 6, kRightStickAt = 9, kVibratorAt = 12, kImuAt = 13;
constexpr size_t kReplyAckAt = 13, kReplyIdAt = 14, kReplyDataAt = 15, kUsbTypeAt = 3, kUsbMacAt = 4;
constexpr size_t kImuSamples = 3, kImuSampleSize = 12, kAxisSize = 2, kAxes = 3;

// Device information: firmware 4.33, the controller type, the MAC, and colours to be read from flash.
constexpr uint8_t kFirmwareMajor = 0x04, kFirmwareMinor = 0x33, kInfoFlag = 0x02, kColoursFromFlash = 0x01;
constexpr size_t kInfoTypeAt = 2, kInfoFlagAt = 3, kInfoMacAt = 4, kInfoColoursAt = 10;

// Flash reads: a little-endian address and a size, echoed before the bytes; erased flash reads 0xFF.
constexpr size_t kSpiHeader = 5, kSpiSizeAt = 4, kSpiMaxRead = kReportSize - kReplyDataAt - kSpiHeader;
constexpr uint8_t kErased = 0xFF;
// Factory calibration as libvirtualhid answers it: sticks centred at 0x800 with 0x7FF each way; no IMU offsets,
// accelerometer scale 0x4000 and gyro scale 0x343B. No user calibration, so its magic reads erased.
constexpr uint32_t kStickCalibrationAt = 0x603D, kImuCalibrationAt = 0x6020;
constexpr std::array<uint8_t, 18> kStickCalibration = {0xFF, 0xF7, 0x7F, 0x00, 0x08, 0x80, 0xFF, 0xF7, 0x7F,
                                                       0x00, 0x08, 0x80, 0xFF, 0xF7, 0x7F, 0xFF, 0xF7, 0x7F};
constexpr std::array<uint8_t, 24> kImuCalibration = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x40,
                                                     0x00, 0x40, 0x00, 0x40, 0x00, 0x00, 0x00, 0x00,
                                                     0x00, 0x00, 0x3B, 0x34, 0x3B, 0x34, 0x3B, 0x34};
constexpr int kStickCentre = 0x800, kStickRange = 0x7FF;
constexpr int16_t kAxisMax = INT16_MAX;
// With that calibration SDL reads 4096 raw units a g and 13371/936 a degree per second.
constexpr float kAccelPerG = 4096.0f, kGyroPerDegree = 13371.0f / 936.0f;

struct Bit {
    PadButton button;
    uint8_t byte, mask;
};
constexpr Bit kButtons[] = {
    {PadButton::West, 0, 0x01},  {PadButton::North, 0, 0x02},     {PadButton::South, 0, 0x04},
    {PadButton::East, 0, 0x08},  {PadButton::RightShoulder, 0, 0x40}, {PadButton::Back, 1, 0x01},
    {PadButton::Start, 1, 0x02}, {PadButton::RightStick, 1, 0x04}, {PadButton::LeftStick, 1, 0x08},
    {PadButton::Guide, 1, 0x10}, {PadButton::Misc, 1, 0x20},       {PadButton::DpadDown, 2, 0x01},
    {PadButton::DpadUp, 2, 0x02}, {PadButton::DpadRight, 2, 0x04}, {PadButton::DpadLeft, 2, 0x08},
    {PadButton::LeftShoulder, 2, 0x40},
};
constexpr uint8_t kRightTriggerBit = 0x80, kLeftTriggerBit = 0x80; // ZR in the first byte, ZL in the third
constexpr size_t kRightTriggerByte = 0, kLeftTriggerByte = 2;

// Rumble amplitude by code index, hid-nintendo's joycon_rumble_amplitudes.
constexpr uint16_t kAmplitudes[] = {
    0,   10,  12,  14,  17,  20,  24,  28,  33,  40,  47,  56,  67,  80,  95,  112, 117, 123, 128, 134, 140,
    146, 152, 159, 166, 173, 181, 189, 198, 206, 215, 225, 230, 235, 240, 245, 251, 256, 262, 268, 273, 279,
    286, 292, 298, 305, 311, 318, 325, 332, 340, 347, 355, 362, 370, 378, 387, 395, 404, 413, 422, 431, 440,
    450, 460, 470, 480, 491, 501, 512, 524, 535, 547, 559, 571, 584, 596, 609, 623, 636, 650, 665, 679, 694,
    709, 725, 741, 757, 773, 790, 808, 825, 843, 862, 881, 900, 920, 940, 960, 981, 1003,
};
constexpr uint32_t kMaxAmplitude = 1003, kMaxStrength = 65535;
constexpr uint8_t kHighAmpMask = 0xFE, kLowAmpBase = 0x40, kLightsOn = 0x0F, kNibble = 0x0F;
constexpr unsigned kNibbleBits = 4;
constexpr unsigned kHighBitShift = 7;

// One side's four rumble bytes carry a high- and a low-band amplitude code; the stronger is the side's strength.
uint16_t rumble_strength(const uint8_t* side) {
    size_t high = size_t(side[1] & kHighAmpMask) / 2;
    size_t low = side[3] < kLowAmpBase ? 0 : 2 * size_t(side[3] - kLowAmpBase) + (side[2] >> kHighBitShift);
    auto amplitude = [](size_t i) { return i < std::size(kAmplitudes) ? kAmplitudes[i] : kAmplitudes[std::size(kAmplitudes) - 1]; };
    return uint16_t(std::max(amplitude(high), amplitude(low)) * kMaxStrength / kMaxAmplitude);
}

uint32_t le32(const uint8_t* at) {
    uint32_t v = 0;
    for (size_t i = sizeof(v); i-- > 0;) v = (v << kByteBits) | at[i];
    return v;
}

// A 12-bit stick position; Nintendo's y grows upward, SDL's downward.
uint16_t stick12(int16_t v, bool flip) {
    int scaled = int(std::lround(float(v) * kStickRange / kAxisMax));
    return uint16_t(std::clamp(kStickCentre + (flip ? -scaled : scaled), 0, kStickCentre + kStickRange));
}

void put_stick(uint8_t* at, int16_t x, int16_t y) {
    uint16_t px = stick12(x, false), py = stick12(y, true);
    at[0] = uint8_t(px & kByteMask);
    at[1] = uint8_t((px >> kByteBits) | ((py & kNibble) << kNibbleBits));
    at[2] = uint8_t(py >> kNibbleBits);
}

// SDL turns the controller's axes into its own as x = -y', y = z', z = -x' (SDL_hidapi_switch.c); this inverts it.
std::array<int16_t, kAxes> controller_axes(const std::array<float, 3>& sdl, float per_unit) {
    return {clamp16(-sdl[2] * per_unit), clamp16(-sdl[0] * per_unit), clamp16(sdl[1] * per_unit)};
}

class SwitchPro : public PadProtocol {
public:
    explicit SwitchPro(const std::string& unique) : mac_(mac_of(unique)) {}

    PadReport input(const GamepadState& s) override {
        PadReport r = header(kFullReport, s);
        if (!imu_on_) return r;
        auto accel = controller_axes(s.accel, kAccelPerG / kStandardGravity);
        auto gyro = controller_axes(s.gyro, kDegreesPerRadian * kGyroPerDegree);
        for (size_t sample = 0; sample < kImuSamples; ++sample) {
            uint8_t* at = &r[kImuAt + sample * kImuSampleSize];
            for (size_t i = 0; i < kAxes; ++i) {
                put16(at + i * kAxisSize, uint16_t(accel[i]));
                put16(at + (kAxes + i) * kAxisSize, uint16_t(gyro[i]));
            }
        }
        return r;
    }

    std::vector<PadReport> output(std::span<const uint8_t> r, const GamepadState& s, PadFeedback& f) override {
        if (r.size() > kUsbCommandAt && r[0] == kUsbCommand) return usb_reply(r[kUsbCommandAt]);
        if (r.size() < kSubcommandAt || (r[0] != kSubcommand && r[0] != kRumbleOnly)) return {};
        f.rumble_strong = rumble_strength(&r[kRumbleAt]);
        f.rumble_weak = rumble_strength(&r[kRumbleAt + kRumbleSide]);
        if (r[0] != kSubcommand || r.size() <= kSubcommandAt) return {};
        return {subcommand_reply(r, s, f)};
    }

private:
    PadReport header(uint8_t id, const GamepadState& s) {
        PadReport r(kReportSize);
        r[0] = id;
        r[kTimerAt] = timer_++;
        r[kBatteryAt] = kBatteryFullUsb;
        r[kVibratorAt] = kVibratorReady;
        uint8_t* b = &r[kButtonsAt];
        for (const Bit& bit : kButtons) {
            if (s.pressed(bit.button)) b[bit.byte] |= bit.mask;
        }
        if (s.right_trigger > 0) b[kRightTriggerByte] |= kRightTriggerBit;
        if (s.left_trigger > 0) b[kLeftTriggerByte] |= kLeftTriggerBit;
        put_stick(&r[kLeftStickAt], s.left_x, s.left_y);
        put_stick(&r[kRightStickAt], s.right_x, s.right_y);
        return r;
    }

    std::vector<PadReport> usb_reply(uint8_t command) const {
        if (command == kUsbNoTimeout || command == kUsbTimeout) return {};
        PadReport r(kReportSize);
        r[0] = kUsbReply;
        r[kUsbCommandAt] = command;
        if (command == kUsbStatus) {
            r[kUsbTypeAt] = kProControllerType;
            std::copy(mac_.rbegin(), mac_.rend(), r.begin() + kUsbMacAt);
        }
        return {r};
    }

    PadReport subcommand_reply(std::span<const uint8_t> request, const GamepadState& s, PadFeedback& f) {
        uint8_t id = request[kSubcommandAt];
        uint8_t first = request.size() > kSubDataAt ? request[kSubDataAt] : 0;
        PadReport r = header(kSubcommandReply, s);
        r[kReplyAckAt] = kAck;
        r[kReplyIdAt] = id;
        uint8_t* data = &r[kReplyDataAt];
        if (id == kDeviceInfo) {
            r[kReplyAckAt] = kAckDeviceInfo;
            data[0] = kFirmwareMajor;
            data[1] = kFirmwareMinor;
            data[kInfoTypeAt] = kProControllerType;
            data[kInfoFlagAt] = kInfoFlag;
            std::copy(mac_.begin(), mac_.end(), data + kInfoMacAt);
            data[kInfoColoursAt] = kColoursFromFlash;
            data[kInfoColoursAt + 1] = kColoursFromFlash;
        } else if (id == kSpiRead && request.size() >= kSubDataAt + kSpiHeader) {
            r[kReplyAckAt] = kAckSpiRead;
            std::copy_n(&request[kSubDataAt], kSpiHeader, data);
            read_flash(le32(&request[kSubDataAt]), std::min<size_t>(request[kSubDataAt + kSpiSizeAt], kSpiMaxRead), data + kSpiHeader);
        } else if (id == kPlayerLights) {
            f.player_lights = uint8_t(first & kLightsOn);
        } else if (id == kImu) {
            imu_on_ = first != 0;
            f.motion = imu_on_;
        }
        return r;
    }

    static void read_flash(uint32_t address, size_t size, uint8_t* out) {
        std::fill_n(out, size, kErased);
        auto overlay = [&](uint32_t at, const auto& bytes) {
            for (size_t i = 0; i < size; ++i) {
                uint32_t a = address + uint32_t(i);
                if (a >= at && a < at + bytes.size()) out[i] = bytes[a - at];
            }
        };
        overlay(kStickCalibrationAt, kStickCalibration);
        overlay(kImuCalibrationAt, kImuCalibration);
    }

    std::array<uint8_t, 6> mac_;
    uint8_t timer_ = 0;
    bool imu_on_ = true;
};

} // namespace

const PadKind& switch_pro() {
    static const PadKind kind{"switch-pro", kNintendoVendor, kProControllerProduct, kProControllerVersion, kDescriptor,
                              kProControllerInputs, kCadence,
                              [](const std::string& unique) -> std::unique_ptr<PadProtocol> { return std::make_unique<SwitchPro>(unique); }};
    return kind;
}

} // namespace dv::process::pads
