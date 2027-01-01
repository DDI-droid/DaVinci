#include "agent/agents.hpp"

#include <algorithm>
#include <deque>
#include <memory>
#include <set>
#include <unordered_map>

#include "davinci/copy.hpp"
#include "davinci/payloads.hpp"

namespace dv::agents {

namespace {

struct Cache {
    struct Pending { Entry entry; std::string text; bool ready = false; };
    Id last, target, next;
    uint64_t count = 0, target_count = 0, last_said = 0, max_call = 0;
    bool loading = false;
    std::vector<Line> entries, spoken;
    std::vector<Pending> pending;

    bool update(World& w, Id agent, const History& history) {
        if (!loading && last == history.last && count == history.count) return true;
        if (history.count < count) *this = {};
        if (!loading) {
            target = next = history.last;
            target_count = history.count;
            loading = true;
        }
        while (count + pending.size() < target_count) {
            const Entry* entry = w.get<Entry>(next);
            if (!entry) return false;
            pending.push_back({*entry});
            next = entry->previous;
        }
        if (next != last) { *this = {}; return false; }
        bool missing = false;
        Payloads::For needed(w.payloads(), agent);
        for (Pending& p : pending) if (!p.ready) {
            const PayloadBytes* bytes = w.payloads().fetch(p.entry.text, w.step_number());
            if (!bytes) { missing = true; continue; }
            if (!bytes->empty()) p.text.assign(reinterpret_cast<const char*>(bytes->data()), bytes->size());
            p.ready = true;
        }
        if (missing) return false;
        for (auto it = pending.rbegin(); it != pending.rend(); ++it) {
            const Entry& entry = it->entry;
            Line line{entry.previous, entry.from, entry.call, entry.kind, std::move(it->text)};
            ++count;
            max_call = std::max(max_call, entry.call);
            if (entry.kind == uint8_t(Kind::Said)) last_said = count;
            if (entry.kind == uint8_t(Kind::Said) || entry.kind == uint8_t(Kind::Heard)) spoken.push_back(line);
            entries.push_back(std::move(line));
        }
        last = target;
        pending.clear();
        loading = false;
        return last == history.last && count == history.count;
    }
};

bool words(World& w, Id agent, Hash128 hash, std::string& out) {
    if (!hash) return true;
    Payloads::For needed(w.payloads(), agent);
    const PayloadBytes* bytes = w.payloads().fetch(hash, w.step_number());
    if (!bytes) return false;
    if (!bytes->empty()) out.assign(reinterpret_cast<const char*>(bytes->data()), bytes->size());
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

struct AgentLoop {
    struct Active { uint64_t id, token, input, said_at; bool partial; };
    struct Buffered { ModelEvent event; uint64_t token, said_at; bool partial; };

    World& w;
    Id agent;
    const ModelFactory& factory;
    std::unordered_map<uint64_t, Cache> caches;
    Cache& own;
    Identity config;
    History state;
    std::set<uint64_t> outstanding, told;
    uint64_t recovery_count = 0, next_token = 0, seen = 0, observed_input = 0, partial_input = 0;
    bool recovered = false, initialized = false, bad_model = false, retry = false, pushed = false;
    Hash128 model_hash, observed_words;
    std::unique_ptr<Model> model;
    std::vector<Active> active;
    std::deque<Buffered> buffered;

    AgentLoop(World& world, Id entity, const ModelFactory& maker) : w(world), agent(entity), factory(maker), own(caches[entity.v]) {}

    bool take() {
        const Identity* value = w.get<Identity>(agent);
        if (!value) return false;
        config = *value;
        const History* current = w.get<History>(agent);
        state = current ? *current : History{};
        retry = !own.update(w, agent, state);
        if (state.talking && state.words != observed_words) partial_input = state.input;
        observed_words = state.words;
        return true;
    }

    void recover() {
        for (size_t i = size_t(recovery_count); i < own.entries.size(); ++i) {
            const Line& entry = own.entries[i];
            if (entry.kind == uint8_t(Kind::Tool)) outstanding.insert(entry.call);
            if (entry.kind == uint8_t(Kind::Result)) outstanding.erase(entry.call);
        }
        recovery_count = own.count;
        for (uint64_t call : outstanding) if (told.insert(call).second) {
            send(w, agent, {}, "previous tool outcome unknown", call, uint8_t(Kind::Result));
            pushed = true;
        }
        if (outstanding.empty()) { recovered = true; next_token = own.max_call; seen = state.answered; }
        else retry = true;
    }

    void configure() {
        if (config.model != model_hash) {
            model_hash = config.model;
            model.reset();
            active.clear();
            buffered.clear();
            initialized = false;
            bad_model = false;
        }
        if (!model_hash || model || bad_model) return;
        Payloads::For needed(w.payloads(), agent);
        if (const PayloadBytes* bytes = w.payloads().fetch(model_hash, w.step_number())) {
            if (factory) model = factory(*bytes);
            if (!model) { tell_author(w, "the model is unavailable"); bad_model = pushed = true; }
        } else retry = true;
    }

    bool snapshot(ModelRequest& request) {
        request.input = state.input;
        request.history = state.last;
        request.entries = own.entries;
        if (!words(w, agent, state.words, request.words)) return false;
        std::vector<Id> interactions;
        w.query<const Identity>().each([&](Id id, const Identity& identity) { if (identity.ipad) interactions.push_back(id); });
        for (Id id : interactions) {
            const History* value = w.get<History>(id);
            const History h = value ? *value : History{};
            Cache& other = caches[id.v];
            if (!other.update(w, id, h)) return false;
            ConversationSnapshot conversation{id, h.last, other.spoken};
            conversation.talking = h.talking;
            if (!words(w, id, h.words, conversation.words)) return false;
            request.conversations.push_back(std::move(conversation));
        }
        return true;
    }

    void start() {
        if (!initialized) { seen = state.answered; observed_input = state.input; initialized = true; }
        if (state.input != observed_input) {
            for (const auto& call : active) if (call.input != state.input) model->cancel(call.id);
            std::erase_if(buffered, [&](const auto& piece) { return piece.event.request->input != state.input; });
            observed_input = state.input;
        }
        if (state.input == seen || state.input == state.answered || (state.talking && partial_input != state.input)) return;
        ModelRequest request;
        if (!snapshot(request)) { retry = true; return; }
        const uint64_t id = model->start(request);
        if (!id) return;
        seen = state.input;
        active.push_back({id, ++next_token, state.input, own.last_said, bool(state.talking || state.words)});
    }

    void take_pieces() {
        for (ModelEvent& event : model->poll()) {
            const auto found = std::find_if(active.begin(), active.end(), [&](const Active& call) { return call.id == event.call; });
            if (found == active.end()) continue;
            const Active call = *found;
            if (event.piece.kind == ModelEventKind::End) std::erase_if(active, [&](const Active& a) { return a.id == event.call; });
            if (call.input != state.input) continue;
            const uint64_t token = event.piece.kind == ModelEventKind::Tool || event.piece.kind == ModelEventKind::Message ? ++next_token : call.token;
            buffered.push_back({std::move(event), token, call.said_at, call.partial});
        }
    }

    void hand_over() {
        while (!buffered.empty()) {
            const Buffered& piece = buffered.front();
            const ModelEventKind kind = piece.event.piece.kind;
            const bool only_text = kind == ModelEventKind::Text || kind == ModelEventKind::Speech;
            if (state.talking || (piece.partial && own.last_said <= piece.said_at && !only_text)) return;
            Message out;
            out.from = agent;
            out.target = piece.event.piece.target;
            out.text = w.payloads().put(piece.event.piece.text.data(), piece.event.piece.text.size(), w.step_number());
            out.call = piece.token;
            out.input = piece.event.request->input;
            out.kind = kind_of(kind);
            w.send(agent, out);
            pushed = true;
            buffered.pop_front();
        }
    }

    void run() {
        if (!pull(w)) return;
        while (w.alive(agent)) {
            retry = pushed = false;
            if (!take()) return;
            if (!retry && !recovered) recover();
            configure();
            if (state.talking && state.words != observed_words) partial_input = state.input;
            observed_words = state.words;
            if (recovered && !retry && model) { start(); take_pieces(); hand_over(); }
            if (pushed) push(w);
            if (!wait(w, agent, (model && model->active()) || retry ? 0.01 : kForever)) return;
        }
    }
};

} // namespace

void loop(World& w, Id agent, const ModelFactory& factory) { AgentLoop(w, agent, factory).run(); }

} // namespace dv::agents
