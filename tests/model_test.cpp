#include <doctest/doctest.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "davinci/lib/board.hpp"
#include "davinci/lib/media.hpp"
#include "davinci/render/colour.hpp"
#include "davinci/render/model_look.hpp"
#include "davinci/save.hpp"
#include "gltf.hpp"
#include "scratch_dir.hpp"
#include "slow_files.hpp"
#include "stb_image_write.h"
#include "test_world.hpp"

// A model's file is read once, by the machine that makes the model, into the payloads it is drawn from.

using namespace dv;
using model::Model;

namespace {

constexpr double kLongStep = 100;

struct Board {
    std::unique_ptr<World> w;
    std::vector<std::string> said;
    board::Library lib;
    Id root;

    explicit Board(std::unique_ptr<World> world = test_world(0, size_t(1) << 32)) : w(std::move(world)), lib(*w) {
        w->on_error = [this](const std::string& what) { said.push_back(what); };
        root = lib.open();
    }
    Id show(const std::vector<std::byte>& file) { return model::create(*w, file.data(), file.size(), {}, root); }
};

std::vector<std::byte> plate() { return gltf::glb({gltf::rectangle({-10, -20}, {30, 40}, 5, gltf::colour("1,0,0,1"))}); }

std::vector<unsigned char> png(int width, int height, const std::vector<uint8_t>& rgba) {
    std::vector<unsigned char> out;
    const auto take = [](void* to, void* data, int n) {
        const auto* from = static_cast<const unsigned char*>(data);
        static_cast<std::vector<unsigned char>*>(to)->insert(static_cast<std::vector<unsigned char>*>(to)->end(), from, from + n);
    };
    stbi_write_png_to_func(take, &out, width, height, 4, rgba.data(), width * 4);
    return out;
}

std::vector<unsigned char> plain(int width, int height, uint8_t grey) {
    std::vector<uint8_t> rgba(size_t(width) * size_t(height) * 4, grey);
    for (size_t i = 3; i < rgba.size(); i += 4) rgba[i] = 255;
    return png(width, height, rgba);
}

} // namespace

TEST_CASE("model: the machine that makes one reads its file into a mesh and pictures, upright and with its front to the viewer") {
    Board b;
    const Id id = b.show(plate());
    REQUIRE(id);
    load_all(*b.w);
    const Model m = *b.w->get<Model>(id);
    CHECK(m.triangles == 2);
    CHECK(b.w->payloads().has(m.mesh));
    CHECK(b.w->payloads().has(m.pictures));
    const Bounds* box = b.w->get<Bounds>(id);
    REQUIRE(box);
    // glTF has y up and the front towards +z; a board has y down and z into the screen.
    CHECK(box->min.x == -10);
    CHECK(box->max.x == 30);
    CHECK(box->min.y == -40);
    CHECK(box->max.y == 20);
    CHECK(box->max.z == -5);
}

TEST_CASE("model: a machine that didn't make one never asks for its file, and has its box once the maker has read it") {
    Board maker, other(test_world(7, size_t(1) << 32));
    const Id made = maker.show(plate());
    load_all(*maker.w);
    const Model whole = *maker.w->get<Model>(made);
    std::vector<Hash128> asked;
    other.w->payloads().ask_peers = [&](Hash128 h) { asked.push_back(h); };
    other.w->create_with_id(made, other.root);
    Model unread;
    unread.file = whole.file;
    other.w->set(made, Placement{});
    other.w->set(made, unread);
    load_all(*other.w);
    CHECK_FALSE(other.w->get<Bounds>(made));
    other.w->set(made, whole);
    load_all(*other.w);
    REQUIRE(whole.mesh);
    REQUIRE(other.w->get<Bounds>(made));
    CHECK(other.w->get<Bounds>(made)->max.x == 30);
    CHECK(std::find(asked.begin(), asked.end(), whole.file) == asked.end());
}

