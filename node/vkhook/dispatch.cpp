#include "dispatch.hpp"

namespace dv::vkhook {

void InstanceTable::load(VkInstance i, PFN_vkGetInstanceProcAddr gipa) {
    instance = i;
    GetInstanceProcAddr = gipa;
#define DV_LOAD(name) name = reinterpret_cast<PFN_vk##name>(gipa(i, "vk" #name));
    DV_INSTANCE_FUNCTIONS(DV_LOAD)
#undef DV_LOAD
}

void DeviceTable::load(VkDevice d, PFN_vkGetDeviceProcAddr gdpa) {
    device = d;
    GetDeviceProcAddr = gdpa;
#define DV_LOAD(name) name = reinterpret_cast<PFN_vk##name>(gdpa(d, "vk" #name));
    DV_DEVICE_FUNCTIONS(DV_LOAD)
#undef DV_LOAD
}

bool DeviceTable::complete() const {
    bool all = SetDeviceLoaderData != nullptr;
#define DV_PRESENT(name) all = all && name != nullptr;
    DV_DEVICE_FUNCTIONS(DV_PRESENT)
#undef DV_PRESENT
    return all;
}

} // namespace dv::vkhook
