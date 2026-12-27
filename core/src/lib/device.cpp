#include "davinci/lib/device.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <system_error>

#include "davinci/hid.hpp"
#include "davinci/payloads.hpp"

namespace dv::device {

namespace {

constexpr const char* kInputClass = "/sys/class/input";
constexpr const char* kInputDir = "/dev/input/";
// Linux's EV_KEY, EV_REL and EV_ABS, and its properties of a surface that is touched: INPUT_PROP_POINTER and INPUT_PROP_DIRECT.
constexpr unsigned long kKeys = 1u << 1, kMotion = 1u << 2, kAxes = 1u << 3, kTouched = 1u << 0 | 1u << 1;

std::string line_in(const std::filesystem::path& file) {
    std::ifstream in(file);
    std::string line;
    std::getline(in, line);
    return line;
}

unsigned long hex_in(const std::filesystem::path& file) { return std::strtoul(line_in(file).c_str(), nullptr, 16); }

void copy(char (&to)[input::kDeviceNameBytes], const std::string& from) { std::memcpy(to, from.data(), std::min(from.size(), sizeof(to) - 1)); }

} // namespace

std::map<std::string, Hardware> plugged_in() {
    std::map<std::string, Hardware> here;
    std::error_code none;
    for (const auto& entry : std::filesystem::directory_iterator(kInputClass, none)) {
        const std::filesystem::path device = entry.path() / "device";
        const std::string file = entry.path().filename().string(), port = line_in(device / "phys");
        // Linux takes the file away before the entry here.
        if (!file.starts_with("event") || port == input::kVirtualPort || !std::filesystem::exists(kInputDir + file, none)) continue;
        const unsigned long has = hex_in(device / "capabilities/ev");
        if (!(has & (kKeys | kMotion | kAxes)) || (has & kAxes && hex_in(device / "properties") & kTouched)) continue;
        Hardware hardware;
        copy(hardware.name, line_in(device / "name"));
        copy(hardware.serial, line_in(device / "uniq"));
        copy(hardware.port, port);
        hardware.vendor = uint16_t(hex_in(device / "id/vendor"));
        hardware.product = uint16_t(hex_in(device / "id/product"));
        here[kInputDir + file] = hardware;
    }
    return here;
}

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
        const InputCategory category{categories[i].value_or(input::Source{})};
        const ScreenView view{spec.view};
        input::HidDescription description;
        std::vector<ComponentValue> values;
        if (input_reports[i]) values.push_back({w.type<InputSource>(), nullptr});
        if (input_reports[i] && categories[i]) values.push_back({w.type<InputCategory>(), &category});
        if (spec.screen) {
            values.push_back({w.type<Screen>(), &*spec.screen});
            values.push_back({w.type<ScreenView>(), &view});
        }
        if (spec.hid) {
            const HidDescriptor& given = *spec.hid;
            description = input::describe(w, given.name, given.vendor, given.product, given.descriptor, given.version);
            values.push_back({w.type<input::HidDescription>(), &description});
        }
        if (spec.output || spec.screen || output_reports[i]) values.push_back({w.type<OutputPort>(), nullptr});
        if (std::any_of(values.begin(), values.end(), [](const ComponentValue& v) { return unbound(v.type); })) return rollback();
        registration.parts.push_back(w.create_raw(device, values));
    }
    return registration;
}

} // namespace dv::device
