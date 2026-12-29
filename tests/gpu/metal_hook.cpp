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

bool draw_and_go_on(const std::function<void()>& record) {
    metal()->hold(true);
    record();
    metal()->hold(false);
    return metal()->send(nullptr);
}

bool frames_are_timed() { return !env_on("MTL_DEBUG_LAYER"); }

void time_steps(bool) {}

std::vector<Step> step_times() { return {}; }

std::optional<Invocations> invocations() { return std::nullopt; }

// Scenes need the shaders the lavapipe run compiled, as the iPad needs the node's.
bool draws_scenes() {
    if (!metal()) return false;
    const char* dir = std::getenv(kImportDir);
    bool imported = dir && *dir;
    if (!imported && env_on(kRequireGpu)) FAIL("the Metal scenes need the lavapipe run's shaders and images in " << kImportDir);
    return imported;
}

dv::Hash128 shader(dv::World& w, const std::string& name) {
    std::optional<dv::Hash128> h = import_shader(w, name);
    REQUIRE_MESSAGE(h, "the lavapipe run handed on no shader " << name);
    return *h;
}

dv::Hash128 library_shader(dv::World& w, const std::string& name) { return shader(w, name); }

} // namespace gpu