TEST_CASE("model: a board that opens again has its mesh in its files, and doesn't read the model's file again") {
    ScratchDir dir;
    Id id;
    Model before;
    std::vector<std::byte> mesh;
    {
        Board b;
        save::Saver saver(*b.w, dir.path, 1);
        id = b.show(plate());
        load_all(*b.w);
        before = *b.w->get<Model>(id);
        REQUIRE(before.mesh);
        const PayloadBytes& bytes = *b.w->payloads().get(before.mesh);
        mesh.assign(bytes.begin(), bytes.end());
        saver.flush();
    }
    save::Loaded loaded = save::load(dir.path, size_t(1) << 32);
    REQUIRE(loaded.world);
    SlowFiles files(save::payload_reader(dir.path), std::chrono::milliseconds(0));
    loaded.world->payloads().backing = files.reader();
    Board b(std::move(loaded.world));
    load_all(*b.w);
    CHECK(b.w->get<Model>(id)->mesh == before.mesh);
    REQUIRE(b.w->get<Bounds>(id));
    CHECK(b.w->get<Bounds>(id)->max.x == 30);
    b.w->payloads().fetch(before.mesh, b.w->step_number());
    b.w->payloads().fetch(before.pictures, b.w->step_number());
    load_all(*b.w);
    REQUIRE(b.w->payloads().get(before.mesh));
    CHECK(*b.w->payloads().get(before.mesh) == mesh);
    CHECK(b.w->payloads().has(before.pictures));
    const std::vector<Hash128> read = files.read();
    CHECK(std::find(read.begin(), read.end(), before.file) == read.end());
}

TEST_CASE("model: a file that can't be drawn says why on its entity and once in the log, and the board goes on") {
    Board b;
    const auto why = [&](Id id) {
        const RenderFailure* f = b.w->get<RenderFailure>(id);
        return f && !f->description ? std::string(f->why) : std::string();
    };
    const std::string broken = "{\"asset\":";
    const Id unread = model::create(*b.w, broken.data(), broken.size(), {}, b.root);
    const Id squeezed = b.show(gltf::glb({gltf::rectangle({0, 0}, {1, 1}, 0)}, {}, R"(,"extensionsRequired":["KHR_draco_mesh_compression"])"));
    const Id empty = b.show(gltf::glb({}));
    const Id good = b.show(plate());
    load_all(*b.w);
    CHECK(why(unread).find("can't be read") != std::string::npos);
    CHECK(why(squeezed).find("KHR_draco_mesh_compression") != std::string::npos);
    CHECK(why(empty).find("no triangles") != std::string::npos);
    CHECK(b.said.size() == 3);
    CHECK(why(good) == "");
    CHECK(b.w->get<Model>(good)->mesh);
}

TEST_CASE("model: turning, moving and resizing one changes nothing but its Placement") {
    Board b;
    const Id id = b.show(plate());
    load_all(*b.w);
    const Model before = *b.w->get<Model>(id);
    REQUIRE(before.mesh);
    const uint64_t payloads = b.w->payloads().arrivals();
    for (int i = 1; i <= 10; ++i) {
        Placement p = *b.w->get<Placement>(id);
        const float half = float(i) * 0.1f;
        p.rot = {0, std::sin(half), 0, std::cos(half)};
        p.scale = {1 + half, 1 + half, 1 + half};
        b.w->set(id, p);
        b.w->step();
    }
    load_all(*b.w);
    CHECK(b.w->payloads().arrivals() == payloads);
    CHECK(std::memcmp(b.w->get<Model>(id), &before, sizeof(before)) == 0);
}

