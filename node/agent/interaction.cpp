#include "agent/work.hpp"

#include <limits>
#include <utility>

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

bool parse_look(std::string_view text, Look& look) {
    const auto value = Json::parse(text.begin(), text.end(), nullptr, false);
    if (!only(value, {"named", "facts", "question", "waiting", "wrong"}) || value.size() != 5 ||
        !value["named"].is_array() || !value["facts"].is_array() || !value["waiting"].is_array() || !value["wrong"].is_array()) return false;
    const auto& q = value["question"];
    if (!only(q, {"lost", "text"}) || q.size() != 2 || !q["lost"].is_string() || !q["text"].is_string()) return false;
    Look result;
    result.lost = q["lost"].get<std::string>();
    result.question = q["text"].get<std::string>();
    if (result.lost != "nothing" && result.lost != "somebody's work" && result.lost != "wrong place or people" && result.lost != "they want to be asked") return false;
    const auto number = [](const Json& n, int64_t& out) {
        if (!n.is_number_integer()) return false;
        if (n.is_number_unsigned() && n.get<uint64_t>() > uint64_t(std::numeric_limits<int64_t>::max())) return false;
        out = n.get<int64_t>();
        return true;
    };
    for (const auto& row : value["named"]) {
        if (!only(row, {"name", "is"}) || row.size() != 2 || !row["name"].is_string() || !row["is"].is_string()) return false;
        result.named.push_back({row["name"].get<std::string>(), row["is"].get<std::string>()});
    }
    for (const auto& row : value["facts"]) {
        if (!only(row, {"n", "what", "quote", "other"}) || row.size() != 4 || !row.contains("n") ||
            !row.contains("what") || !row["what"].is_string() || !row.contains("quote") || !row["quote"].is_string() ||
            !row.contains("other") || !row["other"].is_string()) return false;
        FactReview fact;
        if (!number(row["n"], fact.n)) return false;
        fact.what = row["what"].get<std::string>();
        fact.quote = row["quote"].get<std::string>();
        fact.other = row["other"].get<std::string>();
        result.facts.push_back(std::move(fact));
    }
    for (const auto& row : value["waiting"]) {
        if (!only(row, {"n", "answer", "quote"}) || row.size() != 3 || !row.contains("n") ||
            !row.contains("answer") || !row["answer"].is_string() || !row.contains("quote") || !row["quote"].is_string()) return false;
        WaitingReview wait;
        if (!number(row["n"], wait.n)) return false;
        wait.answer = row["answer"].get<std::string>();
        wait.quote = row["quote"].get<std::string>();
        if (wait.answer != "yes" && wait.answer != "no" && wait.answer != "none") return false;
        result.waiting.push_back(std::move(wait));
    }
    for (const auto& row : value["wrong"]) {
        if (!only(row, {"n", "what"}) || row.size() != 2 || !row.contains("n") || !row.contains("what") || !row["what"].is_string()) return false;
        Wrong wrong;
        if (!number(row["n"], wrong.n)) return false;
        wrong.what = row["what"].get<std::string>();
        result.wrong.push_back(std::move(wrong));
    }
    look = std::move(result);
    return true;
}

std::string look_form() {
    const Json string = {{"type", "string"}}, integer = {{"type", "integer"}};
    const auto object = [](Json properties, Json required) {
        return Json{{"type", "object"}, {"additionalProperties", false}, {"properties", std::move(properties)}, {"required", std::move(required)}};
    };
    const auto array = [](Json item) { return Json{{"type", "array"}, {"items", std::move(item)}}; };
    const Json named = object({{"name", string}, {"is", string}}, Json::array({"name", "is"}));
    const Json fact = object({{"n", integer}, {"what", string}, {"quote", string}, {"other", string}}, Json::array({"n", "what", "quote", "other"}));
    const Json question = object({{"lost", {{"type", "string"}, {"enum", Json::array({"nothing", "somebody's work", "wrong place or people", "they want to be asked"})}}},
                                  {"text", string}}, Json::array({"lost", "text"}));
    const Json waiting = object({{"n", integer}, {"answer", {{"type", "string"}, {"enum", Json::array({"yes", "no", "none"})}}}, {"quote", string}},
                                Json::array({"n", "answer", "quote"}));
    const Json wrong = object({{"n", integer}, {"what", string}}, Json::array({"n", "what"}));
    return object({{"named", array(named)}, {"facts", array(fact)}, {"question", question}, {"waiting", array(waiting)}, {"wrong", array(wrong)}},
                  Json::array({"named", "facts", "question", "waiting", "wrong"})).dump();
}

std::vector<Wrong> supported_wrong(std::span<const Wrong> wrong, size_t facts, bool finished, bool question_open, bool fresh) {
    std::vector<Wrong> result;
    if (!fresh || question_open) return result;
    for (const Wrong& item : wrong)
        if ((item.n == 0 && finished) || (item.n > 0 && uint64_t(item.n) <= facts)) result.push_back(item);
    return result;
}

} // namespace dv::agents::work
