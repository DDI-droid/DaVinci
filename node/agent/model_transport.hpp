#pragma once

#include <functional>
#include <memory>
#include <string>

#include <nlohmann/json.hpp>

#include "agent/model.hpp"

namespace dv::agents {

using Json = nlohmann::json;
using Emit = std::function<void(ModelPiece, ModelUsage)>;

class ModelStream {
public:
    virtual ~ModelStream() = default;
    virtual Json request(const ModelRequest& request, const ModelSettings& settings) = 0;
    virtual void event(const Json& event, const Emit& emit) = 0;
    virtual bool ended() const = 0;
};

using StreamFactory = std::function<std::unique_ptr<ModelStream>()>;
std::unique_ptr<Model> streaming_model(ModelSettings settings, ModelRoute route, StreamFactory factory);
std::string base64(std::span<const std::byte> bytes);
std::vector<const Line*> lines(const ModelRequest& request);
std::vector<const Line*> lines(const ConversationSnapshot& conversation);
void ordered_lines(const std::vector<const Line*>& history, const std::function<void(const Line&)>& emit);
uint64_t network_poll_returns();

} // namespace dv::agents
