#pragma once
#include <cstdint>
#include <span>
#include <string_view>

#include "davinci/framework.hpp"

// Input devices for apps: elements a DaVinciProcess's app sees as the devices their HID descriptors describe.
namespace dv::input {

constexpr size_t kDeviceNameBytes = 64;

// On a child of a DaVinciProcess element: the device's HID report descriptor as a payload, its ids and its name.
struct InputDevice {
    Hash128 descriptor;
    uint32_t version = 0;
    uint16_t vendor = 0, product = 0;
    char name[kDeviceNameBytes] = {};
};

void register_device_types(World& w);

// A new input device element under parent; none when hid::read refuses the descriptor.
Id create_device(World& w, Id parent, std::string_view name, uint16_t vendor, uint16_t product, std::span<const uint8_t> descriptor,
                 uint32_t version = 0);

} // namespace dv::input

DV_FIELDS(dv::input::InputDevice, descriptor, version, vendor, product, name)
DV_SPARSE(dv::input::InputDevice)
