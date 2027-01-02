#include "agent/model_transport.hpp"

#include <map>
#include <unordered_map>
#include <utility>

#include "agent/agents.hpp"

namespace dv::agents {
namespace {

class ClaudeStream final : public ModelStream {
public:
    Json request(const ModelRequest& request, const ModelSettings& settings) override {
        Json result = {{"model", settings.model}, {"max_tokens", 16000}, {"stream", true}, {"messages", Json::array()}};
        if (!settings.effort.empty()) {
            result["output_config"] = {{"effort", settings.effort}};
            result["thinking"] = {{"type", "adaptive"}};
        }
        if (!settings.form_json.empty()) result["output_config"]["format"] = {{"type", "json_schema"}, {"schema", Json::parse(settings.form_json)}};
        result["cache_control"] = {{"type", "ephemeral"}};
        if (!settings.instructions.empty())
            result["system"] = Json::array({{{"type", "text"}, {"text", settings.instructions}, {"cache_control", {{"type", "ephemeral"}}}}});
        if (!settings.tools_json.empty()) {
            Json tools = Json::parse(settings.tools_json);
            if (!tools.is_array()) throw std::invalid_argument("tools must be an array");
            if (!tools.empty()) tools.back()["cache_control"] = {{"type", "ephemeral"}};
            result["tools"] = std::move(tools);
        }
        Json& messages = result["messages"];
        auto append = [&](const char* role, Json block) {
            if (messages.empty() || messages.back()["role"] != role) messages.push_back({{"role", role}, {"content", Json::array()}});
            messages.back()["content"].push_back(std::move(block));
        };
        std::unordered_map<uint64_t, std::string> calls;
        auto add = [&](const Line& line) {
            const auto kind = Kind(line.kind);
            if (kind == Kind::Reasoning || kind == Kind::Tool) {
                if (line.state.provider != "claude" || line.state.data.empty()) return;
                Json block = Json::parse(line.state.data);
                if (kind == Kind::Tool) calls[line.call] = block.value("id", std::string{});
                append("assistant", std::move(block));
                return;
            }
            if (kind == Kind::Result) {
                auto found = calls.find(line.call);
                if (found != calls.end()) {
                    append("user", {{"type", "tool_result"}, {"tool_use_id", found->second}, {"content", line.text}});
                    calls.erase(found);
                }
                return;
            }
            if (kind != Kind::Message && kind != Kind::Said && kind != Kind::Heard && kind != Kind::Answer && kind != Kind::Error) return;
            const char* role = kind == Kind::Heard || kind == Kind::Answer ? "assistant" : "user";
            if (!line.text.empty()) append(role, {{"type", "text"}, {"text", line.text}});
            for (const auto& picture : line.pictures)
                append("user", {{"type", "image"}, {"source", {{"type", "base64"}, {"media_type", picture.media_type}, {"data", base64(picture.bytes)}}}});
        };
        ordered_lines(lines(request), add);
        for (const auto& conversation : request.conversations) {
            ordered_lines(lines(conversation), add);
            if (!conversation.words.empty()) append("user", {{"type", "text"}, {"text", conversation.words}});
        }
        if (!request.words.empty()) append("user", {{"type", "text"}, {"text", request.words}});
        return result;
    }

    void event(const Json& event, const Emit& emit) override {
        const std::string type = event.value("type", std::string{});
        if (type == "message_start") {
            if (event.contains("message") && event["message"].contains("usage")) usage(event["message"]["usage"]);
        } else if (type == "content_block_start") {
            blocks_[event.value("index", 0)] = event.at("content_block");
        } else if (type == "content_block_delta") {
            const int index = event.value("index", 0);
            Json& block = blocks_[index];
            const Json& delta = event.at("delta");
            const std::string kind = delta.value("type", std::string{});
            if (kind == "text_delta") {
                const std::string text = delta.value("text", std::string{});
                answered_ = answered_ || !text.empty();
                emit({ModelEventKind::Text, {}, text}, {});
            }
            else if (kind == "thinking_delta") block["thinking"] = block.value("thinking", std::string{}) + delta.value("thinking", std::string{});
            else if (kind == "signature_delta") block["signature"] = block.value("signature", std::string{}) + delta.value("signature", std::string{});
            else if (kind == "input_json_delta") arguments_[index] += delta.value("partial_json", std::string{});
        } else if (type == "content_block_stop") {
            const int index = event.value("index", 0);
            auto found = blocks_.find(index);
            if (found == blocks_.end()) return;
            Json& block = found->second;
            const std::string kind = block.value("type", std::string{});
            if (kind == "thinking" || kind == "redacted_thinking") {
                emit({ModelEventKind::Reasoning, {}, block.value("thinking", std::string{}), {"claude", block.dump()}}, {});
            } else if (kind == "tool_use") {
                if (!arguments_[index].empty()) block["input"] = Json::parse(arguments_[index]);
                const Json tool = {{"name", block.value("name", std::string{})}, {"arguments", block["input"]}};
                answered_ = true;
                emit({ModelEventKind::Tool, {}, tool.dump(), {"claude", block.dump()}}, {});
            }
            blocks_.erase(found);
            arguments_.erase(index);
        } else if (type == "message_delta") {
            if (event.contains("usage")) { usage(event["usage"]); usage_.available = true; }
        } else if (type == "message_stop") {
            ended_ = true;
            if (!answered_) emit({ModelEventKind::Error, {}, "The model returned an empty answer."}, {});
            emit({ModelEventKind::End, {}, {}}, usage_);
        } else if (type == "error") {
            ended_ = true;
            emit({ModelEventKind::Error, {}, "The model service reported an error or overload."}, {});
            emit({ModelEventKind::End, {}, {}}, usage_);
        }
    }
    bool ended() const override { return ended_; }
private:
    void usage(const Json& value) {
        if (value.contains("input_tokens")) usage_.fresh = value.value("input_tokens", uint64_t{});
        if (value.contains("cache_read_input_tokens")) usage_.cached = value.value("cache_read_input_tokens", uint64_t{});
        if (value.contains("cache_creation_input_tokens")) usage_.written = value.value("cache_creation_input_tokens", uint64_t{});
        if (value.contains("output_tokens")) usage_.output = value.value("output_tokens", uint64_t{});
    }
    std::map<int, Json> blocks_;
    std::map<int, std::string> arguments_;
    ModelUsage usage_;
    bool ended_ = false, answered_ = false;
};

} // namespace

std::unique_ptr<Model> claude_model(ModelSettings settings, ModelRoute route) {
    settings.provider = "claude";
    return streaming_model(std::move(settings), std::move(route), [] { return std::make_unique<ClaudeStream>(); });
}

} // namespace dv::agents
