#include <doctest/doctest.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <memory>
#include <span>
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
    Id show(const std::string& file) { return model::create(*w, file.data(), file.size(), {}, root); }
    void show_instead(Id id, const std::vector<std::byte>& file) {
        Model m = *w->get<Model>(id);
        m.file = w->payloads().put(file.data(), file.size(), w->step_number());
        w->set(id, m);
    }
    std::string why(Id id) {
        const RenderFailure* f = w->get<RenderFailure>(id);
        return f && !f->description ? f->why : "";
    }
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

const std::string kBroken = "{\"asset\":";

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
    const Id unread = b.show(kBroken);
    const Id squeezed = b.show(gltf::glb({gltf::rectangle({0, 0}, {1, 1}, 0)}, {}, R"(,"extensionsRequired":["KHR_draco_mesh_compression"])"));
    const Id empty = b.show(gltf::glb({}));
    const Id good = b.show(plate());
    load_all(*b.w);
    CHECK(b.why(unread).find("can't be read") != std::string::npos);
    CHECK(b.why(squeezed).find("KHR_draco_mesh_compression") != std::string::npos);
    CHECK(b.why(empty).find("no triangles") != std::string::npos);
    CHECK(b.said.size() == 3);
    CHECK(b.why(good) == "");
    CHECK(b.w->get<Model>(good)->mesh);
}

TEST_CASE("model: two files of one shape that differ in their pictures are each made, also in one step") {
    Board b;
    const std::string pictured = R"({"pbrMetallicRoughness":{"baseColorTexture":{"index":0}}})";
    const auto card = [&](uint8_t grey) { return gltf::glb({gltf::rectangle({0, 0}, {8, 8}, 0, pictured)}, {plain(8, 8, grey)}); };
    const Id light = b.show(card(200)), dark = b.show(card(50));
    load_all(*b.w);
    const Model one = *b.w->get<Model>(light), other = *b.w->get<Model>(dark);
    CHECK(one.mesh);
    CHECK(other.mesh == one.mesh);
    CHECK(b.w->payloads().has(one.pictures));
    CHECK(b.w->payloads().has(other.pictures));
    CHECK(other.pictures != one.pictures);
}

TEST_CASE("model: one that is given another file shows the file before until the new one is read") {
    Board b;
    const Id id = b.show(plate());
    load_all(*b.w);
    const Model before = *b.w->get<Model>(id);
    REQUIRE(before.mesh);
    const std::vector<std::byte> wide = gltf::glb({gltf::rectangle({-50, -50}, {50, 50}, 0)});
    b.show_instead(id, wide);
    b.w->step();
    CHECK(b.w->get<Model>(id)->mesh == before.mesh);
    CHECK(b.w->get<Bounds>(id)->max.x == 30);
    load_all(*b.w);
    CHECK(b.w->get<Model>(id)->mesh != before.mesh);
    CHECK(b.w->get<Bounds>(id)->max.x == 50);
    // One that can't be read leaves it as it is, and says why.
    const std::span<const std::byte> broken = std::as_bytes(std::span(kBroken));
    b.show_instead(id, {broken.begin(), broken.end()});
    load_all(*b.w);
    CHECK(b.w->get<Bounds>(id)->max.x == 50);
    CHECK(b.why(id) != "");
    // Nothing is wrong once the last good one is back, which needs no reading.
    b.show_instead(id, wide);
    load_all(*b.w);
    CHECK(b.w->get<Bounds>(id)->max.x == 50);
    CHECK(b.why(id) == "");
}

TEST_CASE("model: one that gets a file that can be read no longer says that it is broken, and keeps what others say of it") {
    Board b;
    const Id id = b.show(kBroken), unwired = b.show(kBroken);
    load_all(*b.w);
    REQUIRE(b.why(id) != "");
    b.w->set(unwired, RenderFailure{0, "no wire brings its picture"});
    b.show_instead(id, plate());
    b.show_instead(unwired, plate());
    load_all(*b.w);
    CHECK(b.w->get<Model>(id)->mesh);
    CHECK(b.why(id) == "");
    CHECK(b.w->get<Model>(unwired)->mesh);
    CHECK(b.why(unwired) == "no wire brings its picture");
}

TEST_CASE("model: a file that keeps its buffers or pictures in other files says so") {
    Board b;
    const Id shape = b.show(std::string(R"({"asset":{"version":"2.0"},"buffers":[{"uri":"shape.bin","byteLength":36}]})"));
    const std::string pictured = R"({"pbrMetallicRoughness":{"baseColorTexture":{"index":0}}})";
    const Id wood = b.show(gltf::glb({gltf::rectangle({0, 0}, {8, 8}, 0, pictured)}, {}, R"(,"images":[{"uri":"wood.png"}],"textures":[{"source":0}])"));
    load_all(*b.w);
    CHECK(b.why(shape).find("in other files") != std::string::npos);
    CHECK(b.why(wood).find("in other files") != std::string::npos);
    // A picture that the look doesn't use may be anywhere.
    const std::string bumpy = R"({"normalTexture":{"index":0}})";
    const Id bumps = b.show(gltf::glb({gltf::rectangle({0, 0}, {8, 8}, 0, bumpy)}, {}, R"(,"images":[{"uri":"bumps.png"}],"textures":[{"source":0}])"));
    load_all(*b.w);
    CHECK(b.why(bumps) == "");
    CHECK(b.w->get<Model>(bumps)->mesh);
}

