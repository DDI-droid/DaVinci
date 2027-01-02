#include "agent/history.hpp"

#include <algorithm>
#include <deque>
#include <memory>
#include <set>
#include <unordered_map>

#include "davinci/bytes.hpp"
#include "davinci/copy.hpp"
#include "davinci/payloads.hpp"

namespace dv::agents {

namespace {

uint8_t kind_of(ModelEventKind kind) {
    switch (kind) {
    case ModelEventKind::Text: return uint8_t(Kind::Answer);
    case ModelEventKind::Tool: return uint8_t(Kind::Tool);
    case ModelEventKind::Speech: return uint8_t(Kind::Speech);
    case ModelEventKind::Message: return uint8_t(Kind::Handoff);
    case ModelEventKind::Error: return uint8_t(Kind::Error);
    case ModelEventKind::End: return uint8_t(Kind::End);
    case ModelEventKind::Reasoning: return uint8_t(Kind::Reasoning);
    }
    return uint8_t(Kind::Error);
}

struct AgentLoop {
    struct Active { uint64_t id, token, input, said_at; bool partial; };
    struct Buffered { ModelEvent event; uint64_t token, said_at; bool partial; };

    World& w;
    Id agent;
    const ModelFactory& factory;
    std::unordered_map<uint64_t, HistoryCache> caches;
    HistoryCache& own;
    Identity config;
    History state;
    std::set<uint64_t> outstanding, told;
    std::shared_ptr<const HistoryChunk> checked_tail;
    uint64_t next_token = 0, seen = 0, observed_input = 0, partial_input = 0, observed_stops = 0;
    bool recovered = false, answer_open = false, closing = false, initialized = false, stops_initialized = false, bad_model = false, retry = false, pushed = false;
    Hash128 model_hash, observed_words;
    std::unique_ptr<Model> model;
    std::shared_ptr<const ModelRequest> prepared;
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
        std::vector<const HistoryChunk*> chunks;
        auto chunk = own.tail;
        for (; chunk && chunk != checked_tail; chunk = chunk->previous) chunks.push_back(chunk.get());
        if (checked_tail && !chunk) {
            outstanding.clear();
            told.clear();
            answer_open = closing = recovered = false;
        }
        for (auto it = chunks.rbegin(); it != chunks.rend(); ++it) for (const Line& entry : (*it)->entries) {
            const auto kind = Kind(entry.kind);
            if (kind == Kind::Answer || kind == Kind::Reasoning || kind == Kind::Tool || kind == Kind::Speech || kind == Kind::Handoff) answer_open = true;
            if (kind == Kind::End || kind == Kind::Stop || kind == Kind::Error) { answer_open = false; closing = false; }
            if (kind == Kind::Tool) outstanding.insert(entry.call);
            if (kind == Kind::Result) { outstanding.erase(entry.call); told.erase(entry.call); }
        }
        checked_tail = own.tail;
        if (recovered) return;
        for (uint64_t call : outstanding) if (told.insert(call).second) {
            send(w, agent, {}, "Interrupted by a restart.", call, uint8_t(Kind::Result));
            pushed = true;
        }
        if (!outstanding.empty()) { retry = true; return; }
        if (answer_open) {
            if (!closing) {
                Message message;
                message.from = agent;
                constexpr std::string_view reason = "Interrupted by a restart.";
                message.text = w.payloads().put(reason.data(), reason.size(), w.step_number());
                message.input = state.input;
                message.kind = uint8_t(Kind::Error);
                w.send(agent, message);
                closing = pushed = true;
            }
            retry = true;
            return;
        }
        recovered = true;
        next_token = own.max_call;
        seen = state.answered;
    }

    void configure() {
        if (config.model != model_hash) {
            if (model && !config.replace_on_input && (!active.empty() || !outstanding.empty())) return;
            model_hash = config.model;
            model.reset();
            prepared.reset();
            active.clear();
            buffered.clear();
            initialized = false;
            bad_model = false;
        }
        if (model || bad_model) return;
        if (!model_hash) {
            if (factory) model = factory({});
            if (!model) bad_model = true;
            return;
        }
        Payloads::For needed(w.payloads(), agent);
        if (const PayloadBytes* bytes = w.payloads().fetch(model_hash, w.step_number())) {
            if (factory) model = factory(*bytes);
            if (!model) { tell_author(w, "the model is unavailable"); bad_model = pushed = true; }
        } else retry = true;
    }

