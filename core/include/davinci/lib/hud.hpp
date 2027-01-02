#pragma once
#include "davinci/lib/interact.hpp"
#include "davinci/lib/world_placement.hpp"

namespace dv::hud {

// A rounded, filled outline in the local points of an entity.
struct Shape {
    Vec2 size;
    float radius = 0;
    Vec4 color{1, 1, 1, 1};
};

// A colour swatch changes the current ink tool when tapped by its own view.
struct ColourChoice {
    Vec4 color{0, 0, 0, 1};
};

// A palette control selects this tool when tapped by its own view.
struct ToolChoice {
    Id tool;
};

enum class VoiceState : uint8_t { Listening, Speaking, Thinking, Muted };

// Voice activity belongs to this device and is never synced or saved.
struct Voice {
    VoiceState state = VoiceState::Muted;
    uint8_t pad[3] = {};
    float heard = 0;
    float spoken = 0;
};

// Composes a descendant's placements in screen points without adding the board camera.
inline std::optional<WorldPlacement> screen_placement(World& w, Id view, Id entity) {
    if (!w.alive(view) || !w.has<ViewState>(view) || !w.alive(entity) || !w.has<Placement>(entity) || entity == view) return std::nullopt;
    std::vector<Id> chain;
    Id at = entity;
    for (; at && at != view; at = w.parent(at)) chain.push_back(at);
    if (at != view) return std::nullopt;
    WorldPlacement out;
    for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
        if (const Placement* local = w.get<Placement>(*it)) out = compose(out, *local, w.get<Bounds>(*it));
    }
    return out;
}

} // namespace dv::hud

DV_FIELDS(dv::hud::Shape, size, radius, color)
DV_SPARSE(dv::hud::Shape)
DV_FIELDS(dv::hud::ColourChoice, color)
DV_SPARSE(dv::hud::ColourChoice)
DV_FIELDS(dv::hud::ToolChoice, tool)
DV_SPARSE(dv::hud::ToolChoice)
DV_FIELDS(dv::hud::Voice, state, heard, spoken)
DV_SPARSE(dv::hud::Voice)
