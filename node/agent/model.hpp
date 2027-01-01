#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "davinci/base.hpp"

namespace dv::agents {

enum class ModelEventKind : uint8_t { Text, Tool, Speech, Message, Error, End };
struct ModelPiece { ModelEventKind kind = ModelEventKind::Text; Id target; std::string text; };
struct Line { Id previous, from; uint64_t call = 0; uint8_t kind = 0; std::string text; };
struct ConversationSnapshot { Id interaction, history; std::vector<Line> entries; std::string words; bool talking = false; };
struct ModelRequest {
    uint64_t input = 0;
    Id history;
    std::vector<Line> entries;
    std::vector<ConversationSnapshot> conversations;
    std::string words;
};
struct ModelEvent { uint64_t call = 0; std::shared_ptr<const ModelRequest> request; ModelPiece piece; };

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
