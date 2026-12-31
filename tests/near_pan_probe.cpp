#include <doctest/doctest.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <thread>
#include <vector>

#include "davinci/lib/board.hpp"
#include "davinci/lib/ink.hpp"
#include "davinci/lib/media.hpp"
#include "davinci/lib/picking.hpp"
#include "davinci/lib/tree_sync.hpp"
#include "davinci/render/renderer.hpp"
#include "agent/red_png.hpp"
#include "draws_from.hpp"
#include "null_device.hpp"
#include "test_world.hpp"

using namespace dv;
using namespace dv::render;

TEST_CASE("near pan comparison probe") {
    auto world = test_world(0, size_t(4) << 30);
    board::Library library{*world};
    const Id board = library.open();
    NullDevice device;
    Renderer renderer(*world, device, library.order(), &library.picking());
    renderer.scene().atlas().at_most(8 << 20);
    Description scene = draws_from(*world, Scope::Instances, {from_world("items", Kind::Buffer, {Source::Instances}), from_world("atlas", Kind::Buffer, {Source::Atlas}),
        from_world("picture", Kind::Texture, {Source::Payload, Reflect<image::Image>::name, "encoded", kImageView})});
    scene.query = renderer.scene().kinds();
    renderer.set_scene(put(*world, scene));
    Description model = draws_from(*world, Scope::Element, {from_world("mesh", Kind::Buffer, {Source::Payload, Reflect<model::Model>::name, "mesh", kBytesView})});
    SceneShaders shaders;
    shaders.models = put(*world, model);
    world->set(world->create(), shaders);
    const Author own = world->author(), remote{kNodeDevice, sync::kSyncAgent};
    world->collect(own);
    world->set_author(remote);
    std::vector<ink::Sample> samples;
    for (int i = 0; i < 100000; ++i) {
        samples.clear();
        for (int j = 0; j < 16; ++j) samples.push_back({float(j * 2), float(std::sin(j * 0.4) * 4 + i * 0.0001), 0.5f, float(j * 8)});
        Placement at;
        at.pos = {double(i % 400) * 50, double(i / 400) * 30, 0};
        REQUIRE(ink::create(*world, samples, {}, {}, at, board));
    }
    for (int i = 0; i < 200; ++i) {
        std::vector<unsigned char> png(std::begin(kRedPng), std::end(kRedPng));
        for (int b = 0; b < 4; ++b) png.push_back(static_cast<unsigned char>(i >> (8 * b)));
        Placement at;
        at.pos = {double(i) * 100, 100, 0};
        REQUIRE(image::create(*world, png.data(), png.size(), at, board));
    }
    for (int i = 0; i < 50; ++i) {
        std::vector<std::byte> bytes(1024, std::byte(i + 1));
        model::Model m;
        m.mesh = world->payloads().put(bytes.data(), bytes.size(), world->step_number());
        m.bmin = {-10, -10, 0};
        m.bmax = {10, 10, 1};
        Placement at;
        at.pos = {double(i) * 400, 100, 0};
        REQUIRE(world->create(board, at, m));
    }
    world->collect(remote);
    world->set_author(own);
    DeviceHandle target = device.create_texture({64, 64, kWorkingFormat, kUseAttachment});
    ViewParams view{{1000, 200, 0}, 1, {400, 300}, 1};
    int frame = 0;
    const auto draw = [&] {
        world->step();
        RenderOptions options;
        options.shown_at = double(++frame) / 120;
        const auto begin = std::chrono::steady_clock::now();
        const RenderResult result = renderer.render(view, target, 64, 64, options);
        const auto elapsed = std::chrono::steady_clock::now() - begin;
        REQUIRE(result.failed.empty());
        return std::chrono::duration<double, std::milli>(elapsed).count();
    };
    for (int i = 0; i < 2000 && !renderer.scene().atlas().ordinary_full(); ++i) {
        draw();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE(renderer.scene().atlas().ordinary_full());
    for (int i = 0; i < 120; ++i) draw();
    std::vector<double> ms;
    for (int i = 0; i < 900; ++i) {
        view.camera.x += 400.0 * 2 / 120;
        ms.push_back(draw());
    }
    std::sort(ms.begin(), ms.end());
    std::printf("NEAR_PAN strokes=100000 photos=200 models=50 frames=%zu median_ms=%.6f p99_ms=%.6f longest_ms=%.6f\n", ms.size(), ms[ms.size() / 2], ms[ms.size() * 99 / 100], ms.back());
    device.destroy(target);
}
