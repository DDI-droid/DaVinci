#include "davinci/lib/input_device.hpp"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <vector>

#include "davinci/lib/device.hpp"
#include "davinci/payloads.hpp"

namespace dv::input {

std::optional<Source> category_from_hid(std::span<const uint8_t> descriptor) {
    std::vector<hid::Field> fields;
    if (!hid::read(descriptor, fields)) return std::nullopt;
    std::optional<Source> category;
    for (const hid::Field& field : fields) {
        if (field.kind != hid::Field::Kind::Input) continue;
        std::optional<Source> next;
        switch (field.application) {
        case hid::usage(hid::kGenericDesktop, hid::kJoystick):
        case hid::usage(hid::kGenericDesktop, hid::kGamePad): next = Source::Gamepad; break;
        case hid::usage(hid::kGenericDesktop, hid::kKeyboard): next = Source::Keyboard; break;
        case hid::usage(hid::kDigitizers, hid::kTouchPad): next = Source::Trackpad; break;
        }
        if (!next) continue;
        if (category && *category != *next) return std::nullopt;
        category = next;
    }
    return category;
}

void register_device_types(World& w) {
    w.component<InputDevice>(Storage::Sparse);
    w.component<HidDescription>(Storage::Sparse);
    w.component<OutputReport>(Storage::Sparse, kTypeNoSync | kTypeNoSave);
    w.component<device::Hardware>(Storage::Sparse);
    // Neither a copy of a part nor a board that opens again knows yet what is plugged in.
    w.component<device::HardwareState>(Storage::Sparse, kTypeNoCopy | kTypeNoSave);
}

std::optional<hid::Value> control_of(const Input& in) {
    if (in.kind == Kind::Key) return hid::Value{in.code, in.phase != Phase::Up && in.phase != Phase::Cancel};
    if (in.kind == Kind::Axis) return hid::Value{in.code, int32_t(std::clamp(double(in.delta.x), double(INT32_MIN), double(INT32_MAX)))};
    return std::nullopt;
}

HidDescription describe(World& w, std::string_view name, uint16_t vendor, uint16_t product, std::span<const uint8_t> descriptor, uint32_t version) {
    HidDescription d;
    d.descriptor = w.payloads().put(descriptor.data(), descriptor.size(), w.step_number());
    d.version = version;
    d.vendor = vendor;
    d.product = product;
    std::memcpy(d.name, name.data(), std::min(name.size(), kDeviceNameBytes - 1));
    return d;
}

Id create_device(World& w, Id parent, std::string_view name, uint16_t vendor, uint16_t product, std::span<const uint8_t> descriptor,
                 uint32_t version) {
    std::vector<hid::Field> fields;
    if (descriptor.empty() || !hid::read(descriptor, fields)) return {};
    Id id = w.create(parent);
    if (!id) return {};
    if (w.set(id, describe(w, name, vendor, product, descriptor, version)) && w.add<InputDevice>(id)) return id;
    w.destroy(id);
    return {};
}

} // namespace dv::input
