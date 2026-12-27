#pragma once
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

#include "davinci/framework.hpp"
#include "davinci/hid.hpp"

// Input devices, real ones plugged into a machine and virtual ones made for programs, and the HID description both have.
namespace dv::input {

constexpr size_t kDeviceNameBytes = 64;

// The HID report descriptor payload and the identity shared by real and virtual devices.
struct HidDescription {
    Hash128 descriptor;
    uint32_t version = 0;
    uint16_t vendor = 0, product = 0;
    char name[kDeviceNameBytes] = {};
    bool operator==(const HidDescription&) const = default;
};

// Marks an input device: a real one under its machine's entity, or a virtual one under a program's, plugged in for that program alone while it runs.
struct InputDevice {};

// The port of every virtual device, by which it is told from the devices plugged into the machine.
constexpr const char* kVirtualPort = "davinci";

constexpr size_t kOutputReportBytes = 128;

// Raised on an input device: a report the program sent it, such as rumble or a light, its id first where the descriptor has ids.
struct OutputReport {
    uint32_t size = 0;
    uint8_t bytes[kOutputReportBytes] = {};
};

void register_device_types(World& w);

// The control a Key or Axis event moves, by the usage with page in its code; an Axis carries the value in delta.x, in its descriptor's units.
std::optional<hid::Value> control_of(const Input& in);

// The input category declared by a HID application collection, or none for an unknown descriptor.
std::optional<Source> category_from_hid(std::span<const uint8_t> descriptor);

// The description of a device with this descriptor, which is kept as a payload.
HidDescription describe(World& w, std::string_view name, uint16_t vendor, uint16_t product, std::span<const uint8_t> descriptor, uint32_t version);

// A new input device entity under parent; none when hid::read refuses the descriptor.
Id create_device(World& w, Id parent, std::string_view name, uint16_t vendor, uint16_t product, std::span<const uint8_t> descriptor,
                 uint32_t version = 0);

} // namespace dv::input

DV_FIELDS(dv::input::HidDescription, descriptor, version, vendor, product, name)
DV_DELIVERY(dv::input::HidDescription, ::dv::Delivery::Pushed, descriptor)
DV_SPARSE(dv::input::HidDescription)
DV_TAG(dv::input::InputDevice)
DV_SPARSE(dv::input::InputDevice)
DV_FIELDS(dv::input::OutputReport, size, bytes)
DV_LOCAL(dv::input::OutputReport)