    bool snapshot(ModelRequest& request) {
        request.input = state.input;
        request.history = state.last;
        request.tail = own.tail;
        if (!text_of(w, agent, state.words, request.words)) return false;
        std::vector<Id> interactions;
        w.query<const Identity>().each([&](Id id, const Identity& identity) { if (identity.ipad) interactions.push_back(id); });
        for (Id id : interactions) {
            const History* value = w.get<History>(id);
            const History h = value ? *value : History{};
            HistoryCache& other = caches[id.v];
            if (!other.update(w, id, h)) return false;
            ConversationSnapshot conversation{id, h.last};
            conversation.tail = other.spoken_tail;
            conversation.talking = h.talking;
            if (!text_of(w, id, h.words, conversation.words)) return false;
            request.conversations.push_back(std::move(conversation));
        }
        return true;
    }

    void start() {
        if (!initialized) { seen = state.answered; observed_input = state.input; initialized = true; }
        if (state.input != observed_input) {
            if (config.replace_on_input) {
                for (const auto& call : active) if (call.input != state.input) model->cancel(call.id);
                std::erase_if(active, [&](const auto& call) { return call.input != state.input; });
                std::erase_if(buffered, [&](const auto& piece) { return piece.event.request->input != state.input; });
            }
            observed_input = state.input;
        }
        if (state.stopped || state.input == seen || state.input == state.answered || (state.talking && partial_input != state.input)) return;
        if (!config.replace_on_input && (!active.empty() || !outstanding.empty())) return;
        if (config.replace_on_input && !outstanding.empty()) {
            for (uint64_t call : outstanding) if (told.insert(call).second) {
                send(w, agent, {}, "Still running.", call, uint8_t(Kind::Result));
                pushed = true;
            }
            retry = true;
            return;
        }
        if (!prepared || prepared->input != state.input || prepared->history != state.last) {
            auto request = std::make_shared<ModelRequest>();
            if (!snapshot(*request)) { retry = true; return; }
            prepared = std::move(request);
        }
        const uint64_t id = model->start(prepared);
        if (!id) { retry = true; return; }
        prepared.reset();
        seen = state.input;
        active.push_back({id, ++next_token, state.input, own.last_said, bool(state.talking || state.words)});
    }

    void take_pieces() {
        for (ModelEvent& event : model->poll()) {
            const auto found = std::find_if(active.begin(), active.end(), [&](const Active& call) { return call.id == event.call; });
            if (found == active.end()) continue;
            const Active call = *found;
            if (event.piece.kind == ModelEventKind::End) std::erase_if(active, [&](const Active& a) { return a.id == event.call; });
            if (config.replace_on_input && call.input != state.input) continue;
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
            const ProviderState& state = piece.event.piece.state;
            if (!state.provider.empty() || !state.data.empty()) {
                Writer encoded;
                encoded.str(state.provider);
                encoded.str(state.data);
                out.provider_state = w.payloads().put(encoded.buf().data(), encoded.buf().size(), w.step_number());
            }
            out.tokens_fresh = piece.event.usage.fresh;
            out.tokens_cached = piece.event.usage.cached;
            out.tokens_written = piece.event.usage.written;
            out.tokens_output = piece.event.usage.output;
            out.usage_available = piece.event.usage.available;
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
            if (!retry) recover();
            configure();
            if (!stops_initialized) { observed_stops = state.stops; stops_initialized = true; }
            if (state.stops != observed_stops) {
                observed_stops = state.stops;
                if (model) for (const auto& call : active) model->cancel(call.id);
                active.clear();
                buffered.clear();
                prepared.reset();
                seen = state.input;
                for (uint64_t call : outstanding) if (told.insert(call).second) {
                    send(w, agent, {}, "Interrupted.", call, uint8_t(Kind::Result));
                    pushed = true;
                }
            }
            if (recovered && !retry && model) { start(); take_pieces(); hand_over(); }
            if (pushed) push(w);
            if (!wait(w, agent, (model && model->active()) || retry ? 0.01 : kForever)) return;
        }
    }
};

} // namespace

void loop(World& w, Id agent, const ModelFactory& factory) { AgentLoop(w, agent, factory).run(); }

} // namespace dv::agents
