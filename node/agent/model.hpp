#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "davinci/base.hpp"

namespace dv::agents {

enum class ModelEventKind : uint8_t { Text, Tool, Speech, Message, Error, End, Reasoning };
struct ProviderState { std::string provider, data; };
struct ModelPiece { ModelEventKind kind = ModelEventKind::Text; Id target; std::string text; ProviderState state; };
struct ModelPicture { std::string media_type; std::vector<std::byte> bytes; };
struct Line { Id previous, from; uint64_t call = 0; uint8_t kind = 0; std::string text; std::vector<ModelPicture> pictures; ProviderState state; };
struct HistoryChunk { std::shared_ptr<const HistoryChunk> previous; std::vector<Line> entries; };
struct ConversationSnapshot { Id interaction, history; std::vector<Line> entries; std::string words; bool talking = false; std::shared_ptr<const HistoryChunk> tail; };
struct ModelRequest {
    uint64_t input = 0;
    Id history;
    std::vector<Line> entries;
    std::vector<ConversationSnapshot> conversations;
    std::string words;
    std::shared_ptr<const HistoryChunk> tail;
};
struct ModelUsage { uint64_t fresh = 0, cached = 0, written = 0, output = 0; bool available = false; };
struct ModelEvent { uint64_t call = 0; std::shared_ptr<const ModelRequest> request; ModelPiece piece; ModelUsage usage; };

class Model {
public:
    virtual ~Model() = default;
    virtual uint64_t start(std::shared_ptr<const ModelRequest> request) = 0;
    uint64_t start(const ModelRequest& request) { return start(std::make_shared<const ModelRequest>(request)); }
    virtual void cancel(uint64_t call) = 0;
    virtual std::vector<ModelEvent> poll() = 0;
    virtual bool active() const = 0;
};

struct ModelSettings {
    // Tool schemas use objects with name, description and input_schema.
    std::string provider, model, effort, instructions, tools_json, form_json;
    std::string key_environment, key_file, base_url;
};

struct ModelRoute {
    std::string key, base_url;
};
struct ModelRoutes {
    ModelRoute claude, openai;
};

std::vector<std::byte> encode_model_settings(const ModelSettings& settings);
std::vector<std::byte> encode_model_routes(const ModelRoutes& routes);
bool decode_model_routes(std::span<const std::byte> bytes, ModelRoutes& routes);
std::unique_ptr<Model> claude_model(ModelSettings settings);
std::unique_ptr<Model> claude_model(ModelSettings settings, ModelRoute route);
std::unique_ptr<Model> openai_model(ModelSettings settings);
std::unique_ptr<Model> openai_model(ModelSettings settings, ModelRoute route);

using ModelFactory = std::function<std::unique_ptr<Model>(std::span<const std::byte>)>;
ModelFactory model_factory(ModelSettings defaults = {});
ModelFactory model_factory(ModelSettings defaults, std::shared_ptr<const ModelRoutes> routes);

} // namespace dv::agents
