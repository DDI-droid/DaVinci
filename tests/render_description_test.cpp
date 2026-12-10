#include <doctest/doctest.h>

#include "davinci/bytes.hpp"
#include "davinci/payloads.hpp"
#include "davinci/render/description.hpp"
#include "test_world.hpp"

using namespace dv;
using namespace dv::render;

namespace {

constexpr Hash128 kShader{0x1234, 0x5678};

Resource world_resource(std::string name, Kind kind, Source source) {
    Resource r;
    r.name = std::move(name);
    r.kind = kind;
    r.origin = Origin::World;
    r.world.source = source;
    return r;
}

// One element drawn as a quad into the target, reading the view and its own placement.
Description element_quad() {
    Description d;
    d.resources.push_back(world_resource("target", Kind::Texture, Source::Target));
    d.resources.push_back(world_resource("view", Kind::Buffer, Source::View));
    d.resources.push_back(world_resource("element", Kind::Buffer, Source::Element));
    Pipeline p;
    p.shader = kShader;
    p.vertex = "quad_vertex";
    p.fragment = "quad_fragment";
    p.topology = Topology::TriangleStrip;
    d.pipelines.push_back(p);
    Command draw;
    draw.pipeline = 0;
    draw.binds = {{"view", 1}, {"element", 2}};
    draw.count[0] = Count::of(4);
    Pass pass;
    pass.name = "draw";
    pass.color = {{0, Load::Keep, {}}};
    pass.commands = {draw};
    d.passes.push_back(pass);
    return d;
}

// Every element of a kind: a compute pass culls into a list and writes the draw's counts, then one indirect draw.
Description culled_instances() {
    Description d;
    d.scope = Scope::Instances;
    d.query = {"dv::ink::Stroke"};
    d.instance_data = {"dv::ink::Stroke"};
    d.resources.push_back(world_resource("target", Kind::Texture, Source::Target));
    d.resources.push_back(world_resource("view", Kind::Buffer, Source::View));
    d.resources.push_back(world_resource("instances", Kind::Buffer, Source::Instances));
    Resource visible;
    visible.name = "visible";
    visible.per_instance = 4;
    d.resources.push_back(visible);
    Resource args;
    args.name = "args";
    args.per_segment = 16;
    d.resources.push_back(args);
    Pipeline cull;
    cull.shader = kShader;
    cull.compute = "cull";
    Pipeline fill;
    fill.shader = kShader;
    fill.vertex = "fill_vertex";
    fill.fragment = "fill_fragment";
    d.pipelines = {cull, fill};
    Command dispatch;
    dispatch.action = Action::Dispatch;
    dispatch.pipeline = 0;
    dispatch.binds = {{"view", 1}, {"instances", 2}, {"visible", 3}, {"args", 4}};
    dispatch.count[0] = Count::instances(64);
    Pass culling;
    culling.name = "cull";
    culling.kind = PassKind::Compute;
    culling.commands = {dispatch};
    Command draw;
    draw.pipeline = 1;
    draw.binds = {{"view", 1}, {"instances", 2}, {"visible", 3}};
    draw.indirect = 4;
    draw.per_segment = true;
    Pass drawing;
    drawing.name = "draw";
    drawing.color = {{0, Load::Keep, {}}};
    drawing.commands = {draw};
    d.passes = {culling, drawing};
    return d;
}

} // namespace

TEST_CASE("render description: well formed descriptions validate and survive encoding") {
    for (const Description& d : {element_quad(), culled_instances()}) {
        CHECK(validate(d).empty());
        std::vector<std::byte> bytes = encode(d);
        std::string error;
        std::optional<Description> back = decode(bytes, &error);
        REQUIRE_MESSAGE(back, error);
        CHECK(encode(*back) == bytes);
    }
}

TEST_CASE("render description: the same description is one payload, a different one another") {
    auto w = test_world(0, size_t(1) << 30);
    Hash128 a = put(*w, element_quad());
    CHECK(put(*w, element_quad()) == a);
    CHECK(put(*w, culled_instances()) != a);
    std::optional<Description> back = get(*w, a);
    REQUIRE(back);
    CHECK(back->passes.size() == 1);
    CHECK(back->resources[2].world.source == Source::Element);
    std::string error;
    CHECK_FALSE(get(*w, Hash128{9, 9}, &error));
    CHECK(error == "the description is not here");
}

