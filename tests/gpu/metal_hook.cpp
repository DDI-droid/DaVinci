#include <doctest/doctest.h>

#include <memory>

#include "apple/metal_device.hpp"
#include "gpu/gpu_device.hpp"

namespace gpu {

namespace {

dv::render::MetalDevice* metal() {
    static std::unique_ptr<dv::render::MetalDevice> d;
    static bool tried = false;
    if (tried) return d.get();
    tried = true;
    std::string error;
    d = dv::render::MetalDevice::open(&error);
    if (d) MESSAGE("Metal device: " << d->description());
    else if (env_on(kRequireGpu)) FAIL("no Metal device: " << error);
    else MESSAGE("GPU tests skipped: " << error);
    return d.get();
}

} // namespace

dv::render::Device* device() { return metal(); }

std::string problems() {
    dv::render::MetalDevice* d = metal();
    if (!d || !d->errors()) return {};
    return std::to_string(d->errors()) + " command buffers failed, the first: " + d->first_error();
}

} // namespace gpu
