#include "agent/agents.hpp"
#include "agent/model.hpp"

#include <algorithm>
#include <memory>

#include "davinci/copy.hpp"
#include "davinci/payloads.hpp"

namespace dv::agents {

namespace {

bool snapshot(World& w, Id agent, uint64_t messages, uint64_t words, ModelRequest& request) {
    const auto own = history(w, agent);
    if (!own || !receipts(w, agent)) return false;
    request.messages = messages;
    request.words = words;
    if (const History* h = w.get<History>(agent)) request.history = h->head;
    request.entries = *own;
    std::vector<Id> interactions;
    w.query<const Conversation>().each([&](Id id, const Conversation&) { interactions.push_back(id); });
    for (Id id : interactions) {
        const Conversation* c = w.get<Conversation>(id);
        const auto entries = conversation(w, id);
        if (!c || !entries) return false;
        request.conversations.push_back({id, c->head, c->count, *entries});
    }
    return true;
}

} // namespace

void loop(World& w, Id agent) {
    if (!pull(w)) return;
    while (w.has<PendingTool>(agent)) {
        w.send(agent, RecoverTool{});
        push(w);
        if (!wait(w, agent, 0.1)) return;
    }
    struct Active { uint64_t id, token; ModelRequest request; };
    uint64_t next_token = 0;
    Hash128 script_hash;
    std::unique_ptr<Model> model;
    std::vector<Active> active;
    uint64_t seen_messages = 0, seen_words = 0;
    bool bad_script = false;
    while (w.alive(agent)) {
        bool retry = false, pushed = false;
        const ModelConfig* value = w.get<ModelConfig>(agent);
        const ModelConfig config = value ? *value : ModelConfig{};
        if (config.script != script_hash) {
            script_hash = config.script;
            model.reset();
            bad_script = false;
            active.clear();
            seen_messages = seen_words = 0;
            if (const Completed* done = w.get<Completed>(agent); done && done->script == script_hash) {
                seen_messages = done->messages;
                seen_words = done->words;
            }
        }
        if (script_hash && !model && !bad_script) {
            Payloads::For needed(w.payloads(), agent);
            if (const PayloadBytes* bytes = w.payloads().fetch(script_hash, w.step_number())) {
                ModelScript script;
                if (decode_script(*bytes, script)) model = played_model(std::move(script));
                else {
                    tell_author(w, "the played model script is invalid");
                    bad_script = pushed = true;
                }
            } else retry = true;
        }
        const InputVersion* input = w.get<InputVersion>(agent);
        const Conversation* current = w.get<Conversation>(agent);
        const uint64_t messages = input ? input->value : 0;
        const uint64_t words = current ? current->revision : 0;
        const bool talking = current && current->talking;
        if (model && (messages != seen_messages || words != seen_words)) {
            for (const Active& call : active) model->cancel(call.id);
            if (!talking || words != seen_words) {
                ModelRequest request;
                if (snapshot(w, agent, messages, words, request)) {
                    seen_messages = messages;
                    seen_words = words;
                    for (uint32_t i = 0; i < config.parallel; ++i) {
                        request.slot = i;
                        const uint64_t id = model->start(request);
                        if (id) {
                            active.push_back({id, ++next_token, request});
                            const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
                            w.send(agent, ModelStarted{uint64_t(ns), messages, words, i, uint32_t(request.conversations.size())});
                            pushed = true;
                        }
                    }
                } else retry = true;
            }
        }
        if (model) {
            const ModelGate* gate = w.get<ModelGate>(agent);
            model->release(gate ? gate->value : 0);
        }
        if (model) for (const ModelEvent& event : model->poll()) {
            const auto found = std::find_if(active.begin(), active.end(), [&](const Active& call) { return call.id == event.call; });
            if (found == active.end()) continue;
            const uint64_t token = found->token;
            if (event.piece.kind == ModelEventKind::End) {
                std::erase_if(active, [&](const Active& call) { return call.id == event.call; });
                const bool remains = std::any_of(active.begin(), active.end(), [&](const Active& call) {
                    return call.request.messages == event.request.messages && call.request.words == event.request.words;
                });
                if (remains) continue;
            }
            const Hash128 text = w.payloads().put(event.piece.text.data(), event.piece.text.size(), w.step_number());
            w.send(agent, ModelOutput{event.piece.target, text, script_hash, event.request.messages, event.request.words,
                                     token, event.request.slot, event.index, uint8_t(event.piece.kind)});
            pushed = true;
        }
        if (pushed) push(w);
        if (!wait(w, agent, (model && model->active()) || retry ? 0.01 : kForever)) return;
    }
}

} // namespace dv::agents