TEST_CASE("render description: features name what a device lacks") {
    CHECK(features(element_quad()) == 0);
    uint32_t needed = features(culled_instances());
    CHECK(needed == (kFeatureCompute | kFeatureIndirect));
    CHECK(missing_features(needed, kAllFeatures).empty());
    CHECK(missing_features(needed, kFeatureCompute) == "indirect");
    CHECK(missing_features(needed, 0) == "compute, indirect");

    Description d = element_quad();
    Resource depth;
    depth.name = "depth";
    depth.kind = Kind::Texture;
    depth.format = Format::Depth32Float;
    d.resources.push_back(depth);
    d.passes[0].depth = {3, Load::Clear, {1, 0, 0, 0}};
    d.pipelines[0].depth = Depth::TestWrite;
    REQUIRE(validate(d).empty());
    CHECK(features(d) == kFeatureDepth);
}

TEST_CASE("render description: payload views are listed for the device to check") {
    Description d = element_quad();
    Resource image = world_resource("image", Kind::Texture, Source::Payload);
    image.world.type = "dv::image::Image";
    image.world.field = "encoded";
    image.world.view = "dv.image.rgba";
    d.resources.push_back(image);
    REQUIRE(validate(d).empty());
    CHECK(payload_views(d) == std::vector<std::string>{"dv.image.rgba"});
    d.resources.back().world.view.clear();
    CHECK(validate(d) == "resource 'image': a payload needs a field and a view");
}

TEST_CASE("render description: validation refuses malformed graphs") {
    auto refused = [](Description d, auto&& change, std::string_view why) {
        change(d);
        CHECK(validate(d) == why);
    };
    refused(element_quad(), [](Description& d) { d.resources[2].name = "view"; }, "resource 'view': named twice");
    refused(element_quad(), [](Description& d) { d.passes[0].commands[0].binds.push_back({"t", 0}); }, "pass 'draw': the target is only drawn into");
    refused(element_quad(), [](Description& d) { d.passes[0].commands[0].action = Action::Dispatch; },
            "pass 'draw': dispatches go in compute passes, draws in render passes");
    refused(element_quad(), [](Description& d) { d.pipelines[0].depth = Depth::Test; }, "pass 'draw': a depth pipeline needs a depth attachment");
    refused(element_quad(), [](Description& d) { d.passes[0].color[0].resource = 1; }, "an attachment is not a texture");
    refused(element_quad(), [](Description& d) { d.passes[0].commands[0].count[1] = Count::instances(); },
            "a count per instance outside an instances description");
    refused(element_quad(), [](Description& d) { d.passes[0].commands[0].count[0] = Count::target_width(0); }, "a count divides by zero");
    refused(element_quad(), [](Description& d) { d.passes[0].commands[0].pipeline = 7; }, "pass 'draw': a command names no pipeline");
    refused(element_quad(), [](Description& d) { d.pipelines[0].compute = "x"; }, "a pipeline is either compute or vertex and fragment");
    refused(element_quad(), [](Description& d) { d.pipelines[0].shader = {}; }, "a pipeline has no shader");
    refused(element_quad(), [](Description& d) { d.resources[1].world.source = Source::Instances; }, "resource 'view': instances in an element description");
    refused(element_quad(), [](Description& d) { d.passes[0].commands[0].indirect = 0; }, "the indirect buffer is not a buffer");
    refused(element_quad(), [](Description& d) { d.resources[1].world.source = Source::Target; }, "resource 'view': this source cannot be a buffer");
    refused(culled_instances(), [](Description& d) { d.query.clear(); }, "an instances description needs a query");
    refused(culled_instances(), [](Description& d) { d.resources[1].world.source = Source::Element; }, "resource 'view': an element source in an instances description");
    refused(culled_instances(), [](Description& d) { d.passes[0].commands[0].pipeline = 1; }, "pass 'cull': the command and its pipeline differ in kind");
    refused(culled_instances(), [](Description& d) { d.resources[4].per_segment = 0; }, "buffer 'args': has no size");
    refused(culled_instances(), [](Description& d) { d.passes[1].commands[0].per_segment = false; },
            "pass 'draw': an instances description draws once per segment, from indirect counts");
    refused(culled_instances(), [](Description& d) { d.passes[1].commands[0].indirect = kNone; },
            "pass 'draw': an instances description draws once per segment, from indirect counts");
    refused(culled_instances(), [](Description& d) { d.passes[1].color[0].resource = 3; }, "an attachment is not a texture");
}

