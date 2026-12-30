#pragma once
#include <string>
#include <vector>

#include "davinci/render/description.hpp"
#include "davinci/render/shader.hpp"
#include "davinci/world.hpp"

inline dv::render::Resource from_world(std::string name, dv::render::Kind kind, dv::render::WorldBinding world) {
    dv::render::Resource out;
    out.name = std::move(name);
    out.kind = kind;
    out.origin = dv::render::Origin::World;
    out.world = std::move(world);
    return out;
}

// A description whose one draw binds all of these, for a device that only looks at what it's given.
inline dv::render::Description draws_from(dv::World& w, dv::render::Scope scope, const std::vector<dv::render::Resource>& resources) {
    using namespace dv::render;
    const auto code = [&](uint8_t which) {
        const std::vector<std::byte> bytes(16, std::byte(which));
        return w.payloads().put(bytes.data(), bytes.size(), w.step_number());
    };
    Shader shader;
    shader.entries.resize(2);
    shader.entries[0].name = "vertex";
    shader.entries[1].name = "fragment";
    shader.entries[1].stage = Stage::Fragment;
    shader.spirv = code(201);
    shader.entries[0].msl = code(202);
    shader.entries[1].msl = code(203);
    Description d;
    d.scope = scope;
    d.resources = {from_world("target", Kind::Texture, {})};
    d.passes.resize(1);
    d.passes[0].name = "draw";
    d.passes[0].color = {{0, Load::Keep, {}}};
    Command draw;
    draw.pipeline = 0;
    draw.count[0] = Count::of(3);
    for (uint32_t i = 0; i < resources.size(); ++i) {
        Param param;
        param.name = resources[i].name;
        param.kind = resources[i].kind == Kind::Texture ? ParamKind::Texture : ParamKind::Storage;
        param.vulkan_binding = param.metal_index = i;
        shader.params.push_back(param);
        shader.entries[1].params.push_back(i);
        draw.binds.push_back({param.name, i + 1});
        d.resources.push_back(resources[i]);
    }
    if (scope == Scope::Instances) {
        // A scene draws once for each segment, by counts that a compute pass would write.
        Resource counts;
        counts.name = "draws";
        counts.per_segment = 16;
        draw.per_segment = true;
        draw.indirect = uint32_t(d.resources.size());
        d.resources.push_back(counts);
    }
    d.passes[0].commands = {draw};
    Pipeline with;
    with.shader = put(w, shader);
    with.vertex = "vertex";
    with.fragment = "fragment";
    d.pipelines = {with};
    return d;
}
