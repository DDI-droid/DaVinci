#pragma once
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

// HID report descriptors, the USB standard's description of an input device: building, reading and packing reports.
namespace dv::hid {

// Linux's HID_MAX_DESCRIPTOR_SIZE, the most uhid accepts.
constexpr size_t kMaxDescriptorBytes = 4096;

// Usage pages and usages from the HID Usage Tables.
constexpr uint16_t kGenericDesktop = 0x01, kButtonPage = 0x09, kKeyboardKeypad = 0x07, kDigitizers = 0x0D;
constexpr uint16_t kMouse = 0x02, kJoystick = 0x04, kGamePad = 0x05, kKeyboard = 0x06, kTouchPad = 0x05;
constexpr uint16_t kX = 0x30, kY = 0x31, kZ = 0x32, kRx = 0x33, kRy = 0x34, kRz = 0x35, kHatSwitch = 0x39;
// A usage with its page, as reports and extended usage items carry it.
constexpr uint32_t usage(uint16_t page, uint16_t id) { return uint32_t(page) << 16 | id; }

// Main item flags; 0 is data, array, absolute.
constexpr uint32_t kConstant = 0x01, kVariable = 0x02, kNullState = 0x40;
constexpr uint8_t kApplication = 0x01;

// Writes descriptor items in order, each value in the fewest bytes that hold it.
class Builder {
public:
    Builder& usage_page(uint32_t page);
    Builder& usage(uint32_t id);
    Builder& usage_min(uint32_t id);
    Builder& usage_max(uint32_t id);
    Builder& logical_min(int32_t v);
    Builder& logical_max(int32_t v);
    Builder& physical_min(int32_t v);
    Builder& physical_max(int32_t v);
    Builder& unit(uint32_t unit);
    Builder& report_size(uint32_t bits);
    Builder& report_count(uint32_t count);
    Builder& report_id(uint8_t id);
    Builder& input(uint32_t flags);
    Builder& output(uint32_t flags);
    Builder& feature(uint32_t flags);
    Builder& collection(uint8_t kind);
    Builder& end_collection();
    const std::vector<uint8_t>& bytes() const { return bytes_; }

private:
    Builder& item(uint8_t prefix, uint32_t value, bool is_signed);
    std::vector<uint8_t> bytes_;
};

// A gamepad: buttons, an optional 8-way hat, sticks as 16-bit X Y then Rx Ry, triggers as 8-bit Z then Rz.
struct Gamepad {
    uint8_t buttons = 0;
    bool hat = false;
    uint8_t sticks = 0;
    uint8_t triggers = 0;
};
constexpr uint8_t kMaxSticks = 2, kMaxTriggers = 2;
// Its descriptor, which Linux's generic HID driver makes a joystick; empty with no controls or past the maxima.
std::vector<uint8_t> gamepad(const Gamepad& g);

// One main item: `count` values of `size` bits from bit `offset` of its report, after the report's id byte.
struct Field {
    enum class Kind : uint8_t { Input, Output, Feature };
    Kind kind = Kind::Input;
    uint32_t application = 0; // Usage of the enclosing Application collection.
    uint8_t report_id = 0;
    uint32_t flags = 0;
    uint32_t offset = 0, size = 0, count = 0;
    int32_t logical_min = 0, logical_max = 0;
    // A variable field's usage per value, the last repeating; an array field's selectable usages, from logical_min.
    std::vector<uint32_t> usages;
};

// The fields a descriptor declares, in order; false for bytes that are not a well-formed descriptor.
bool read(std::span<const uint8_t> descriptor, std::vector<Field>& out);
// A report's length without its id byte.
size_t report_bytes(std::span<const Field> fields, Field::Kind kind, uint8_t report_id);

// A control's value, by its usage with page.
struct Value {
    uint32_t usage = 0;
    int32_t value = 0;
};

// The input report with these values and every other control at rest, its id byte first when it has one.
std::vector<uint8_t> pack(std::span<const Field> fields, uint8_t report_id, std::span<const Value> values);

} // namespace dv::hid