TEST_CASE("render description: decoding refuses damaged or hostile bytes") {
    std::vector<std::byte> good = encode(culled_instances());
    for (size_t cut = 0; cut < good.size(); ++cut) {
        std::vector<std::byte> head(good.begin(), good.begin() + long(cut));
        CHECK_FALSE(decode(head));
    }
    std::vector<std::byte> longer = good;
    longer.push_back(std::byte{0});
    std::string error;
    CHECK_FALSE(decode(longer, &error));
    CHECK(error == "trailing bytes after the description");

    std::vector<std::byte> magic = good;
    magic[0] = std::byte{0};
    CHECK_FALSE(decode(magic, &error));
    CHECK(error == "not a render description");

    std::vector<std::byte> version = good;
    version[4] = std::byte{99};
    CHECK_FALSE(decode(version, &error));
    CHECK(error == "unknown description version 99");

    std::vector<std::byte> scope = good;
    scope[8] = std::byte{7};
    CHECK_FALSE(decode(scope, &error));
    CHECK(error == "truncated or malformed description");
}

TEST_CASE("render description: a huge declared count is refused before anything is allocated") {
    Writer w;
    w.u32(0x44525644);
    w.u32(kDescriptionVersion);
    w.u8(0);
    w.var(0);
    w.var(0);
    w.var(uint64_t(1) << 40);
    std::string error;
    CHECK_FALSE(decode(w.buf(), &error));
    CHECK(error == "truncated or malformed description");
}

TEST_CASE("render description: a texture sized in pixels is a whole number of them, at least one") {
    for (float bad : {0.5f, 0.f, 2.5f}) {
        Description d = element_quad();
        Resource scratch;
        scratch.name = "scratch";
        scratch.kind = Kind::Texture;
        scratch.extent = {false, bad, 8};
        d.resources.push_back(scratch);
        INFO(bad);
        CHECK(!validate(d).empty());
    }
    Description d = element_quad();
    Resource scratch;
    scratch.name = "scratch";
    scratch.kind = Kind::Texture;
    scratch.extent = {false, 1, 8};
    d.resources.push_back(scratch);
    CHECK(validate(d).empty());
}

TEST_CASE("render description: an indirect offset is a multiple of 4") {
    Description d = culled_instances();
    uint32_t args = find_resource(d, "args");
    for (Pass& p : d.passes)
        for (Command& c : p.commands)
            if (c.indirect == args) c.indirect_offset = 2;
    CHECK(validate(d).find("an indirect offset is a multiple of 4") != std::string::npos);
}

TEST_CASE("render description: per-segment draws, sizes and counts belong to instances descriptions and survive encoding") {
    Description d = culled_instances();
    d.resources.push_back(world_resource("atlas", Kind::Buffer, Source::Atlas));
    d.resources.push_back(world_resource("order", Kind::Buffer, Source::Order));
    Command draws;
    draws.action = Action::Dispatch;
    draws.pipeline = 0;
    draws.count[0] = Count::segments(64);
    d.passes[0].commands.push_back(draws);
    REQUIRE(validate(d).empty());
    std::optional<Description> back = decode(encode(d));
    REQUIRE(back);
    CHECK(back->resources[4].per_segment == 16);
    CHECK(back->resources[5].world.source == Source::Atlas);
    CHECK(back->passes[1].commands[0].per_segment);
    CHECK(back->passes[0].commands[1].count[0].basis == Basis::Segments);

    Description element = element_quad();
    element.passes[0].commands[0].per_segment = true;
    CHECK(validate(element) == "pass 'draw': only an instances description's draws run per segment");
    Description dispatching = d;
    dispatching.passes[0].commands[0].per_segment = true;
    CHECK(validate(dispatching) == "pass 'cull': only an instances description's draws run per segment");
    element = element_quad();
    element.passes[0].commands[0].count[1] = Count::segments();
    CHECK(validate(element) == "a count per instance outside an instances description");
    element = element_quad();
    element.resources.push_back(world_resource("atlas", Kind::Buffer, Source::Atlas));
    CHECK(validate(element) == "resource 'atlas': instances in an element description");
}
