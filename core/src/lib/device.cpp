#include "davinci/lib/device.hpp"

#include <algorithm>
#include <cstring>

#include "davinci/hid.hpp"
#include "davinci/payloads.hpp"

namespace dv::device {

std::map<std::string, Hardware> plugged_in() { return {}; }

Registration register_device(World& w, std::span<const Part> parts) {
    if (w.device() != kNodeDevice || parts.empty()) return {};
    std::vector<uint8_t> input_reports(parts.size()), output_reports(parts.size());
    std::vector<std::optional<input::Source>> categories(parts.size());
    for (size_t i = 0; i < parts.size(); ++i) {
        const Part& part = parts[i];
        if (part.screen && (!part.view || !w.alive(part.view) || !w.has<ViewState>(part.view))) return {};
        if (part.hid) {
            std::vector<hid::Field> fields;
            if (part.hid->descriptor.empty() || !hid::read(part.hid->descriptor, fields)) return {};
            categories[i] = input::category_from_hid(part.hid->descriptor);
            input_reports[i] = uint8_t(std::any_of(fields.begin(), fields.end(), [](const hid::Field& field) {
                return field.kind == hid::Field::Kind::Input;
            }));
            output_reports[i] = uint8_t(std::any_of(fields.begin(), fields.end(), [](const hid::Field& field) {
                return field.kind == hid::Field::Kind::Output;
            }));
        }
        bool has_input = input_reports[i];
        bool has_output = part.output || part.screen.has_value() || output_reports[i];
        if (!has_input && !has_output) return {};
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

    for (size_t i = 0; i < parts.size(); ++i) {
        const Part& spec = parts[i];
        Id part = w.create(device);
        if (!part) return rollback();
        registration.parts.push_back(part);
        if (input_reports[i] && !w.add<InputSource>(part)) return rollback();
        if (input_reports[i] && categories[i] && !w.set(part, InputCategory{*categories[i]})) return rollback();
        if (spec.screen && (!w.set(part, *spec.screen) || !w.set(part, ScreenView{spec.view}))) return rollback();
        if (spec.hid) {
            const HidDescriptor& given = *spec.hid;
            if (!w.set(part, input::describe(w, given.name, given.vendor, given.product, given.descriptor, given.version))) return rollback();
        }
        if ((spec.output || spec.screen || output_reports[i]) && !w.add<OutputPort>(part)) return rollback();
    }
    return registration;
}

} // namespace dv::device