TEST_CASE("model: its pictures lie on one texture with their halves, colours as colours and numbers as numbers") {
    using namespace render;
    const std::vector<unsigned char> colours = plain(64, 32, 188), numbers = plain(16, 16, 128), words(20, 'x');
    const auto of = [](const std::vector<unsigned char>& v) { return std::as_bytes(std::span(v)); };
    std::vector<ModelPicture> pictures{{of(colours), true}, {of(numbers), false}, {of(words), true}};
    const std::vector<std::byte> payload = pack_model_pictures(pictures);
    CHECK(pictures[0].width == 64);
    CHECK(pictures[0].height == 32);
    CHECK(pictures[1].width == 16);
    CHECK(pictures[2].width == 0);
    GpuData out;
    std::string error;
    REQUIRE(model_pictures_view(payload, out, error));
    REQUIRE(out.format == Format::RGBA8Srgb);
    REQUIRE(out.bytes.size() == size_t(out.width) * out.height * 4);
    const auto at = [&](uint32_t x, uint32_t y) { return int(out.bytes[(size_t(y) * out.width + x) * 4]); };
    const ModelPicture &c = pictures[0], &n = pictures[1];
    CHECK(at(c.x + 63, c.y + 31) == 188);
    // Its half beside it, and its quarter under that.
    CHECK(at(c.x + 64, c.y) == 188);
    CHECK(at(c.x + 64, c.y + 16) == 188);
    // A GPU reads the texture as sRGB, and gets 128 of 255 back as near as 8 bits can say it.
    CHECK(srgb_to_linear(float(at(n.x, n.y)) / 255) == doctest::Approx(128 / 255.0).epsilon(0.01));
    CHECK_FALSE(model_pictures_view(std::span(payload).first(payload.size() / 2), out, error));
    CHECK(error.find("can't be read") != std::string::npos);
}

TEST_CASE("model: a picture's half has the light of its pixels, and no colour of see-through ones") {
    using namespace render;
    const std::vector<unsigned char> squares = png(2, 2, {255, 255, 255, 255, 0, 0, 0, 255, 0, 0, 0, 255, 255, 255, 255, 255});
    const std::vector<unsigned char> edge = png(2, 2, {0, 0, 255, 255, 0, 0, 255, 255, 255, 0, 0, 0, 255, 0, 0, 0});
    std::vector<ModelPicture> pictures{{std::as_bytes(std::span(squares)), true}, {std::as_bytes(std::span(edge)), true}};
    GpuData out;
    std::string error;
    REQUIRE(model_pictures_view(pack_model_pictures(pictures), out, error));
    const auto half = [&](const ModelPicture& p, size_t channel) { return int(out.bytes[(size_t(p.y) * out.width + p.x + p.width) * 4 + channel]); };
    // Half the light is 188 of 255 in sRGB.
    CHECK(half(pictures[0], 0) == 188);
    CHECK(half(pictures[0], 3) == 255);
    CHECK(half(pictures[1], 0) == 0);
    CHECK(half(pictures[1], 2) == 255);
    CHECK(half(pictures[1], 3) == 128);
}

TEST_CASE("model: pictures too large together are halved until they fit") {
    using namespace render;
    const std::vector<unsigned char> wide = plain(8000, 2, 10), small = plain(4, 4, 200);
    std::vector<ModelPicture> pictures{{std::as_bytes(std::span(wide)), true}, {std::as_bytes(std::span(small)), true}};
    const std::vector<std::byte> payload = pack_model_pictures(pictures);
    CHECK(pictures[0].width == 4000);
    CHECK(pictures[1].width == 2);
    GpuData out;
    std::string error;
    REQUIRE(model_pictures_view(payload, out, error));
    CHECK(out.width >= 6000);
}

TEST_CASE("model: no step waits while a million triangles are read") {
    Board b;
    const std::vector<std::byte> file = gltf::hills(1'000'000, 400);
    const Id id = b.show(file);
    Longest steps;
    const auto began = std::chrono::steady_clock::now();
    while (!b.w->get<Model>(id)->mesh && std::chrono::steady_clock::now() - began < std::chrono::minutes(2)) {
        steps.of([&] { b.w->step(); });
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    const double took = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began).count();
    MESSAGE("a file of " << file.size() << " bytes was made after " << took << " ms, the longest step took " << steps.ms << " ms");
    REQUIRE(b.w->get<Model>(id)->mesh);
    CHECK(b.w->get<Model>(id)->triangles >= 1'000'000);
    CHECK(steps.ms < kLongStep);
}
