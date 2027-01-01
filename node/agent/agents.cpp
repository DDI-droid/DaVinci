#include "agent/agents.hpp"
#include "agent/model.hpp"

#include <algorithm>
#include <map>

#include "davinci/payloads.hpp"

namespace dv::agents {

namespace {
std::optional<std::vector<history_chain::Entry>> read_chain(World& w, Id entity, History snapshot);

void pending(World& w, Id agent, uint64_t call, uint8_t kind) {
    const PendingTool* current = w.get<PendingTool>(agent);
    const PendingTool before = current ? *current : PendingTool{};
    const auto bytes = history_chain::encode({before.head, {}, call, kind, {}});
    const Hash128 head = w.payloads().put(bytes.data(), bytes.size(), w.step_number());
    w.set(agent, PendingTool{head, before.count + 1});
}
}

bool send(World& w, Id target, Id from, std::string_view text, uint64_t call, uint8_t kind) {
    const Hash128 bytes = w.payloads().put(text.data(), text.size(), w.step_number());
    return w.send(target, Message{from, bytes, call, kind});
}

bool converse(World& w, Id interaction, std::string_view text, uint8_t speaker, bool final, bool talking) {
    const Hash128 bytes = w.payloads().put(text.data(), text.size(), w.step_number());
    return w.send(interaction, ConversationEvent{bytes, speaker, uint8_t(final), uint8_t(talking)});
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
        if (message.from != target) {
            if (message.kind == 255 && world.has<PendingTool>(target)) pending(world, target, message.call, 1);
            world.remove<Receipts>(target);
            const InputVersion* version = world.get<InputVersion>(target);
            world.set(target, InputVersion{version ? version->value + 1 : 1});
        }
    });
    w.on<ConversationEvent>("dv.agents.conversation", [](World& world, Id target, const ConversationEvent& event) {
        const Identity* identity = world.get<Identity>(target);
        if (!identity || !identity->ipad) return;
        const Conversation* current = world.get<Conversation>(target);
        Conversation next = current ? *current : Conversation{};
        ++next.revision;
        next.talking = event.talking;
        world.remove<Receipts>(target);
        if (event.final) {
            const PayloadBytes* body = world.payloads().get(event.text);
            if (!body) return world.report("conversation: its text is not here");
            history_chain::Entry entry{next.head, {}, 0, event.speaker, {}};
            if (!body->empty()) entry.text.assign(reinterpret_cast<const char*>(body->data()), body->size());
            const auto bytes = history_chain::encode(entry);
            next.head = world.payloads().put(bytes.data(), bytes.size(), world.step_number());
            ++next.count;
        }
        world.set(target, next);
    });
    w.on<ModelStarted>("dv.agents.started", [](World& world, Id agent, const ModelStarted& started) {
        if (world.has<Identity>(agent)) world.set(agent, started);
    });
    w.on<RecoverTool>("dv.agents.recover_tool", [](World& world, Id agent, const RecoverTool&) {
        const PendingTool* pending = world.get<PendingTool>(agent);
        if (!pending) return;
        const auto entries = read_chain(world, agent, {pending->head, pending->count});
        if (!entries) return;
        std::map<uint64_t, bool> open;
        for (const auto& entry : *entries) open[entry.call] = entry.kind == 0;
        for (const auto& [call, unknown] : open)
            if (unknown) send(world, agent, {}, "previous tool outcome unknown", call, 255);
        world.remove<PendingTool>(agent);
    });
    w.on<ModelOutput>("dv.agents.output", [](World& world, Id agent, const ModelOutput& output) {
        if (!world.has<Identity>(agent)) return;
        world.set(agent, ModelProduced{output.messages, output.words, output.index});
        world.send(agent, CheckedOutput{output});
    });
    w.on<CheckedOutput>("dv.agents.checked_output", [](World& world, Id agent, const CheckedOutput& checked) {
        const ModelOutput& output = checked.output;
        if (!world.has<Identity>(agent)) return;
        const InputVersion* input = world.get<InputVersion>(agent);
        const Conversation* conversation = world.get<Conversation>(agent);
        const ModelConfig* config = world.get<ModelConfig>(agent);
        if (!config || config->script != output.script) return;
        if ((input ? input->value : 0) != output.messages || (conversation ? conversation->revision : 0) != output.words) return;
        if (conversation && conversation->talking) return;
        const uint8_t kind = output.kind;
        if (kind == uint8_t(ModelEventKind::End)) {
            world.set(agent, Completed{output.script, output.messages, output.words});
            return;
        }
        const auto prior = receipts(world, agent);
        if (!prior) return;
        const std::string key = std::to_string(output.script.lo) + ":" + std::to_string(output.script.hi) + ":" + std::to_string(output.messages) + ":" +
                                std::to_string(output.words) + ":" + std::to_string(output.slot) + ":" + std::to_string(output.index);
        if (std::any_of(prior->begin(), prior->end(), [&](const auto& entry) { return entry.text == key; })) return;
        const Receipts* current = world.get<Receipts>(agent);
        const Receipts before = current ? *current : Receipts{};
        const auto bytes = history_chain::encode({before.head, {}, output.call, kind, key});
        const Hash128 head = world.payloads().put(bytes.data(), bytes.size(), world.step_number());
        world.set(agent, Receipts{head, before.count + 1});
        if (kind == uint8_t(ModelEventKind::Tool)) pending(world, agent, output.call, 0);
        world.send(agent, Message{agent, output.text, output.call, kind});
        if (kind == uint8_t(ModelEventKind::Message) && output.target)
            world.send(output.target, Message{agent, output.text, output.call, kind});
    });
}

namespace {

std::optional<std::vector<history_chain::Entry>> read_chain(World& w, Id entity, History snapshot) {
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

} // namespace

std::optional<std::vector<history_chain::Entry>> history(World& w, Id entity) {
    const History* h = w.get<History>(entity);
    return read_chain(w, entity, h ? *h : History{});
}

std::optional<std::vector<history_chain::Entry>> conversation(World& w, Id entity) {
    const Conversation* c = w.get<Conversation>(entity);
    return read_chain(w, entity, c ? History{c->head, c->count} : History{});
}

std::optional<std::vector<history_chain::Entry>> receipts(World& w, Id entity) {
    const Receipts* r = w.get<Receipts>(entity);
    return read_chain(w, entity, r ? History{r->head, r->count} : History{});
}

} // namespace dv::agents
