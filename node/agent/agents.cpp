#include "agent/agents.hpp"

#include <algorithm>

#include "davinci/payloads.hpp"

namespace dv::agents {

bool send(World& w, Id target, Id from, std::string_view text, uint64_t call, uint8_t kind) {
    const Hash128 bytes = w.payloads().put(text.data(), text.size(), w.step_number());
    return w.send(target, Message{from, bytes, call, kind});
}

void install(World& w) {
    w.on<Message>("dv.agents.message", [](World& world, Id target, const Message& message) {
        if (!world.has<Identity>(target)) return;
        const PayloadBytes* body = world.payloads().get(message.text);
        if (!body) return world.report("agent message: its text is not here");
        const History* current = world.get<History>(target);
        const History before = current ? *current : History{};
        history_chain::Entry entry{before.head, message.from, message.call, message.kind, {}};
        if (!body->empty()) entry.text.assign(reinterpret_cast<const char*>(body->data()), body->size());
        const std::vector<std::byte> bytes = history_chain::encode(entry);
        const Hash128 head = world.payloads().put(bytes.data(), bytes.size(), world.step_number());
        world.set(target, History{head, before.count + 1});
    });
}

std::optional<std::vector<history_chain::Entry>> history(World& w, Id entity) {
    const History* h = w.get<History>(entity);
    if (!h) return std::vector<history_chain::Entry>{};
    const History snapshot = *h;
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

} // namespace dv::agents
