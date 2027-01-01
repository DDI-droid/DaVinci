#include "agent/agents.hpp"
#include "agent/model.hpp"

#include <algorithm>
#include <map>
#include <memory>
#include <set>
#include <unordered_map>

#include "davinci/copy.hpp"
#include "davinci/payloads.hpp"

namespace dv::agents {

namespace {

struct Cache {
    Hash128 head;
    uint64_t count = 0, last_said = 0, max_call = 0;
    std::vector<history_chain::Entry> entries, spoken;

    bool update(World& w, Id id, const History& history) {
        if (head == history.head && count == history.count) return true;
        if (history.count < count) *this = {};
        std::vector<history_chain::Entry> added;
        Hash128 next = history.head;
        Payloads::For needed(w.payloads(), id);
        for (uint64_t i = count; i < history.count; ++i) {
            const PayloadBytes* bytes = w.payloads().fetch(next, w.step_number());
            if (!bytes) return false;
            auto entry = history_chain::decode(*bytes);
            if (!entry) return false;
            next = entry->previous;
            added.push_back(std::move(*entry));
        }
        if (next != head) { *this = {}; return false; }
        std::reverse(added.begin(), added.end());
        for (auto& entry : added) {
            ++count;
            max_call = std::max(max_call, entry.call);
            if (entry.kind == uint8_t(Kind::Said)) last_said = count;
            if (entry.kind == uint8_t(Kind::Said) || entry.kind == uint8_t(Kind::Heard)) spoken.push_back(entry);
            entries.push_back(std::move(entry));
        }
        head = history.head;
        return true;
    }
};

bool words(World& w, Id id, Hash128 hash, std::string& out) {
    if (!hash) return true;
    Payloads::For needed(w.payloads(), id);
    const PayloadBytes* bytes = w.payloads().fetch(hash, w.step_number());
    if (!bytes) return false;
    if (!bytes->empty()) out.assign(reinterpret_cast<const char*>(bytes->data()), bytes->size());
    return true;
}

bool snapshot(World& w, Id agent, const History& state, const Cache& own, std::unordered_map<uint64_t, Cache>& caches, ModelRequest& request) {
    request.input = state.input;
    request.history = state.head;
    request.entries = own.entries;
    if (!words(w, agent, state.words, request.words)) return false;
    std::vector<Id> interactions;
    w.query<const Identity>().each([&](Id id, const Identity& identity) { if (identity.ipad) interactions.push_back(id); });
    for (Id id : interactions) {
        const History* value = w.get<History>(id);
        const History h = value ? *value : History{};
        Cache& other = caches[id.v];
        if (!other.update(w, id, h)) return false;
        ConversationSnapshot conversation{id, h.head, other.spoken};
        conversation.talking = h.talking;
        if (!words(w, id, h.words, conversation.words)) return false;
        request.conversations.push_back(std::move(conversation));
    }
    return true;
}

uint8_t kind_of(ModelEventKind kind) {
    switch (kind) {
    case ModelEventKind::Text: return uint8_t(Kind::Answer);
    case ModelEventKind::Tool: return uint8_t(Kind::Tool);
    case ModelEventKind::Speech: return uint8_t(Kind::Speech);
    case ModelEventKind::Message: return uint8_t(Kind::Handoff);
    case ModelEventKind::Error: return uint8_t(Kind::Error);
    case ModelEventKind::End: return uint8_t(Kind::End);
    }
    return uint8_t(Kind::Error);
}

} // namespace

void loop(World& w, Id agent, const ModelFactory& factory) {
    if (!pull(w)) return;
    std::unordered_map<uint64_t, Cache> caches;
    Cache& own = caches[agent.v];
    std::set<uint64_t> outstanding, told;
    uint64_t recovery_count = 0, next_token = 0, seen = 0, observed_input = 0, partial_input = 0;
    bool scanned = false, recovered = false, initialized = false, bad_script = false;
    Hash128 script_hash, observed_words;
    std::unique_ptr<Model> model;
    struct Active { uint64_t id, token, input, said_at; bool partial; };
    struct Buffered { ModelEvent event; uint64_t token, said_at; bool partial; };
    std::vector<Active> active;
    std::vector<Buffered> buffered;
    while (w.alive(agent)) {
        bool retry = false, pushed = false;
        const Identity* value = w.get<Identity>(agent);
        if (!value) return;
        const Identity config = *value;
        const History* current = w.get<History>(agent);
        const History state = current ? *current : History{};
        if (!own.update(w, agent, state)) retry = true;
        else if (!recovered) {
            for (size_t i = size_t(recovery_count); i < own.entries.size(); ++i) {
                const auto& entry = own.entries[i];
                if (entry.kind == uint8_t(Kind::Tool)) outstanding.insert(entry.call);
                if (entry.kind == uint8_t(Kind::Result)) outstanding.erase(entry.call);
            }
            recovery_count = own.count;
            scanned = true;
            for (uint64_t call : outstanding) if (told.insert(call).second) {
                send(w, agent, {}, "previous tool outcome unknown", call, uint8_t(Kind::Result));
                pushed = true;
            }
            if (outstanding.empty()) { recovered = true; next_token = own.max_call; seen = state.answered; }
            else retry = true;
        }
        if (config.script != script_hash) {
            script_hash = config.script;
            model.reset();
            active.clear();
            buffered.clear();
            initialized = false;
            bad_script = false;
        }
        if (script_hash && !model && !bad_script) {
            Payloads::For needed(w.payloads(), agent);
            if (const PayloadBytes* bytes = w.payloads().fetch(script_hash, w.step_number())) {
                if (factory) model = factory(*bytes);
                if (!model) { tell_author(w, "the model is unavailable"); bad_script = pushed = true; }
            } else retry = true;
        }
        if (state.talking && state.words != observed_words) partial_input = state.input;
        observed_words = state.words;
        if (recovered && scanned && !retry && model) {
            if (!initialized) { seen = state.answered; observed_input = state.input; initialized = true; }
            if (state.input != observed_input) {
                for (const auto& call : active) if (call.input != state.input) model->cancel(call.id);
                std::erase_if(buffered, [&](const auto& piece) { return piece.event.request->input != state.input; });
                observed_input = state.input;
            }
            if (state.input != seen && state.input != state.answered && (!state.talking || partial_input == state.input)) {
                ModelRequest request;
                if (snapshot(w, agent, state, own, caches, request)) {
                    const uint64_t id = model->start(request);
                    if (id) {
                        seen = state.input;
                        active.push_back({id, ++next_token, state.input, own.last_said, bool(state.talking || state.words)});
                    }
                } else retry = true;
            }
            for (ModelEvent& event : model->poll()) {
                const auto found = std::find_if(active.begin(), active.end(), [&](const Active& call) { return call.id == event.call; });
                if (found == active.end()) continue;
                const Active call = *found;
                if (event.piece.kind == ModelEventKind::End) std::erase_if(active, [&](const Active& a) { return a.id == event.call; });
                if (call.input != state.input) continue;
                const uint64_t token = event.piece.kind == ModelEventKind::Tool || event.piece.kind == ModelEventKind::Message ? ++next_token : call.token;
                buffered.push_back({std::move(event), token, call.said_at, call.partial});
            }
            while (!buffered.empty()) {
                const Buffered& piece = buffered.front();
                const ModelEventKind kind = piece.event.piece.kind;
                const bool only_text = kind == ModelEventKind::Text || kind == ModelEventKind::Speech;
                if (state.talking || (piece.partial && own.last_said <= piece.said_at && !only_text)) break;
                Message out;
                out.from = agent;
                out.target = piece.event.piece.target;
                out.text = w.payloads().put(piece.event.piece.text.data(), piece.event.piece.text.size(), w.step_number());
                out.call = piece.token;
                out.input = piece.event.request->input;
                out.kind = kind_of(kind);
                w.send(agent, out);
                pushed = true;
                buffered.erase(buffered.begin());
            }
        }
        if (pushed) push(w);
        if (!wait(w, agent, (model && model->active()) || retry ? 0.01 : kForever)) return;
    }
}

} // namespace dv::agents
