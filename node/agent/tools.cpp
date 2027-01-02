#include "agent/tools.hpp"

#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "agent/agents.hpp"
#include "davinci/copy.hpp"
#include "davinci/payloads.hpp"

namespace dv::agents {
namespace {

struct Call { uint64_t number; std::string text; };

bool is_clang_call(const std::string& text) {
    const auto json = nlohmann::json::parse(text, nullptr, false);
    return json.is_object() && json.contains("name") && json["name"] == "clang_repl";
}

std::string dispatch(World& w, Id agent, const std::string& text) {
    const auto json = nlohmann::json::parse(text, nullptr, false);
    if (!json.is_object() || !json.contains("name") || !json["name"].is_string() ||
        !json.contains("arguments") || !json["arguments"].is_object())
        return "Invalid tool call: expected a name and an arguments object.";
    const std::string name = json["name"].get<std::string>();
    const auto& args = json["arguments"];
    if (name == "send" || name == "stop") {
        if (!args.contains("agent") || !args["agent"].is_number_unsigned())
            return "Provide a numeric agent ID.";
        if (name == "send" && (!args.contains("text") || !args["text"].is_string()))
            return "Invalid send: provide text.";
        const Id target{args["agent"].get<uint64_t>()};
        const Identity* identity = w.get<Identity>(target);
        if (!identity || identity->ipad || (w.parent(target) != agent && w.parent(agent) != target))
            return "No such related agent.";
        if (name == "stop") {
            if (!send(w, target, agent, "Stop.", 0, uint8_t(Kind::Stop))) return "Could not stop the agent.";
            return "Stop requested.";
        }
        if (!send(w, target, agent, args["text"].get<std::string>())) return "Could not send the message.";
        return "Message sent.";
    }
    return "Tool unavailable: " + name + ".";
}

} // namespace

void tools(World& w, Id agent, Id boundary) {
    if (!pull(w)) return;
    Id seen = boundary;
    while (w.alive(agent)) {
        const History* history = w.get<History>(agent);
        if (!history) {
            if (!wait(w, agent, kForever)) return;
            continue;
        }
        const Id last = history->last;
        std::vector<Call> calls;
        std::unordered_set<uint64_t> answered;
        bool complete = true, stopped = false;
        Payloads::For needed(w.payloads(), agent);
        for (Id id = last; id != seen;) {
            const Entry* entry = w.get<Entry>(id);
            if (!id || !entry) { complete = false; break; }
            if (entry->kind == uint8_t(Kind::Stop)) stopped = true;
            if (entry->kind == uint8_t(Kind::Result)) answered.insert(entry->call);
            if (!stopped && entry->kind == uint8_t(Kind::Tool)) {
                const PayloadBytes* bytes = w.payloads().fetch(entry->text, w.step_number());
                if (!bytes) { complete = false; break; }
                std::string text;
                if (!bytes->empty()) text.assign(reinterpret_cast<const char*>(bytes->data()), bytes->size());
                calls.push_back({entry->call, std::move(text)});
            }
            id = entry->previous;
        }
        bool sent = false;
        if (complete) {
            seen = last;
            for (auto it = calls.rbegin(); it != calls.rend(); ++it) {
                if (answered.contains(it->number) || is_clang_call(it->text)) continue;
                send(w, agent, {}, dispatch(w, agent, it->text), it->number, uint8_t(Kind::Result));
                sent = true;
            }
        }
        if (sent) push(w);
        if (!wait(w, agent, complete ? kForever : 0.01)) return;
    }
}

} // namespace dv::agents
