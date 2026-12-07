#include "gpu_device.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>

#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <stdexcept>

namespace davinci::render {

namespace {

// Extension functions, resolved at runtime since they may not exist.
PFNEGLQUERYDEVICESEXTPROC pEglQueryDevicesEXT = nullptr;
PFNEGLQUERYDEVICESTRINGEXTPROC pEglQueryDeviceStringEXT = nullptr;

bool loadDeviceQueryFunctions() {
    if (pEglQueryDevicesEXT && pEglQueryDeviceStringEXT) return true;
    pEglQueryDevicesEXT = reinterpret_cast<PFNEGLQUERYDEVICESEXTPROC>(
        eglGetProcAddress("eglQueryDevicesEXT"));
    pEglQueryDeviceStringEXT = reinterpret_cast<PFNEGLQUERYDEVICESTRINGEXTPROC>(
        eglGetProcAddress("eglQueryDeviceStringEXT"));
    return pEglQueryDevicesEXT && pEglQueryDeviceStringEXT;
}

// PCI vendor ID via sysfs, same mechanism lspci uses. 0 if unknown.
uint32_t readPciVendorId(const std::string& drmRenderNode) {
    auto slash = drmRenderNode.find_last_of('/');
    std::string nodeName = slash == std::string::npos ? drmRenderNode : drmRenderNode.substr(slash + 1);
    if (nodeName.empty()) return 0;
    std::ifstream f("/sys/class/drm/" + nodeName + "/device/vendor");
    if (!f) return 0;
    std::string hex;
    f >> hex; // e.g. "0x10de"
    try {
        return static_cast<uint32_t>(std::stoul(hex, nullptr, 16));
    } catch (...) {
        return 0;
    }
}

} // namespace

std::string GpuDevice::describe() const {
    std::ostringstream s;
    s << (drmRenderNode.empty() ? "(no DRM node)" : drmRenderNode);
    if (pciVendorId) {
        char buf[16];
        std::snprintf(buf, sizeof(buf), "0x%04x", pciVendorId);
        s << " vendor=" << buf << (isNvidia ? " (NVIDIA)" : "");
    } else {
        s << " vendor=unknown";
    }
    return s.str();
}

std::vector<GpuDevice> enumerateGpuDevices() {
    if (!loadDeviceQueryFunctions()) return {}; // extension unsupported; caller decides

    EGLint numDevices = 0;
    if (!pEglQueryDevicesEXT(0, nullptr, &numDevices) || numDevices <= 0) {
        return {};
    }
    std::vector<EGLDeviceEXT> raw(static_cast<size_t>(numDevices));
    if (!pEglQueryDevicesEXT(numDevices, raw.data(), &numDevices)) {
        return {};
    }

    std::vector<GpuDevice> result;
    result.reserve(static_cast<size_t>(numDevices));
    for (int i = 0; i < numDevices; ++i) {
        GpuDevice d;
        d.handle = raw[static_cast<size_t>(i)];

        const char* deviceExts = pEglQueryDeviceStringEXT(raw[static_cast<size_t>(i)], EGL_EXTENSIONS);
        if (deviceExts && std::strstr(deviceExts, "EGL_EXT_device_drm")) {
            const char* drmFile = pEglQueryDeviceStringEXT(raw[static_cast<size_t>(i)], EGL_DRM_DEVICE_FILE_EXT);
            if (drmFile) d.drmRenderNode = drmFile;
        }
        if (!d.drmRenderNode.empty()) {
            d.pciVendorId = readPciVendorId(d.drmRenderNode);
            d.isNvidia = d.pciVendorId == kPciVendorNvidia;
        }
        result.push_back(d);
    }
    return result;
}

GpuDevice pickBestGpuDevice(const std::vector<GpuDevice>& devices, std::string* reason) {
    if (devices.empty()) {
        throw std::runtime_error("pickBestGpuDevice: no EGL devices enumerated");
    }

    for (const auto& d : devices) {
        if (d.isNvidia) {
            if (reason) *reason = "picked NVIDIA device: " + d.describe();
            return d;
        }
    }
    for (const auto& d : devices) {
        if (!d.drmRenderNode.empty()) {
            if (reason) {
                *reason = "no NVIDIA device found; picked first device with a real DRM "
                          "render node (unknown vendor): " + d.describe();
            }
            return d;
        }
    }
    if (reason) {
        *reason = "no device with a DRM render node found; falling back to first "
                  "enumerated device (likely software): " + devices.front().describe();
    }
    return devices.front();
}

} // namespace davinci::render
