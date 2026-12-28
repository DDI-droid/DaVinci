#pragma once
#include <string>

#include "agent/agent_board.hpp"
#include "davinci/render/shader.hpp"

// Code that an agent hands in to draw an entity by a shader of its own.
namespace agent_board {

using namespace dv::render;

// A shader that fills an entity's bounds with stripes of a colour, on a paler one.
inline std::string stripes(const std::string& colour) {
    return R"(import davinci;

ConstantBuffer<View> view;
StructuredBuffer<Element> entity;

struct Varyings {
    float4 position : SV_Position;
    float2 local : LOCAL;
};

[shader("vertex")]
Varyings corners(uint vertex : SV_VertexID) {
    float2 corner = float2(float(vertex & 1u), float((vertex >> 1u) & 1u));
    Varyings o;
    o.local = lerp(entity[0].bmin.xy, entity[0].bmax.xy, corner);
    o.position = clip_position(view, from_camera(view, entity[0], float3(o.local, 0.0)));
    return o;
}

[shader("fragment")]
float4 colour(Varyings i) : SV_Target {
    float paler = fmod(i.local.x + i.local.y + 1024.0, 16.0) < 8.0 ? 1.0 : 0.6;
    return float4(float3()" + colour + R"() * paler, 1.0);
}
)";
}

inline const std::string kGreenStripes = stripes("0.0, 1.0, 0.0"), kOrangeStripes = stripes("1.0, 0.25, 0.0");

// A snippet that gives an entity a drawing by this shader; `entity` is the shader's name for the entity's record.
inline std::string drawing(Id id, const std::string& slang, const std::string& entity = "entity") {
    return R"cpp(#include "agent/api.hpp"
#include "davinci/render/shader.hpp"

using namespace dv::render;

constexpr const char* kStripes = R"slang()cpp" + slang + R"cpp()slang";

Resource from_world(const char* name, Kind kind, Source source) {
    Resource r;
    r.name = name;
    r.kind = kind;
    r.origin = Origin::World;
    r.world.source = source;
    return r;
}

dv::code_process::once([](dv::World& w) {
    Pipeline p;
    p.shader = dv::code_process::shader(w, kStripes);
    p.vertex = "corners";
    p.fragment = "colour";
    p.topology = Topology::TriangleStrip;
    Command draw;
    draw.pipeline = 0;
    draw.binds = {{"view", 1}, {")cpp" + entity + R"cpp(", 2}};
    draw.count[0] = Count::of(4);
    Pass pass;
    pass.name = "stripes";
    pass.color = {{0, Load::Keep, {}}};
    pass.commands = {draw};
    Description d;
    d.resources = {from_world("target", Kind::Texture, Source::Target), from_world("view", Kind::Buffer, Source::View),
                   from_world("entity", Kind::Buffer, Source::Element)};
    d.pipelines = {p};
    d.passes = {pass};
    w.set()cpp" + id_of(id) + R"cpp(, dv::RenderDescription{put(w, d), {128, 128}});
});
)cpp";
}

// The entity's drawing reads this component too, which the entity may lack.
inline void read_also(World& w, Id id, const std::string& component) {
    RenderDescription drawn_by = *w.get<RenderDescription>(id);
    Description d = *get(w, drawn_by.description);
    Resource r;
    r.name = component;
    r.kind = Kind::Buffer;
    r.origin = Origin::World;
    r.world.source = Source::Component;
    r.world.type = component;
    d.resources.push_back(r);
    drawn_by.description = put(w, d);
    w.set(id, drawn_by);
}

// How a machine refuses it as long as the entity lacks the component.
inline std::string lacks(const std::string& component) { return "the element has no component " + component; }

} // namespace agent_board
