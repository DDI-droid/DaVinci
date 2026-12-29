#pragma once
#include <cstdlib>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "davinci/render/device.hpp"

// The backend a GPU test executable runs on: Vulkan on lavapipe, or Metal on the macOS runner.
namespace gpu {

// With this set (CI), a missing device fails the run; elsewhere the GPU tests are skipped.
constexpr const char* kRequireGpu = "DV_REQUIRE_GPU";
// The lavapipe run writes the shaders it compiled and the images it drew here; the Metal run reads them from here.
constexpr const char* kExportDir = "DV_GPU_EXPORT";
constexpr const char* kImportDir = "DV_GPU_IMPORT";

inline bool env_on(const char* name) {
    const char* v = std::getenv(name);
    return v && *v && std::string(v) != "0";
}

// The device for the whole run, or null when the tests are skipped.
dv::render::Device* device();
// What the backend reported wrong since the device opened, such as validation errors; empty when nothing.
std::string problems();

// Has the GPU draw what this records and doesn't wait for it, as the app and the main node draw; false when it couldn't.
bool draw_and_go_on(const std::function<void()>& record);
// Whether the time a frame takes tells anything: Metal's checking layer waits when a pipeline is first used.
bool frames_are_timed();

// GPU time per step of a submit, where the backend measures it (Vulkan); Metal reports no steps.
struct Step {
    std::string name;
    double ms = 0;
};
void time_steps(bool on);
std::vector<Step> step_times();
// Vertex and fragment shader invocations over the last timed submit, where the backend counts them.
struct Invocations {
    uint64_t vertex = 0, fragment = 0;
};
std::optional<Invocations> invocations();

// Whether this run draws scenes: it has a device and the test shaders.
bool draws_scenes();
// Test shader `name` put into w: Vulkan compiles it here; Metal takes lavapipe's, as the iPad takes the node's.
dv::Hash128 shader(dv::World& w, const std::string& name);
// The library's shader `name` from shaders, the same way: the node compiles it, the Metal run takes lavapipe's.
dv::Hash128 library_shader(dv::World& w, const std::string& name);

// Backend-independent, in exchange.cpp: a shader as the lavapipe run hands it on, its record then each payload it names.
void export_shader(const std::string& name, std::span<const std::byte> record, const std::vector<std::span<const std::byte>>& payloads);
std::optional<dv::Hash128> import_shader(dv::World& w, const std::string& name);
// A scene's image, RGBA floats in rows of `width`: the lavapipe run keeps it, and the Metal run must match it.
void exchange_image(const std::string& scene, const std::vector<float>& rgba, uint32_t width);

} // namespace gpu
