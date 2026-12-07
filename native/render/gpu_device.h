#pragma once
// Enumerates real GPU devices and picks one — never binds to "whatever EGL's default resolves to".

#include <cstdint>
#include <string>
#include <vector>

namespace davinci::render {

// One EGL-visible device, found before any display/context exists.
struct GpuDevice {
    void* handle = nullptr; // EGLDeviceEXT
    std::string drmRenderNode; // e.g. "/dev/dri/renderD128"
    uint32_t pciVendorId = 0;
    bool isNvidia = false;

    std::string describe() const;
};

constexpr uint32_t kPciVendorNvidia = 0x10de;

// Empty means EGL_EXT_device_enumeration isn't supported.
std::vector<GpuDevice> enumerateGpuDevices();

// Prefers NVIDIA, then any real GPU, then whatever's left. `reason` explains the pick.
GpuDevice pickBestGpuDevice(const std::vector<GpuDevice>& devices, std::string* reason);

} // namespace davinci::render
