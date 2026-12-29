#include <doctest/doctest.h>

#include <fstream>
#include <map>
#include <memory>
#include <sstream>

#include "gpu/gpu_device.hpp"
#include "render/slang_compiler.hpp"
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
    if (d) MESSAGE("Vulkan device: " << d->description() << std::string(d->validating() ? ", validating" : ", not validating"));
    else if (required) FAIL("no Vulkan device: " << error);
    else MESSAGE("GPU tests skipped: " << error);
    if (d && validate && required && !d->validating()) FAIL("validation asked for, but the Khronos validation layer is not installed");
    return d.get();
}

// Compiled once for the run, as the node compiles it, which finds hb-gpu's shaders in the vendored HarfBuzz.
const dv::render::Compiled& compiled(const std::string& dir, const std::string& name) {
    static dv::render::SlangCompiler compiler({DV_SHADERS_DIR, DV_HARFBUZZ_DIR});
    static std::map<std::string, dv::render::Compiled> done;
    auto it = done.find(name);
    if (it != done.end()) return it->second;
    std::ifstream f(dir + "/" + name + ".slang");
    std::stringstream src;
    src << f.rdbuf();
    std::string error;
    std::optional<dv::render::Compiled> c = compiler.compile(name, src.str(), &error);
    REQUIRE_MESSAGE(c, error);
    return done.emplace(name, std::move(*c)).first->second;
}

// Stored into w, and handed to the Metal run when this run exports.
dv::Hash128 stored(dv::World& w, const std::string& dir, const std::string& name) {
    dv::render::Compiled c = compiled(dir, name);
    dv::Hash128 h = dv::render::store(w, c);
    std::vector<std::byte> record = dv::render::encode(c.shader);
    std::vector<std::span<const std::byte>> payloads{c.spirv};
    for (const std::string& msl : c.msl) payloads.push_back(std::as_bytes(std::span(msl)));
    export_shader(name, record, payloads);
    return h;
}

} // namespace

dv::render::Device* device() { return vulkan(); }

bool draw_and_go_on(const std::function<void()>& record) {
    vulkan()->hold(true);
    record();
    vulkan()->hold(false);
    return vulkan()->send({}, nullptr) != 0;
}

bool frames_are_timed() { return true; }

std::string problems() {
    dv::render::VulkanDevice* d = vulkan();
    if (!d || !d->validation_errors()) return {};
    return std::to_string(d->validation_errors()) + " validation errors, the first: " + d->first_validation_error();
}

void time_steps(bool on) {
    if (dv::render::VulkanDevice* d = vulkan()) d->set_timing(on);
}

std::vector<Step> step_times() {
    std::vector<Step> out;
    if (dv::render::VulkanDevice* d = vulkan())
        for (const dv::render::StepTime& s : d->step_times()) out.push_back({s.step, s.ms});
    return out;
}

std::optional<Invocations> invocations() {
    dv::render::VulkanDevice* d = vulkan();
    std::optional<dv::render::Invocations> n = d ? d->invocations() : std::nullopt;
    if (!n) return std::nullopt;
    return Invocations{n->vertex, n->fragment};
}

bool draws_scenes() { return vulkan() != nullptr; }

dv::Hash128 shader(dv::World& w, const std::string& name) { return stored(w, std::string(DV_SHADERS_DIR) + "/test", name); }

dv::Hash128 library_shader(dv::World& w, const std::string& name) { return stored(w, DV_SHADERS_DIR, name); }

} // namespace gpu
