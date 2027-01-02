#pragma once
#include "davinci/lib/interact.hpp"

namespace dv::hud {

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

} // namespace dv::hud

DV_FIELDS(dv::hud::ToolChoice, tool)
DV_SPARSE(dv::hud::ToolChoice)
DV_FIELDS(dv::hud::Voice, state, heard, spoken)
DV_SPARSE(dv::hud::Voice)
