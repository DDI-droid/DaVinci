#include <doctest/doctest.h>

#include <time.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "davinci/lib/board.hpp"
#include "davinci/lib/media.hpp"
#include "davinci/render/model_look.hpp"
#include "davinci/render/renderer.hpp"
#include "gltf.hpp"
#include "gpu/gpu_device.hpp"
#include "gpu/render_whole.hpp"
#include "test_world.hpp"

using namespace dv;
using namespace dv::render;

#ifdef __APPLE__
extern double dv_gpu_seconds;
#endif

namespace {
double now_ms() { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
double thread_ms() {
    timespec t{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    return double(t.tv_sec) * 1e3 + double(t.tv_nsec) / 1e6;
}
double gpu_ms() {
#ifdef __APPLE__
    return std::exchange(dv_gpu_seconds, 0) * 1e3;
#else
    double all = 0;
    for (const gpu::Step& s : gpu::step_times()) all += s.ms;
    return all;
#endif
}
double middle(std::vector<double> v) {
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

struct Bench {
    std::unique_ptr<World> w = test_world(0, size_t(1) << 34);
    board::Library lib{*w};
    Device& d;
    uint32_t width, height;
    DeviceHandle target = d.create_texture({width, height, kWorkingFormat, kUseAttachment | kUseSampled});
    std::unique_ptr<Renderer> r;
    Bench(Device& device, uint32_t wide, uint32_t high) : d(device), width(wide), height(high) {
        lib.open();
        SceneShaders shaders;
        shaders.models = put(*w, model_description(gpu::library_shader(*w, "model")));
        w->set(w->create(), shaders);
        r = std::make_unique<Renderer>(*w, d, lib.order());
    }
    ~Bench() {
        r.reset();
        d.destroy(target);
    }
    ViewParams view() const { return {{0, 0, 0}, 1, {float(width) / 2, float(height) / 2}, 2}; }
    std::vector<std::byte> pixels() {
        std::vector<std::byte> out;
        REQUIRE(d.read_texture(target, out));
        return out;
    }
};
} // namespace

TEST_CASE("pass bench: a frame of 2, 10 and 50 small models beside each other, and of 50 that overlap") {
    const char* frames = std::getenv("DV_PASS_FRAMES");
    if (!frames || !gpu::draws_scenes()) return;
    const uint32_t shrink = std::getenv("DV_PASS_SMALL") ? 2 : 1;
    struct Many { int models; bool overlap; };
    for (const Many& many : {Many{2, false}, Many{10, false}, Many{50, false}, Many{50, true}}) {
        Bench b(*gpu::device(), 2752 / shrink, 2064 / shrink);
        const std::vector<std::byte> file = gltf::hills(2000, 90 / float(shrink));
        const double wide = many.overlap ? 60 : 130, high = many.overlap ? 60 : 100;
        for (int i = 0; i < many.models; ++i) {
            Placement p;
            p.pos = {(i % 10 - 4.5) * wide / shrink, (i / 10 - 2.0) * high / shrink, 0};
            model::create(*b.w, file.data(), file.size(), p, b.lib.root());
        }
        load_all(*b.w);
        CHECK(render_whole(*b.w, *b.r, b.view(), b.target, b.width, b.height).drawn == uint32_t(many.models));
        gpu::time_steps(true);
        for (int i = 0; i < 10; ++i) b.r->render(b.view(), b.target, b.width, b.height);
        gpu_ms();
        std::vector<double> wall, cpu, gpu;
        for (int i = 0; i < std::atoi(frames); ++i) {
            const double at = now_ms(), ran = thread_ms();
            b.r->render(b.view(), b.target, b.width, b.height);
            wall.push_back(now_ms() - at);
            cpu.push_back(thread_ms() - ran);
            gpu.push_back(gpu_ms());
        }
        gpu::time_steps(false);
        std::printf("PASSBENCH %d%s %.4f %.4f %.4f\n", many.models, many.overlap ? "-overlapping" : "-beside", middle(wall), middle(cpu), middle(gpu));
        std::fflush(stdout);
    }
}

TEST_CASE("pass files: real ones beside and over each other") {
    const char* from = std::getenv("DV_MODEL_FILES");
    const char* to = std::getenv("DV_PASS_PICTURE");
    if (!from || !to || !gpu::draws_scenes()) return;
    std::vector<std::vector<char>> files;
    std::vector<std::filesystem::path> names;
    for (const auto& entry : std::filesystem::directory_iterator(from)) names.push_back(entry.path());
    std::sort(names.begin(), names.end());
    for (const auto& name : names) {
        std::ifstream in(name, std::ios::binary);
        files.emplace_back(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    REQUIRE(!files.empty());
    for (const bool beside : {true, false}) {
        constexpr uint32_t kSide = 1024;
        Bench b(*gpu::device(), kSide, kSide);
        const ViewParams view{{0, 0, 0}, 1, {kSide, kSide}, 1};
        std::vector<Id> ids;
        for (int i = 0; i < 49; ++i) {
            const std::vector<char>& file = files[size_t(i) % files.size()];
            const Id id = model::create(*b.w, file.data(), file.size(), {}, b.lib.root());
            load_all(*b.w);
            const model::Model m = *b.w->get<model::Model>(id);
            REQUIRE(m.mesh);
            const Vec3 size{m.bmax.x - m.bmin.x, m.bmax.y - m.bmin.y, m.bmax.z - m.bmin.z}, middle{(m.bmax.x + m.bmin.x) / 2, (m.bmax.y + m.bmin.y) / 2, 0};
            const float scale = (beside ? 100 : 250) / std::max({size.x, size.y, size.z}), turn = float(i) * 0.05f;
            const double step = beside ? 145 : 100;
            Placement p;
            p.pos = {(i % 7 - 3) * step - middle.x * scale, (i / 7 - 3) * step - middle.y * scale, 0};
            p.scale = {scale, scale, scale};
            p.rot = {0, std::sin(turn / 4), 0, std::cos(turn / 4)};
            b.w->set(id, p);
            b.w->step();
            ids.push_back(id);
        }
        CHECK(render_whole(*b.w, *b.r, view, b.target, kSide, kSide).drawn == ids.size());
        const std::vector<std::byte> picture = b.pixels();
        std::ofstream(std::string(to) + (beside ? "-beside.bin" : "-over.bin"), std::ios::binary).write(reinterpret_cast<const char*>(picture.data()), std::streamsize(picture.size()));
    }
}
