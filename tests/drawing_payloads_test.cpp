#include <doctest/doctest.h>

#include <algorithm>
#include <filesystem>

#include "davinci/payloads.hpp"
#include "davinci/render/shader.hpp"
#include "davinci/save.hpp"
#include "scratch_dir.hpp"
#include "test_world.hpp"

// A drawing's shader is a payload that only its description names, and the shader's code one that only the shader names.
using namespace dv;
using namespace dv::render;

namespace drawing_payloads {
// What an agent's code may keep for later: a look that no entity is drawn by yet.
struct Look {
    Hash128 drawing;
};
} // namespace drawing_payloads
DV_FIELDS(drawing_payloads::Look, drawing)

namespace {

constexpr size_t kReserve = size_t(1) << 30;
constexpr uint64_t kGrace = 600;

Hash128 code(World& w, const std::string& s) { return w.payloads().put(s.data(), s.size(), w.step_number()); }

// The shader's record first, then its code.
std::vector<Hash128> shader(World& w, const std::string& name) {
    Shader s;
    s.spirv = code(w, name + " in SPIR-V");
    s.entries = {{"corners", Stage::Vertex, {1, 1, 1}, code(w, name + "'s corners in Metal"), {}}, {"colour", Stage::Fragment, {1, 1, 1}, code(w, name + "'s colour in Metal"), {}}};
    s.compilers = "none, as this is a test";
    REQUIRE(validate(s).empty());
    return {put(w, s), s.spirv, s.entries[0].msl, s.entries[1].msl};
}

Hash128 description(World& w, Hash128 record, Topology topology = Topology::Triangles) {
    Pipeline p;
    p.shader = record;
    p.vertex = "corners";
    p.fragment = "colour";
    p.topology = topology;
    Description d;
    d.pipelines = {p};
    REQUIRE(validate(d).empty());
    return put(w, d);
}

size_t held(World& w, const std::vector<Hash128>& payloads) {
    return size_t(std::count_if(payloads.begin(), payloads.end(), [&](Hash128 h) { return w.payloads().has(h); }));
}

size_t on_disk(const ScratchDir& dir, const std::vector<Hash128>& payloads) {
    const auto read = save::payload_reader(dir.path);
    return size_t(std::count_if(payloads.begin(), payloads.end(), [&](Hash128 h) {
        std::vector<std::byte> bytes;
        return read(h, bytes);
    }));
}

// A snapshot every few steps, each of which collects what the ones kept don't name.
save::Config often() {
    save::Config cfg{5, 1, 1};
    cfg.packs.pack_bytes = 1;
    return cfg;
}

void run(World& w, uint64_t steps) {
    for (uint64_t i = 0; i < steps; ++i) {
        w.step();
        w.payloads().sweep(w.step_number(), kGrace);
    }
}

} // namespace

TEST_CASE("drawing payloads: a shader stays as long as a drawing uses it, and is freed once none does") {
    auto w = test_world(0, kReserve);
    const std::vector<Hash128> used = shader(*w, "glow"), unused = shader(*w, "nobody's");
    const Id first = w->create(), second = w->create();
    w->set(first, RenderDescription{description(*w, used[0])});
    w->set(second, RenderDescription{description(*w, used[0], Topology::TriangleStrip)});
    run(*w, 3 * kGrace + 1);
    CHECK(held(*w, used) == used.size());
    CHECK(held(*w, unused) == 0);

    w->destroy(first);
    run(*w, 3 * kGrace + 1);
    CHECK(held(*w, used) == used.size());

    // The description goes first, then the shader, then its code.
    w->destroy(second);
    run(*w, 3 * kGrace + 3);
    CHECK(held(*w, used) == 0);
}

TEST_CASE("drawing payloads: a drawing with a new shader lets go of the old one") {
    auto w = test_world(0, kReserve);
    const std::vector<Hash128> before = shader(*w, "dull"), now = shader(*w, "bright");
    const Id id = w->create();
    w->set(id, RenderDescription{description(*w, before[0])});
    run(*w, 1);
    w->set(id, RenderDescription{description(*w, now[0])});
    run(*w, 3 * kGrace + 3);
    CHECK(held(*w, before) == 0);
    CHECK(held(*w, now) == now.size());
}

TEST_CASE("drawing payloads: a shader is saved with the board and kept over restarts in which nobody reads it; one no drawing uses goes from the disk") {
    ScratchDir dir;
    std::vector<Hash128> used, dropped;
    Id keeps, drops;
    {
        auto w = test_world(0, kReserve);
        save::Saver saver(*w, dir.path, 6, often());
        used = shader(*w, "glow");
        dropped = shader(*w, "dull");
        keeps = w->create();
        drops = w->create();
        w->set(keeps, RenderDescription{description(*w, used[0])});
        w->set(drops, RenderDescription{description(*w, dropped[0])});
        run(*w, 2);
        saver.flush();
        CHECK(on_disk(dir, used) == used.size());
        CHECK(on_disk(dir, dropped) == dropped.size());
    }
    bool crashed = false;
    SUBCASE("a clean stop") {}
    SUBCASE("a crash") { crashed = true; }
    if (crashed) std::filesystem::remove(dir.path + "/stopped-cleanly");
    {
        save::Loaded loaded = save::load(dir.path);
        REQUIRE_MESSAGE(loaded.world, loaded.error);
        World& w = *loaded.world;
        save::Saver saver(w, dir.path, 6, often());
        w.destroy(drops);
        run(w, 30);
        saver.flush();
        CHECK_FALSE(w.payloads().has(w.get<RenderDescription>(keeps)->description));
    }
    CHECK(on_disk(dir, used) == used.size());
    CHECK(on_disk(dir, dropped) == 0);
}

TEST_CASE("drawing payloads: a look that only an agent's own component names is saved with its shader and code, and kept over restarts") {
    ScratchDir dir;
    std::vector<Hash128> look;
    {
        auto w = test_world(0, kReserve);
        save::Saver saver(*w, dir.path, 6, often());
        look = shader(*w, "glow");
        look.push_back(description(*w, look[0]));
        w->set(w->create(), drawing_payloads::Look{look.back()});
        run(*w, 2);
    }
    CHECK(on_disk(dir, look) == look.size());
    {
        save::Loaded loaded = save::load(dir.path);
        REQUIRE_MESSAGE(loaded.world, loaded.error);
        save::Saver saver(*loaded.world, dir.path, 6, often());
        run(*loaded.world, 30);
    }
    CHECK(on_disk(dir, look) == look.size());
}