TEST_CASE("model: a file that counts more values than it has bytes is refused as one that can't be read") {
    Board b;
    // This many positions of 12 bytes each are 12 bytes in all when 64 bits count them.
    const std::string file = R"({"asset":{"version":"2.0"},"buffers":[{"uri":"data:application/octet-stream;base64,AAAAAAAAAAAAAAAA","byteLength":12}],
        "bufferViews":[{"buffer":0,"byteLength":12}],"accessors":[{"bufferView":0,"componentType":5126,"count":4611686018427387905,"type":"VEC3"}],
        "meshes":[{"primitives":[{"attributes":{"POSITION":0}}]}],"nodes":[{"mesh":0}]})";
    const Id id = b.show(file);
    load_all(*b.w);
    CHECK(b.why(id).find("can't be read as glTF") != std::string::npos);
}

TEST_CASE("model: a mesh whose bytes aren't as the maker writes them is refused before a GPU reads it") {
    Board b;
    const Id id = b.show(plate());
    load_all(*b.w);
    REQUIRE(b.w->get<Model>(id)->mesh);
    const PayloadBytes& made = *b.w->payloads().get(b.w->get<Model>(id)->mesh);
    std::vector<uint32_t> words(made.size() / sizeof(uint32_t));
    std::memcpy(words.data(), made.data(), made.size());
    const render::PayloadViews views;
    const auto reads = [&](const std::vector<uint32_t>& mesh) {
        render::GpuData out;
        std::string error;
        const bool read = (*views.find(render::kModelMeshView))(std::as_bytes(std::span(mesh)), out, error);
        CHECK(read == error.empty());
        return read;
    };
    CHECK(reads(words));
    const auto with = [&](size_t at, uint32_t value) {
        std::vector<uint32_t> changed = words;
        changed[at] = value;
        return changed;
    };
    CHECK_FALSE(reads({}));
    CHECK_FALSE(reads({words.begin(), words.begin() + 8}));
    // The head: how many indices, how often, where from, and where materials and vertices begin.
    for (size_t at = 0; at < 12; ++at) {
        INFO("word " << at);
        CHECK_FALSE(reads(with(at, words[at] + 1)));
        CHECK_FALSE(reads(with(at, 0xFFFFFFFF)));
    }
    // An index past its four vertices, and a vertex with a material past its two.
    CHECK_FALSE(reads(with(words[2], 4)));
    CHECK_FALSE(reads(with(words[11] + 6, 2)));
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

TEST_CASE("model: a picture that can't be decoded is white, and the others stay as they are") {
    using namespace render;
    const std::vector<unsigned char> good = plain(16, 16, 60);
    std::vector<unsigned char> torn = plain(16, 16, 60);
    // Its header is whole, and hardly any of its pixels are there.
    torn.resize(50);
    std::vector<ModelPicture> pictures{{std::as_bytes(std::span(good)), true}, {std::as_bytes(std::span(torn)), true}};
    const std::vector<std::byte> payload = pack_model_pictures(pictures);
    REQUIRE(pictures[1].width == 16);
    GpuData out;
    std::string error;
    REQUIRE(model_pictures_view(payload, out, error));
    const auto at = [&](const ModelPicture& p, uint32_t x, uint32_t y) { return int(out.bytes[(size_t(p.y + y) * out.width + p.x + x) * 4]); };
    CHECK(at(pictures[0], 15, 15) == 60);
    CHECK(at(pictures[1], 15, 15) == 255);
    CHECK(at(pictures[1], 16, 0) == 255);
}

TEST_CASE("model: a placed picture without a width or a height is refused") {
    using namespace render;
    const std::vector<unsigned char> grey = plain(16, 16, 60);
    std::vector<ModelPicture> pictures{{std::as_bytes(std::span(grey)), true}};
    const std::vector<std::byte> payload = pack_model_pictures(pictures);
    // After the texture's width, height and count, a picture has its x, y, width and height.
    for (const size_t word : {size_t(5), size_t(6)}) {
        std::vector<std::byte> changed = payload;
        std::memset(changed.data() + word * sizeof(uint32_t), 0, sizeof(uint32_t));
        GpuData out;
        std::string error;
        CHECK_FALSE(model_pictures_view(changed, out, error));
    }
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
    Longest steps;
    Id id;
    const auto began = std::chrono::steady_clock::now();
    const double first = steps.of([&] {
        id = b.show(file);
        b.w->step();
    });
    while (!b.w->get<Model>(id)->mesh && std::chrono::steady_clock::now() - began < std::chrono::minutes(2)) {
        steps.of([&] { b.w->step(); });
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    const double took = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began).count();
    MESSAGE("a file of " << file.size() << " bytes was made after " << took << " ms, the step that brought it took " << first << " ms and the longest " << steps.ms << " ms");
    REQUIRE(b.w->get<Model>(id)->mesh);
    CHECK(b.w->get<Model>(id)->triangles >= 1'000'000);
    CHECK(steps.ms < took / 2);
}
