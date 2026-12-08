#include <doctest/doctest.h>

#include <memory>

#include "gpu/gpu_device.hpp"
#include "render/vulkan_device.hpp"

namespace gpu {

namespace {

dv::render::VulkanDevice* vulkan() {
    static std::unique_ptr<dv::render::VulkanDevice> d;
    static bool tried = false;
    if (tried) return d.get();
    tried = true;
    std::string error;
    bool validate = env_on("DV_VULKAN_VALIDATION"), required = env_on(kRequireGpu);
    d = dv::render::VulkanDevice::open({validate, ""}, &error);
    if (d) MESSAGE("Vulkan device: " << d->description() << (d->validating() ? ", validating" : ""));
    else if (required) FAIL("no Vulkan device: " << error);
    else MESSAGE("GPU tests skipped: " << error);
    if (d && validate && required && !d->validating()) FAIL("validation asked for, but the Khronos validation layer is not installed");
    return d.get();
}

} // namespace

dv::render::Device* device() { return vulkan(); }

std::string problems() {
    dv::render::VulkanDevice* d = vulkan();
    if (!d || !d->validation_errors()) return {};
    return std::to_string(d->validation_errors()) + " validation errors, the first: " + d->first_validation_error();
}

} // namespace gpu
