#include "agent/model_transport.hpp"

#include <unordered_map>
#include <utility>

#include "agent/agents.hpp"

namespace dv::agents {
namespace {

class OpenAIStream final : public ModelStream {
public:
    Json request(const ModelRequest& request, const ModelSettings& settings) override {
        Json result = {{"model", settings.model}, {"stream", true}, {"store", false}, {"input", Json::array()},
            {"include", Json::array({"reasoning.encrypted_content"})}};
        if (!settings.effort.empty()) result["reasoning"] = {{"effort", settings.effort}};
        if (!settings.instructions.empty()) result["instructions"] = settings.instructions;
        if (!settings.form_json.empty()) result["text"]["format"] = {{"type", "json_schema"}, {"name", "answer"}, {"strict", true}, {"schema", Json::parse(settings.form_json)}};
        if (!settings.tools_json.empty()) {
            const Json tools = Json::parse(settings.tools_json);
            if (!tools.is_array()) throw std::invalid_argument("tools must be an array");
            result["tools"] = Json::array();
            for (const auto& tool : tools) result["tools"].push_back({{"type", "function"}, {"name", tool.at("name")},
                {"description", tool.value("description", std::string{})}, {"parameters", tool.at("input_schema")}, {"strict", false}});
        }
        Json& input = result["input"];
        auto text = [&](const char* role, const std::string& value) {
            if (!value.empty()) input.push_back({{"role", role}, {"content", Json::array({{{"type", role == std::string("assistant") ? "output_text" : "input_text"}, {"text", value}}})}});
        };
        std::unordered_map<uint64_t, std::string> calls;
        auto add = [&](const Line& line) {
            const auto kind = Kind(line.kind);
            if (kind == Kind::Reasoning || kind == Kind::Tool) {
                if (line.state.provider != "openai" || line.state.data.empty()) return;
                Json item = Json::parse(line.state.data);
                if (kind == Kind::Tool) calls[line.call] = item.value("call_id", std::string{});
                input.push_back(std::move(item));
                return;
            }
            if (kind == Kind::Result) {
                auto found = calls.find(line.call);
                if (found != calls.end()) {
                    input.push_back({{"type", "function_call_output"}, {"call_id", found->second}, {"output", line.text}});
                    calls.erase(found);
                }
                return;
            }
            if (kind != Kind::Message && kind != Kind::Said && kind != Kind::Heard && kind != Kind::Answer && kind != Kind::Error) return;
            const char* role = kind == Kind::Heard || kind == Kind::Answer ? "assistant" : "user";
            if (line.pictures.empty()) { text(role, line.text); return; }
            Json content = Json::array();
            if (!line.text.empty()) content.push_back({{"type", "input_text"}, {"text", line.text}});
            for (const auto& picture : line.pictures) content.push_back({{"type", "input_image"},
                {"image_url", "data:" + picture.media_type + ";base64," + base64(picture.bytes)}});
            input.push_back({{"role", "user"}, {"content", std::move(content)}});
        };
        ordered_lines(lines(request), add);
        for (const auto& conversation : request.conversations) {
            ordered_lines(lines(conversation), add);
            text("user", conversation.words);
        }
        text("user", request.words);
        return result;
    }
    void event(const Json& event, const Emit& emit) override {
        const std::string type = event.value("type", std::string{});
        if (type == "response.output_text.delta") {
            const std::string text = event.value("delta", std::string{});
            answered_ = answered_ || !text.empty();
            emit({ModelEventKind::Text, {}, text}, {});
        } else if (type == "response.output_item.done") {
            const Json& item = event.at("item");
            const std::string kind = item.value("type", std::string{});
            if (kind == "reasoning") emit({ModelEventKind::Reasoning, {}, {}, {"openai", item.dump()}}, {});
            else if (kind == "function_call") {
                const Json tool = {{"name", item.value("name", std::string{})}, {"arguments", Json::parse(item.value("arguments", std::string("{}")))}};
                answered_ = true;
                emit({ModelEventKind::Tool, {}, tool.dump(), {"openai", item.dump()}}, {});
            }
        } else if (type == "response.completed") {
            if (event.contains("response") && event["response"].contains("usage") && event["response"]["usage"].is_object()) {
                const Json& usage = event["response"]["usage"];
                const uint64_t total = usage.value("input_tokens", uint64_t{});
                if (usage.contains("input_tokens_details") && usage["input_tokens_details"].is_object()) {
                    usage_.cached = usage["input_tokens_details"].value("cached_tokens", uint64_t{});
                    usage_.written = usage["input_tokens_details"].value("cache_write_tokens", uint64_t{});
                }
                const uint64_t other = usage_.cached + usage_.written;
                usage_.fresh = total >= other ? total - other : 0;
                usage_.output = usage.value("output_tokens", uint64_t{});
                usage_.available = true;
            }
            ended_ = true;
            if (!answered_) emit({ModelEventKind::Error, {}, "The model returned an empty answer."}, {});
            emit({ModelEventKind::End, {}, {}}, usage_);
        } else if (type == "response.failed" || type == "response.incomplete" || type == "error") {
            ended_ = true;
            emit({ModelEventKind::Error, {}, "The model service reported an error or overload."}, {});
            emit({ModelEventKind::End, {}, {}}, usage_);
        }
    }
    bool ended() const override { return ended_; }
private:
    ModelUsage usage_;
    bool ended_ = false, answered_ = false;
};

} // namespace

std::unique_ptr<Model> openai_model(ModelSettings settings, ModelRoute route) {
    settings.provider = "openai";
    return streaming_model(std::move(settings), std::move(route), [] { return std::make_unique<OpenAIStream>(); });
}

} // namespace dv::agents
