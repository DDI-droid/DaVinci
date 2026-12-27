#pragma once
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "davinci/lib/input_device.hpp"

namespace dv::device {

constexpr size_t kWhyBytes = 128;

// On a part: which device plugged into its machine it is, one that plugged_in() lists. Agents' code sets it, and the machine then reads the device.
struct Hardware {
    char name[input::kDeviceNameBytes] = {};
    // Its serial number or Bluetooth address, with which it is the same device in any port; empty when it has none.
    char serial[input::kDeviceNameBytes] = {};
    // Where it is plugged in.
    char port[input::kDeviceNameBytes] = {};
    uint16_t vendor = 0, product = 0;
    bool operator==(const Hardware&) const = default;
};

// Whether the part's device is plugged in, and why it can't be read while it is. Only the part's machine writes this.
struct HardwareState {
    bool plugged_in = false;
    char why[kWhyBytes] = {};
    bool operator==(const HardwareState&) const = default;
};

// The controllers, keyboards and mice plugged into this machine now, by the file Linux reads each from.
std::map<std::string, Hardware> plugged_in();

// An agent-supplied HID descriptor for one physical part.
struct HidDescriptor {
    std::string_view name;
    uint16_t vendor = 0, product = 0;
    std::span<const uint8_t> descriptor;
    uint32_t version = 0;
};

// The descriptions to register on one child part.
struct Part {
    std::optional<Screen> screen;
    Id view; // Required when screen is set.
    std::optional<HidDescriptor> hid;
    bool output = false; // For outputs not described by Screen or HID reports.
};

struct Registration {
    Id device;
    std::vector<Id> parts;
};

// Registers a node-local device and its parts from agent-supplied descriptions.
Registration register_device(World& w, std::span<const Part> parts);

} // namespace dv::device

DV_FIELDS(dv::device::Hardware, name, serial, port, vendor, product)
DV_SPARSE(dv::device::Hardware)
DV_FIELDS(dv::device::HardwareState, plugged_in, why)
DV_SPARSE(dv::device::HardwareState)
