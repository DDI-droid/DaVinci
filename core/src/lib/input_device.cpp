#include "davinci/lib/input_device.hpp"

#include <algorithm>
#include <cstring>
#include <vector>

#include "davinci/hid.hpp"
#include "davinci/payloads.hpp"

namespace dv::input {

void register_device_types(World& w) {
    w.component<InputDevice>(Storage::Sparse);
    w.component<HidDescription>(Storage::Sparse);
}

Id create_device(World& w, Id parent, std::string_view name, uint16_t vendor, uint16_t product, std::span<const uint8_t> descriptor,
                 uint32_t version) {
    std::vector<hid::Field> fields;
    if (descriptor.empty() || !hid::read(descriptor, fields)) return {};
    HidDescription d;
    d.descriptor = w.payloads().put(descriptor.data(), descriptor.size(), w.step_number());
    d.version = version;
    d.vendor = vendor;
    d.product = product;
    std::memcpy(d.name, name.data(), std::min(name.size(), kDeviceNameBytes - 1));
    Id id = w.create(parent);
    if (!id) return {};
    if (w.set(id, d) && w.add<InputDevice>(id)) return id;
    w.destroy(id);
    return {};
}

} // namespace dv::input
