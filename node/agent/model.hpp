#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "davinci/history_chain.hpp"

namespace dv::agents {

enum class ModelEventKind : uint8_t { Text, Tool, Speech, Message, Error, End };
struct ModelPiece { ModelEventKind kind = ModelEventKind::Text; Id target; std::string text; };
struct ConversationSnapshot { Id interaction; Hash128 history; uint64_t count = 0; std::vector<history_chain::Entry> entries; };
struct ModelRequest {
    uint64_t basis = 0, turn = 0;
    uint32_t slot = 0;
    Hash128 history;
    std::vector<history_chain::Entry> entries;
    std::vector<ConversationSnapshot> conversations;
};
struct ModelEvent { uint64_t call = 0; ModelRequest request; uint32_t index = 0; ModelPiece piece; };

class Model {
public:
    virtual ~Model() = default;
    virtual uint64_t start(const ModelRequest& request) = 0;
    virtual void cancel(uint64_t call) = 0;
    virtual std::vector<ModelEvent> poll() = 0;
    virtual bool active() const = 0;
};

using ModelFactory = std::function<std::unique_ptr<Model>(std::span<const std::byte>)>;

} // namespace dv::agents
