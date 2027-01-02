#include "agent/work.hpp"

#include <nlohmann/json.hpp>

namespace dv::agents::work {
namespace {
using Json = nlohmann::json;

bool only(const Json& value, std::initializer_list<std::string_view> names) {
    if (!value.is_object()) return false;
    for (const auto& [key, unused] : value.items()) {
        (void)unused;
        bool found = false;
        for (const auto name : names) if (key == name) found = true;
        if (!found) return false;
    }
    return true;
}

bool strings(const Json& value, std::vector<std::string>& out) {
    if (!value.is_array()) return false;
    for (const auto& item : value) {
        if (!item.is_string()) return false;
        out.push_back(item.get<std::string>());
    }
    return true;
}
} // namespace

bool parse_turn(std::string_view text, bool news, Turn& turn) {
    const auto value = Json::parse(text.begin(), text.end(), nullptr, false);
    if (!only(value, news ? std::initializer_list<std::string_view>{"say", "send"} :
                           std::initializer_list<std::string_view>{"say", "send", "act", "remember", "drop", "stop"})) return false;
    if (!value.contains("say") || !value["say"].is_string() || !value.contains("send") || !value["send"].is_array()) return false;
    Turn result;
    result.say = value["say"].get<std::string>();
    for (const auto& item : value["send"]) {
        if (!only(item, {"work", "text"}) || !item.contains("work") || !item["work"].is_string() ||
            !item.contains("text") || !item["text"].is_string()) return false;
        result.send.push_back({item["work"].get<std::string>(), item["text"].get<std::string>()});
    }
    if (!news) {
        if (!value.contains("act") || !value["act"].is_array() || !value.contains("remember") ||
            !value.contains("drop") || !value.contains("stop")) return false;
        for (const auto& item : value["act"]) {
            if (!only(item, {"op", "id", "values"}) || !item.contains("op") || !item["op"].is_string() ||
                !item.contains("id") || !item["id"].is_string()) return false;
            const std::string op = item["op"].get<std::string>();
            if (op != "set" && op != "delete") return false;
            if ((op == "set" && !item.contains("values")) || (item.contains("values") && !item["values"].is_object())) return false;
            result.act.push_back({op, item["id"].get<std::string>(), item.contains("values") ? item["values"].dump() : ""});
        }
        if (!strings(value["remember"], result.remember) || !strings(value["drop"], result.drop) || !strings(value["stop"], result.stop)) return false;
    }
    turn = std::move(result);
    return true;
}

std::string interaction_form(bool news) {
    const Json string = {{"type", "string"}};
    const Json strings = {{"type", "array"}, {"items", string}};
    const Json send = {{"type", "array"}, {"items", {{"type", "object"}, {"additionalProperties", false},
        {"properties", {{"work", string}, {"text", string}}}, {"required", Json::array({"work", "text"})}}}};
    Json properties = {{"say", string}, {"send", send}};
    Json required = Json::array({"say", "send"});
    if (!news) {
        properties["act"] = {{"type", "array"}, {"items", {{"type", "object"}, {"additionalProperties", false},
            {"properties", {{"op", {{"type", "string"}, {"enum", Json::array({"set", "delete"})}}}, {"id", string}, {"values", {{"type", "object"}}}}},
            {"required", Json::array({"op", "id"})}}}};
        properties["remember"] = properties["drop"] = properties["stop"] = strings;
        for (const char* name : {"act", "remember", "drop", "stop"}) required.push_back(name);
    }
    return Json({{"type", "object"}, {"additionalProperties", false}, {"properties", properties}, {"required", required}}).dump();
}

} // namespace dv::agents::work
