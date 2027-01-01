#include "agent/agents.hpp"

#include <algorithm>

#include "davinci/payloads.hpp"

namespace dv::agents {

bool send(World& w, Id target, Id from, std::string_view text, uint64_t call, uint8_t kind) {
    const Hash128 bytes = w.payloads().put(text.data(), text.size(), w.step_number());
    Message message;
    message.from = from;
    message.text = bytes;
    message.call = call;
    message.kind = kind;
    return w.send(target, message);
}

bool converse(World& w, Id interaction, std::string_view text, uint8_t speaker, bool final, bool is_talking) {
    if (speaker && !final) return true;
    Message message;
    message.text = w.payloads().put(text.data(), text.size(), w.step_number());
    message.kind = uint8_t(speaker ? Kind::Heard : final ? Kind::Said : Kind::Words);
    message.talking = is_talking;
    return w.send(interaction, message);
}

std::optional<std::vector<history_chain::Entry>> history(World& w, Id entity) {
    const History* value = w.get<History>(entity);
    const History snapshot = value ? *value : History{};
    std::vector<history_chain::Entry> entries;
    Payloads::For needed(w.payloads(), entity);
    Hash128 head = snapshot.head;
    for (uint64_t i = 0; i < snapshot.count; ++i) {
        const PayloadBytes* bytes = w.payloads().fetch(head, w.step_number());
        if (!bytes) return {};
        auto entry = history_chain::decode(*bytes);
        if (!entry) return {};
        head = entry->previous;
        entries.push_back(std::move(*entry));
    }
    if (head) return {};
    std::reverse(entries.begin(), entries.end());
    return entries;
}

std::optional<std::vector<history_chain::Entry>> conversation(World& w, Id entity) {
    auto entries = history(w, entity);
    if (!entries) return {};
    std::erase_if(*entries, [](const auto& entry) { return entry.kind != uint8_t(Kind::Said) && entry.kind != uint8_t(Kind::Heard); });
    return entries;
}

void install(World& w) {
    w.on<Message>("dv.agents.message", [](World& world, Id target, const Message& message) {
        const Identity* identity = world.get<Identity>(target);
        if (!identity) return;
        if ((message.kind == uint8_t(Kind::Words) || message.kind == uint8_t(Kind::Said) || message.kind == uint8_t(Kind::Heard)) && !identity->ipad) return;
        const PayloadBytes* body = world.payloads().get(message.text);
        if (!body) return world.report("agent message: its text is not here");
        const History* current = world.get<History>(target);
        History next = current ? *current : History{};
        if (message.kind == uint8_t(Kind::Words) || message.kind == uint8_t(Kind::Said)) {
            const Hash128 words = body->empty() ? Hash128{} : message.text;
            if (next.words != words) ++next.input;
            next.words = words;
            next.talking = message.talking;
            if (message.kind == uint8_t(Kind::Words)) {
                world.set(target, next);
                return;
            }
            next.words = {};
        } else if (message.kind == uint8_t(Kind::Message) || message.kind == uint8_t(Kind::Result)) {
            ++next.input;
        } else if (message.kind != uint8_t(Kind::Heard) && message.input != next.input) {
            return;
        }
        history_chain::Entry entry{next.head, message.from, message.call, message.kind, {}};
        if (!body->empty()) entry.text.assign(reinterpret_cast<const char*>(body->data()), body->size());
        const auto bytes = history_chain::encode(entry);
        next.head = world.payloads().put(bytes.data(), bytes.size(), world.step_number());
        ++next.count;
        if (message.kind == uint8_t(Kind::End)) next.answered = message.input;
        world.set(target, next);
        if (message.kind == uint8_t(Kind::Handoff) && message.target)
            send(world, message.target, target, entry.text, message.call);
    });
}

} // namespace dv::agents
