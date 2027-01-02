#pragma once

#include "agent/model.hpp"

namespace dv::agents {

struct ScriptPiece {
    uint32_t delay_ms = 0;
    ModelEventKind kind = ModelEventKind::Text;
    Id target;
    std::string text;
    uint64_t gate = 0;
};
struct ModelScript {
    std::vector<std::vector<ScriptPiece>> calls;
    bool late_after_cancel = false;
    std::string gate_file, trace_file, resume_after;
    uint32_t resume_call = 0, fail_starts = 0;
};

std::vector<std::byte> encode_script(const ModelScript& script);
bool decode_script(std::span<const std::byte> bytes, ModelScript& script);
std::unique_ptr<Model> played_model(ModelScript script);
void release(Model& model, uint64_t gate);
ModelFactory played_factory();

} // namespace dv::agents
