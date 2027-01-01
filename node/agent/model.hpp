#pragma once

#include <chrono>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "davinci/history_chain.hpp"

namespace dv::agents {

enum class ModelEventKind : uint8_t { Text, Tool, Speech, Message, Error, End };

struct ModelPiece {
    uint32_t delay_ms = 0;
    ModelEventKind kind = ModelEventKind::Text;
    Id target;
    std::string text;
    uint64_t gate = 0;
};

struct ModelScript {
    std::vector<std::vector<ModelPiece>> calls;
    bool late_after_cancel = false;
};

struct ConversationSnapshot { Id interaction; Hash128 history; uint64_t count = 0; std::vector<history_chain::Entry> entries; };

struct ModelRequest {
    uint64_t messages = 0;
    uint64_t words = 0;
    uint32_t slot = 0;
    Hash128 history;
    std::vector<history_chain::Entry> entries;
    std::vector<ConversationSnapshot> conversations;
};

struct ModelEvent {
    uint64_t call = 0;
    ModelRequest request;
    uint32_t index = 0;
    ModelPiece piece;
};

class Model {
public:
    virtual ~Model() = default;
    virtual uint64_t start(const ModelRequest& request) = 0;
    virtual void cancel(uint64_t call) = 0;
    virtual void release(uint64_t gate) = 0;
    virtual std::vector<ModelEvent> poll() = 0;
    virtual bool active() const = 0;
};

std::vector<std::byte> encode_script(const ModelScript& script);
bool decode_script(std::span<const std::byte> bytes, ModelScript& script);
std::unique_ptr<Model> played_model(ModelScript script);

} // namespace dv::agents
