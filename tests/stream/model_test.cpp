#include <doctest/doctest.h>

#include <array>
#include <vector>

#include "davinci/lib/media.hpp"
#include "davinci/payloads.hpp"
#include "davinci/render/gpu_scene.hpp"
#include "davinci/render/model_look.hpp"
#include "gltf.hpp"
#include "stage.hpp"

// A model that RenderOn puts on the node, from its file to what a reader of its stream shows.
using namespace dv;
using namespace streamtest;

TEST_CASE("node picture: a model drawn on the node arrives in the stream it is wired to, and again after a turn") {
    if (!device()) return;
    RawEncoders encoders;
    Stage s(&encoders);
    render::Compiled shader = compiled(DV_SHADERS_DIR, "model");
    render::SceneShaders shaders;
    shaders.models = render::put(*s.w, render::model_description(render::store(*s.w, shader)));
    s.w->set(s.w->create(), shaders);
    const std::vector<std::byte> file = gltf::glb({gltf::rectangle({-40, -30}, {40, 30}, 5, gltf::colour("1,0,0,1")), gltf::rectangle({-40, -30}, {40, 30}, -5, gltf::colour("0,1,0,1"))});
    const Id id = model::create(*s.w, file.data(), file.size(), {}, s.lib.root());
    s.draw_on_node(id);
    s.step(20);

    Follower f{RawDecoder{}};
    f.follow(s.stream(id));
    REQUIRE(f.exact());
    CHECK(f.shown().surface.width == 80);
    CHECK(f.shown().surface.height == 60);
    CHECK(f.shown().rgba == s.pixels(id));
    const auto middle = [&] {
        const uint8_t* p = &f.shown().rgba[(size_t(f.shown().surface.height / 2) * f.shown().surface.width + f.shown().surface.width / 2) * surface::kPixelBytes];
        return std::array<int, 4>{p[0], p[1], p[2], p[3]};
    };
    CHECK(middle()[0] > 180);
    CHECK(middle()[1] < 120);
    CHECK(middle()[3] == 255);

    Placement p = *s.w->get<Placement>(id);
    p.rot = {0, 1, 0, 0};
    s.w->set(id, p);
    s.step(20);
    f.follow(s.stream(id));
    REQUIRE(f.exact());
    CHECK(middle()[1] > 180);
    CHECK(middle()[0] < 180);
}
