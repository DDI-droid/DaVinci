#include "davinci/lib/device.hpp"

#include <algorithm>
#include <cstring>

#include "davinci/hid.hpp"
#include "davinci/payloads.hpp"

namespace dv::device {

Registration register_device(World& w, std::span<const Part> parts) {
    if (w.device() != kNodeDevice || parts.empty()) return {};
    std::vector<uint8_t> input_reports(parts.size()), output_reports(parts.size());
    for (size_t i = 0; i < parts.size(); ++i) {
        const Part& part = parts[i];
        if (part.screen && (!part.view || !w.alive(part.view) || !w.has<ViewState>(part.view))) return {};
        bool needs_hid = part.source && *part.source != input::Source::Finger && *part.source != input::Source::Pencil;
        if (needs_hid && !part.hid) return {};
        if (part.hid) {
            std::vector<hid::Field> fields;
            if (part.hid->descriptor.empty() || !hid::read(part.hid->descriptor, fields)) return {};
            input_reports[i] = uint8_t(std::any_of(fields.begin(), fields.end(), [](const hid::Field& field) {
                return field.kind == hid::Field::Kind::Input;
            }));
            output_reports[i] = uint8_t(std::any_of(fields.begin(), fields.end(), [](const hid::Field& field) {
                return field.kind == hid::Field::Kind::Output;
            }));
            if (input_reports[i] && !part.source) return {};
            if (needs_hid && !input_reports[i]) return {};
        }
        bool has_output = part.output || part.screen.has_value() || output_reports[i];
        if (!part.source && !has_output) return {};
    }

    Id device = w.create();
    if (!device) return {};
    Registration registration;
    registration.device = device;
    auto rollback = [&]() {
        for (auto it = registration.parts.rbegin(); it != registration.parts.rend(); ++it) w.destroy(*it);
        w.destroy(device);
        return Registration{};
    };
    if (!w.set(device, Connection{kNodeDevice, 1, 0, 0, w.step_number()})) return rollback();

    for (size_t i = 0; i < parts.size(); ++i) {
        const Part& spec = parts[i];
        Id part = w.create(device);
        if (!part) return rollback();
        registration.parts.push_back(part);
        if (spec.source && (!w.add<InputSource>(part) || !w.set(part, InputCategory{*spec.source}))) return rollback();
        if (spec.screen && (!w.set(part, *spec.screen) || !w.set(part, ScreenView{spec.view}))) return rollback();
        if (spec.hid) {
            input::HidDescription description;
            description.descriptor = w.payloads().put(spec.hid->descriptor.data(), spec.hid->descriptor.size(), w.step_number());
            description.version = spec.hid->version;
            description.vendor = spec.hid->vendor;
            description.product = spec.hid->product;
            std::memcpy(description.name, spec.hid->name.data(), std::min(spec.hid->name.size(), input::kDeviceNameBytes - 1));
            if (!w.set(part, description)) return rollback();
        }
        if ((spec.output || spec.screen || output_reports[i]) && !w.add<OutputPort>(part)) return rollback();
    }
    return registration;
}

} // namespace dv::device
