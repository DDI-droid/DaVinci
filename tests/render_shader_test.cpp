#include <doctest/doctest.h>

#include "davinci/payloads.hpp"
#include "davinci/render/shader.hpp"
#include "test_world.hpp"

using namespace dv;
using namespace dv::render;

namespace {

Shader quad_shader() {
    Shader s;
    s.entries = {{"quad_vertex", Stage::Vertex, {1, 1, 1}, {5, 1}}, {"quad_fragment", Stage::Fragment, {1, 1, 1}, {5, 2}},
                 {"cull", Stage::Compute, {64, 1, 1}, {5, 3}}};
    s.params = {{"view", ParamKind::Uniform, 0, 0, 0}, {"element", ParamKind::Storage, 0, 1, 1}, {"image", ParamKind::Texture, 0, 2, 0}};
    s.spirv = {1, 2};
    s.compilers = "slang 2026.23.1; spirv-cross vulkan-sdk-1.4.363.0";
    return s;
}

Description quad_use(std::string vertex, std::vector<Bind> binds) {
    Description d;
    Resource target;
    target.name = "target";
    target.kind = Kind::Texture;
    target.origin = Origin::World;
    d.resources.push_back(target);
    Resource view = target;
    view.name = "view";
    view.kind = Kind::Buffer;
    view.world.source = Source::View;
    d.resources.push_back(view);
    Pipeline p;
    p.shader = {7, 7};
    p.vertex = std::move(vertex);
    p.fragment = "quad_fragment";
    d.pipelines.push_back(p);
    Command c;
    c.pipeline = 0;
    c.binds = std::move(binds);
    c.count[0] = Count::of(4);
    Pass pass;
    pass.name = "draw";
    pass.color = {{0, Load::Keep, {}}};
    pass.commands = {c};
    d.passes.push_back(pass);
    return d;
}

} // namespace

TEST_CASE("render shader: a shader record survives encoding and is one payload") {
    Shader s = quad_shader();
    REQUIRE(validate(s).empty());
    std::vector<std::byte> bytes = encode(s);
    std::optional<Shader> back = decode_shader(bytes);
    REQUIRE(back);
    CHECK(encode(*back) == bytes);
    CHECK(find_entry(*back, "cull")->threads[0] == 64);
    CHECK(find_param(*back, "element")->metal_index == 1);
    CHECK(find_entry(*back, "quad_fragment")->msl == Hash128{5, 2});
    CHECK(back->compilers == s.compilers);

    auto w = test_world(0, size_t(1) << 30);
    Hash128 h = put(*w, s);
    CHECK(put(*w, s) == h);
    REQUIRE(get_shader(*w, h));
    for (size_t cut = 0; cut < bytes.size(); ++cut) CHECK_FALSE(decode_shader(std::span(bytes.data(), cut)));
}

TEST_CASE("render shader: a description's use of a shader is checked against its entry points and parameters") {
    Shader s = quad_shader();
    CHECK(check_use(quad_use("quad_vertex", {{"view", 1}}), 0, s).empty());
    CHECK(check_use(quad_use("missing", {{"view", 1}}), 0, s) == "the shader has no entry point 'missing'");
    CHECK(check_use(quad_use("cull", {{"view", 1}}), 0, s) == "entry point 'cull' is for another stage");
    CHECK(check_use(quad_use("quad_vertex", {{"camera", 1}}), 0, s) == "the shader has no parameter 'camera'");
    CHECK(check_use(quad_use("quad_vertex", {{"image", 1}}), 0, s) == "parameter 'image' takes another kind of resource");
}

TEST_CASE("render shader: the compilers are part of the record, so a different compiler makes a different record") {
    auto w = test_world(0, size_t(1) << 30);
    Shader s = quad_shader();
    Hash128 a = put(*w, s);
    s.compilers = "slang 2026.24.0; spirv-cross vulkan-sdk-1.4.363.0";
    CHECK(put(*w, s) != a);
}

TEST_CASE("render shader: Metal source alone, one per entry point, is compiled code") {
    Shader s = quad_shader();
    s.spirv = {};
    CHECK(validate(s).empty());
}

TEST_CASE("render shader: malformed records are refused") {
    Shader s = quad_shader();
    s.entries[2].threads[1] = 0;
    CHECK(validate(s) == "a compute entry point needs a group size");
    s = quad_shader();
    s.params[1].name = "view";
    CHECK(validate(s) == "parameter names are unique and short");
    s = quad_shader();
    s.spirv = {};
    s.entries[1].msl = {};
    CHECK(validate(s) == "a shader needs compiled code");
}
