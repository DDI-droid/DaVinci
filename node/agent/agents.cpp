#include "agent/agents.hpp"

#include <algorithm>

#include "davinci/payloads.hpp"

namespace dv::agents {

bool send(World& w, Id target, Id from, std::string_view text, uint64_t call, uint8_t kind) {
    Message message;
    message.from = from;
    message.text = w.payloads().put(text.data(), text.size(), w.step_number());
    message.call = call;
    message.kind = kind;
    return w.send(target, message);
}

bool converse(World& w, Id interaction, std::string_view text, uint8_t speaker, bool final, bool talking) {
    if (speaker && !final) return true;
    Message message;
    message.text = w.payloads().put(text.data(), text.size(), w.step_number());
    message.kind = uint8_t(speaker ? Kind::Heard : final ? Kind::Said : Kind::Words);
    message.talking = talking;
    return w.send(interaction, message);
}

std::optional<std::vector<Line>> history(World& w, Id entity) {
    const History* value = w.get<History>(entity);
    const History snapshot = value ? *value : History{};
    std::vector<Line> entries;
    Payloads::For needed(w.payloads(), entity);
    Id next = snapshot.last;
    for (uint64_t i = 0; i < snapshot.count; ++i) {
        const Entry* value = w.get<Entry>(next);
        if (!value) return {};
        const Entry entry = *value;
        const PayloadBytes* bytes = w.payloads().fetch(entry.text, w.step_number());
        if (!bytes) return {};
        Line line{entry.previous, entry.from, entry.call, entry.kind, {}};
        if (!bytes->empty()) line.text.assign(reinterpret_cast<const char*>(bytes->data()), bytes->size());
        entries.push_back(std::move(line));
        next = entry.previous;
    }
    if (next) return {};
    std::reverse(entries.begin(), entries.end());
    return entries;
}

std::optional<std::vector<Line>> conversation(World& w, Id entity) {
    auto entries = history(w, entity);
    if (!entries) return {};
    std::erase_if(*entries, [](const auto& entry) { return entry.kind != uint8_t(Kind::Said) && entry.kind != uint8_t(Kind::Heard); });
    return entries;
}

void install(World& w) {
    w.on<Message>("dv.agents.message", [](World& world, Id agent, const Message& message) {
        const Identity* identity = world.get<Identity>(agent);
        if (!identity) return;
        if ((message.kind == uint8_t(Kind::Words) || message.kind == uint8_t(Kind::Said) || message.kind == uint8_t(Kind::Heard)) && !identity->ipad) return;
        const PayloadBytes* body = world.payloads().get(message.text);
        if (!body) return world.report("agent message: its text is not here");
        const History* current = world.get<History>(agent);
        History next = current ? *current : History{};
        if (message.kind == uint8_t(Kind::Words) || message.kind == uint8_t(Kind::Said)) {
            const Hash128 words = body->empty() ? Hash128{} : message.text;
            if (next.words != words) ++next.input;
            next.words = words;
            next.talking = message.talking;
            if (message.kind == uint8_t(Kind::Words)) {
                world.set(agent, next);
                return;
            }
            next.words = {};
        } else if (message.kind == uint8_t(Kind::Message) || message.kind == uint8_t(Kind::Result)) {
            ++next.input;
        } else if (message.kind != uint8_t(Kind::Heard) && message.input != next.input) {
            return;
        }
        next.last = world.create(agent, Entry{next.last, message.from, message.call, message.text, message.kind});
        ++next.count;
        if (message.kind == uint8_t(Kind::End)) next.answered = message.input;
        world.set(agent, next);
        if (message.kind == uint8_t(Kind::Handoff) && message.target) {
            Message forwarded;
            forwarded.from = agent;
            forwarded.text = message.text;
            forwarded.call = message.call;
            world.send(message.target, forwarded);
        }
    });
}

} // namespace dv::agents
