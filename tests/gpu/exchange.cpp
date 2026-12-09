#include <doctest/doctest.h>

#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>

#include "davinci/payloads.hpp"
#include "davinci/render/shader.hpp"
#include "gpu/gpu_device.hpp"

// What the lavapipe run hands the Metal run: each test shader as the node compiled it, and each scene's image.
namespace gpu {

namespace {

// Two half-float steps at 1.0, the working format's precision where it is coarsest in [0, 1].
constexpr float kBackendTolerance = 2.0f / 1024;

std::string file_in(const char* dir_env, const std::string& name) {
    const char* dir = std::getenv(dir_env);
    return dir && *dir ? (std::filesystem::path(dir) / name).string() : std::string();
}

void write_file(const std::string& path, const std::vector<std::span<const std::byte>>& parts) {
    std::filesystem::create_directories(std::filesystem::path(path).parent_path());
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    for (std::span<const std::byte> p : parts) f.write(reinterpret_cast<const char*>(p.data()), std::streamsize(p.size()));
    REQUIRE_MESSAGE(f.good(), "cannot write " << path);
}

bool read_file(const std::string& path, std::vector<std::byte>& out) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    f.seekg(0, std::ios::end);
    out.resize(size_t(f.tellg()));
    f.seekg(0);
    f.read(reinterpret_cast<char*>(out.data()), std::streamsize(out.size()));
    return f.good();
}

} // namespace

// Each blob as its 64-bit length, then its bytes.
void export_shader(const std::string& name, std::span<const std::byte> record, const std::vector<std::span<const std::byte>>& payloads) {
    std::string path = file_in(kExportDir, name + ".shader");
    if (path.empty()) return;
    std::vector<uint64_t> lengths{record.size()};
    for (std::span<const std::byte> p : payloads) lengths.push_back(p.size());
    std::vector<std::span<const std::byte>> parts;
    for (size_t i = 0; i < lengths.size(); ++i) {
        parts.push_back(std::as_bytes(std::span(&lengths[i], 1)));
        parts.push_back(i == 0 ? record : payloads[i - 1]);
    }
    write_file(path, parts);
}

std::optional<dv::Hash128> import_shader(dv::World& w, const std::string& name) {
    std::string path = file_in(kImportDir, name + ".shader");
    std::vector<std::byte> bytes;
    if (path.empty() || !read_file(path, bytes)) return std::nullopt;
    std::vector<std::span<const std::byte>> blobs;
    for (size_t at = 0; at + sizeof(uint64_t) <= bytes.size();) {
        uint64_t length;
        std::memcpy(&length, bytes.data() + at, sizeof(length));
        at += sizeof(length);
        REQUIRE_MESSAGE(at + length <= bytes.size(), "shader " << name << " from the lavapipe run is cut short");
        blobs.push_back(std::span(bytes).subspan(at, length));
        at += length;
    }
    REQUIRE_MESSAGE(!blobs.empty(), "shader " << name << " from the lavapipe run is empty");
    std::string error;
    std::optional<dv::render::Shader> record = dv::render::decode_shader(blobs[0], &error);
    REQUIRE_MESSAGE(record, error);
    for (size_t i = 1; i < blobs.size(); ++i) w.payloads().put(blobs[i].data(), blobs[i].size(), w.step_number());
    return dv::render::put(w, *record);
}

void exchange_image(const std::string& scene, const std::vector<float>& rgba, uint32_t width) {
    if (std::string out = file_in(kExportDir, scene + ".rgba32f"); !out.empty()) write_file(out, {std::as_bytes(std::span(rgba))});
    std::string in = file_in(kImportDir, scene + ".rgba32f");
    if (in.empty()) return;
    std::vector<std::byte> bytes;
    REQUIRE_MESSAGE(read_file(in, bytes), "lavapipe drew no image for scene " << scene);
    REQUIRE(bytes.size() == rgba.size() * sizeof(float));
    std::vector<float> lavapipe(rgba.size());
    std::memcpy(lavapipe.data(), bytes.data(), bytes.size());
    float worst = 0;
    size_t worst_at = 0;
    for (size_t i = 0; i < rgba.size(); ++i) {
        float diff = std::abs(rgba[i] - lavapipe[i]);
        if (!(diff <= worst)) {
            worst = std::isnan(diff) ? INFINITY : diff;
            worst_at = i;
        }
    }
    size_t pixel = worst_at / 4;
    INFO("scene " << scene << ": the largest difference from lavapipe is " << worst << " at pixel " << pixel % width << ","
                  << pixel / width << " (" << rgba[worst_at] << " against " << lavapipe[worst_at] << ")");
    CHECK(worst <= kBackendTolerance);
}

} // namespace gpu
