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
    if (!own) return false;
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
    Hash128 script_hash;
    std::unique_ptr<Model> model;
    std::vector<uint64_t> active;
    uint64_t seen_messages = 0, seen_words = 0;
    bool retry = false;
    while (w.alive(agent)) {
        const ModelConfig* value = w.get<ModelConfig>(agent);
        const ModelConfig config = value ? *value : ModelConfig{};
        if (config.script != script_hash) {
            script_hash = config.script;
            model.reset();
            active.clear();
            seen_messages = seen_words = 0;
        }
        if (script_hash && !model) {
            Payloads::For needed(w.payloads(), agent);
            if (const PayloadBytes* bytes = w.payloads().fetch(script_hash, w.step_number())) {
                ModelScript script;
                if (decode_script(*bytes, script)) model = played_model(std::move(script));
                else tell_author(w, "the played model script is invalid");
            }
        }
        const InputVersion* input = w.get<InputVersion>(agent);
        const Conversation* current = w.get<Conversation>(agent);
        const uint64_t messages = input ? input->value : 0;
        const uint64_t words = current ? current->revision : 0;
        const bool talking = current && current->talking;
        retry = false;
        if (model && (messages != seen_messages || words != seen_words)) {
            for (uint64_t id : active) model->cancel(id);
            if (!talking || words != seen_words) {
                ModelRequest request;
                if (snapshot(w, agent, messages, words, request)) {
                    seen_messages = messages;
                    seen_words = words;
                    for (uint32_t i = 0; i < config.parallel; ++i) {
                        const uint64_t id = model->start(request);
                        if (id) active.push_back(id);
                    }
                } else retry = true;
            }
        }
        bool pushed = false;
        if (model) for (const ModelEvent& event : model->poll()) {
            if (event.piece.kind == ModelEventKind::End) {
                std::erase(active, event.call);
                continue;
            }
            const Hash128 text = w.payloads().put(event.piece.text.data(), event.piece.text.size(), w.step_number());
            w.send(agent, ModelOutput{event.piece.target, text, script_hash, event.request.messages, event.request.words, event.call, uint8_t(event.piece.kind)});
            pushed = true;
        }
        if (pushed) push(w);
        if (!wait(w, agent, (model && model->active()) || retry ? 0.01 : kForever)) return;
    }
}

} // namespace dv::agents
