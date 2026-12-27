#include "devices/devices.hpp"

namespace dv::device {

namespace {

constexpr const char* kSystem = "dv.devices";

} // namespace

Devices::Devices(World& w, input::Picking&) : w_(w) {
    library_system(w, kSystem, [this](World&) { step(); });
}

Devices::~Devices() { w_.remove_system(kSystem); }

void Devices::step() {}

} // namespace dv::device
