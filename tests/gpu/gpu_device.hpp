#pragma once
#include <cstdlib>
#include <string>

#include "davinci/render/device.hpp"

// The backend a GPU test executable runs on: Vulkan on lavapipe, or Metal on the macOS runner.
namespace gpu {

// With this set (CI), a missing device fails the run; elsewhere the GPU tests are skipped.
constexpr const char* kRequireGpu = "DV_REQUIRE_GPU";

inline bool env_on(const char* name) {
    const char* v = std::getenv(name);
    return v && *v && std::string(v) != "0";
}

// The device for the whole run, or null when the tests are skipped.
dv::render::Device* device();
// What the backend reported wrong since the device opened, such as validation errors; empty when nothing.
std::string problems();

} // namespace gpu
