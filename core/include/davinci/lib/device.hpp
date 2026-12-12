#pragma once
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "davinci/lib/input_device.hpp"

namespace dv::device {

// An agent-supplied HID descriptor for one physical part.
struct HidDescriptor {
    std::string_view name;
    uint16_t vendor = 0, product = 0;
    std::span<const uint8_t> descriptor;
    uint32_t version = 0;
};

// The descriptions to register on one child part.
struct Part {
    std::optional<input::Source> source;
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
