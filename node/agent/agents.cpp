#include "agent/agents.hpp"

#include <algorithm>

#include "davinci/payloads.hpp"

namespace dv::agents {

bool input(uint8_t kind) {
    return kind == uint8_t(Kind::Message) || kind == uint8_t(Kind::Words) || kind == uint8_t(Kind::Said) || kind == uint8_t(Kind::Result);
}

bool talking(const std::vector<history_chain::Entry>& entries) {
    for (auto it = entries.rbegin(); it != entries.rend(); ++it)
        if (it->kind == uint8_t(Kind::Words) || it->kind == uint8_t(Kind::Said)) return it->talking;
    return false;
}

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
        const History before = current ? *current : History{};
        if (!input(message.kind) && message.kind != uint8_t(Kind::Heard)) {
            const auto entries = history(world, target);
            if (!entries || message.basis > entries->size() || talking(*entries)) return;
            for (size_t i = size_t(message.basis); i < entries->size(); ++i) {
                const auto& entry = (*entries)[i];
                if (input(entry.kind)) return;
                if (entry.basis == message.basis && entry.slot == message.slot && entry.index == message.index && entry.kind == message.kind) return;
            }
        }
        history_chain::Entry entry{before.head, message.from, message.call, message.kind, {}};
        if (!body->empty()) entry.text.assign(reinterpret_cast<const char*>(body->data()), body->size());
        entry.basis = message.basis;
        entry.slot = message.slot;
        entry.index = message.index;
        entry.talking = message.talking;
        const auto bytes = history_chain::encode(entry);
        const Hash128 head = world.payloads().put(bytes.data(), bytes.size(), world.step_number());
        world.set(target, History{head, before.count + 1});
        if (message.kind == uint8_t(Kind::Handoff) && message.target)
            send(world, message.target, target, entry.text, message.call);
    });
}

} // namespace dv::agents
