#include <doctest/doctest.h>

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

#include "davinci/lib/board.hpp"
#include "davinci/lib/media.hpp"
#include "davinci/render/gpu_scene.hpp"
#include "davinci/render/model_look.hpp"
#include "davinci/render/renderer.hpp"
#include "davinci/render/shader.hpp"
#include "forest.hpp"
#include "gltf.hpp"
#include "null_device.hpp"

// A model from the main node's file to what an iPad draws it with.
namespace quic_test {
namespace {

using dv::Hash128;
using dv::Id;
using dv::World;
using dv::model::Model;

Hash128 stored(World& w, const std::string& text) { return w.payloads().put(text.data(), text.size(), w.step_number()); }

// model.slang's record as the node's compiler stores one, with other words for its code.
Hash128 model_shader(World& w) {
    using namespace dv::render;
    Shader s;
    for (const char* name : {"model_vertex", "solid_fragment", "see_through_fragment"})
        s.entries.push_back({name, s.entries.empty() ? Stage::Vertex : Stage::Fragment, {1, 1, 1}, stored(w, std::string("metal source of ") + name), {0, 1, 2, 3}});
    s.params = {{"view", ParamKind::Uniform, 0, 0, 0}, {"element", ParamKind::Storage, 0, 1, 1}, {"mesh", ParamKind::Storage, 0, 2, 2}, {"pictures", ParamKind::Texture, 0, 3, 0}};
    s.spirv = stored(w, "spirv of the model shader");
    return put(w, s);
}

// Any record does for the scene's own shaders, as nothing here draws with them.
Hash128 other_shader(World& w, const std::string& name) {
    using namespace dv::render;
    Shader s;
    s.entries = {{name, Stage::Compute, {1, 1, 1}, stored(w, "metal source of " + name), {}}};
    s.spirv = stored(w, "spirv of " + name);
    return put(w, s);
}

// An iPad's board, its library and its renderer, and every payload it asks its peers for.
struct Pad {
    World& w;
    dv::board::Library library{w};
    NullDevice device;
    std::unique_ptr<dv::render::Renderer> renderer;
    dv::render::DeviceHandle target = device.create_texture({64, 64, dv::render::kWorkingFormat, dv::render::kUseAttachment});
    std::vector<Hash128> asked;

    explicit Pad(World& world) : w(world) {
        library.open();
        renderer = std::make_unique<dv::render::Renderer>(w, device, library.order());
        w.payloads().ask_peers = [this, ask = w.payloads().ask_peers](Hash128 h) {
            asked.push_back(h);
            if (ask) ask(h);
        };
    }
    uint32_t draw() { return renderer->render({{0, 0, 0}, 1, {64, 64}, 1}, target, 64, 64).drawn; }
    bool asked_for(Hash128 h) const { return std::find(asked.begin(), asked.end(), h) != asked.end(); }
};

} // namespace

TEST_CASE("model: an iPad that joins draws one without ever asking for its file, and turning it brings no payload") {
    Machine main = main_node("model-main");
    World& w = *main.world;
    dv::board::Library library(w);
    library.open();
    REQUIRE(dv::render::share_scene(w, other_shader(w, "scene_cull"), other_shader(w, "scene_draw"), other_shader(w, "video"), model_shader(w)) == "");
    Machine ipad = joining("model-pad", dv::MachineKind::IPad, main);
    Pad pad(*ipad.world);
    Forest forest{main, {&ipad}};
    const Id board = dv::machines::board_of(w, join(forest, ipad));
    REQUIRE(board);

    const std::vector<std::byte> file = gltf::glb({gltf::rectangle({-10, -10}, {10, 10}, 0, gltf::colour("1,0,0,1"))});
    const Id id = dv::model::create(w, file.data(), file.size(), {}, board);
    const Hash128 named = w.get<Model>(id)->file;
    REQUIRE(forest.until([&] { return pad.draw() == 1; }));
    const Model there = *pad.w.get<Model>(id);
    CHECK(there.mesh == w.get<Model>(id)->mesh);
    CHECK(pad.w.payloads().has(there.mesh));
    CHECK(pad.asked_for(there.mesh));
    CHECK(pad.asked_for(there.pictures));
    CHECK_FALSE(pad.asked_for(named));
    CHECK_FALSE(pad.w.payloads().has(named));

    const size_t asked = pad.asked.size();
    const uint64_t payloads = pad.w.payloads().arrivals();
    dv::Placement turned = *w.get<dv::Placement>(id);
    turned.rot = {0, 1, 0, 0};
    w.set(id, turned);
    REQUIRE(forest.until([&] { return pad.draw() == 1 && pad.w.get<dv::Placement>(id)->rot.y == 1; }));
    forest.run(50);
    CHECK(pad.asked.size() == asked);
    CHECK(pad.w.payloads().arrivals() == payloads);
}

} // namespace quic_test
