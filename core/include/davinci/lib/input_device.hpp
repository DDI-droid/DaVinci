#pragma once
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

#include "davinci/framework.hpp"

// App-facing virtual HID devices and the shared HID description for real or virtual parts.
namespace dv::input {

constexpr size_t kDeviceNameBytes = 64;

// The HID report descriptor payload and the identity shared by real and virtual devices.
struct HidDescription {
    Hash128 descriptor;
    uint32_t version = 0;
    uint16_t vendor = 0, product = 0;
    char name[kDeviceNameBytes] = {};
};

// Marks a virtual HID device for an app.
struct InputDevice {};

void register_device_types(World& w);

// The input category declared by a HID application collection, or none for an unknown descriptor.
std::optional<Source> category_from_hid(std::span<const uint8_t> descriptor);

// A new input device element under parent; none when hid::read refuses the descriptor.
Id create_device(World& w, Id parent, std::string_view name, uint16_t vendor, uint16_t product, std::span<const uint8_t> descriptor,
                 uint32_t version = 0);

} // namespace dv::input

DV_FIELDS(dv::input::HidDescription, descriptor, version, vendor, product, name)
DV_DELIVERY(dv::input::HidDescription, ::dv::Delivery::Pushed, descriptor)
DV_SPARSE(dv::input::HidDescription)
DV_TAG(dv::input::InputDevice)
DV_SPARSE(dv::input::InputDevice)
