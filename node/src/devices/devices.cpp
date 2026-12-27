#include "devices/devices.hpp"

#include <optional>
#include <utility>

#include "davinci/framework.hpp"
#include "davinci/lib/input_device.hpp"
#include "davinci/lib/machines.hpp"

namespace dv::device {

namespace {

constexpr const char* kSystem = "dv.devices";

} // namespace

Devices::Devices(World& w, input::Picking& picking) : w_(w), router_(w, picking, kMainMachine) {
    library_system(w, kSystem, [this](World&) { step(); });
}

Devices::~Devices() { w_.remove_system(kSystem); }

void Devices::step() {
    if (std::map<Id, Hardware> now = parts(); now != parts_) {
        for (const auto& [part, hardware] : parts_)
            if (!now.count(part)) w_.remove<HardwareState>(part);
        parts_ = std::move(now);
        reader_.read(parts_);
    }
    News news = reader_.news();
    for (const auto& [part, opened] : news.opened)
        if (parts_.count(part)) describe(part, opened);
    for (const auto& [part, state] : news.states)
        if (parts_.count(part)) w_.set(part, state);
    for (input::Input& in : news.inputs) {
        in.step = w_.step_number();
        router_.feed(in);
    }
    // For an entity of another machine's tree, raised on the copy here, whose wire takes it there.
    input::Stream& elsewhere = router_.outgoing();
    for (const input::Input& in : elsewhere.after(0)) input::deliver(w_, in);
    elsewhere.ack(elsewhere.last());
}

// The parts of this machine's own tree that are devices plugged into it.
std::map<Id, Hardware> Devices::parts() {
    std::map<Id, Hardware> parts;
    w_.query<const Hardware>().each([&](Id part, const Hardware& hardware) {
        if (machines::in_own_tree(w_, part)) parts[part] = hardware;
    });
    return parts;
}

void Devices::describe(Id part, const Opened& opened) {
    const Hardware& hardware = parts_.at(part);
    w_.add<input::InputDevice>(part);
    w_.add<InputSource>(part);
    w_.set(part, input::describe(w_, hardware.name, hardware.vendor, hardware.product, opened.descriptor, opened.version));
    if (const std::optional<input::Source> category = input::category_from_hid(opened.descriptor)) w_.set(part, InputCategory{*category});
}

} // namespace dv::device
