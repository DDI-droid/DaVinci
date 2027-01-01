#include "agent/agents.hpp"
#include "agent/model.hpp"

#include <algorithm>
#include <map>
#include <memory>
#include <set>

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
    }
    return uint8_t(Kind::Error);
}

bool snapshot(World& w, Id agent, const std::vector<history_chain::Entry>& entries, uint64_t basis, ModelRequest& request) {
    if (basis > entries.size()) return false;
    request.basis = basis;
    request.entries.assign(entries.begin(), entries.begin() + ptrdiff_t(basis));
    for (const auto& entry : request.entries) request.turn += input(entry.kind);
    if (basis == entries.size()) {
        if (const History* h = w.get<History>(agent)) request.history = h->head;
    } else if (basis) request.history = entries[size_t(basis)].previous;
    std::vector<Id> interactions;
    w.query<const Identity>().each([&](Id id, const Identity& identity) { if (identity.ipad) interactions.push_back(id); });
    for (Id id : interactions) {
        const auto spoken = conversation(w, id);
        if (!spoken) return false;
        const History* h = w.get<History>(id);
        request.conversations.push_back({id, h ? h->head : Hash128{}, uint64_t(spoken->size()), *spoken});
    }
    return true;
}

} // namespace

void loop(World& w, Id agent, const ModelFactory& factory) {
    if (!pull(w)) return;
    std::set<uint64_t> told;
    for (;;) {
        const auto entries = history(w, agent);
        if (!entries) {
            if (!wait(w, agent, 0.01)) return;
            continue;
        }
        std::map<uint64_t, bool> outstanding;
        for (const auto& entry : *entries) {
            if (entry.kind == uint8_t(Kind::Tool)) outstanding[entry.call] = true;
            if (entry.kind == uint8_t(Kind::Result)) outstanding[entry.call] = false;
        }
        bool unknown = false, sent = false;
        for (const auto& [call, open] : outstanding) if (open) {
            unknown = true;
            if (told.insert(call).second) {
                send(w, agent, {}, "previous tool outcome unknown", call, uint8_t(Kind::Result));
                sent = true;
            }
        }
        if (!unknown) break;
        if (sent) push(w);
        if (!wait(w, agent, 0.1)) return;
    }
    struct Active { uint64_t id, token; ModelRequest request; };
    std::vector<Active> active;
    std::unique_ptr<Model> model;
    Hash128 script_hash;
    uint64_t next_token = 0, seen = 0;
    bool initialized = false, bad_script = false;
    while (w.alive(agent)) {
        bool retry = false, pushed = false;
        const Identity* value = w.get<Identity>(agent);
        if (!value) return;
        const Identity config = *value;
        if (config.script != script_hash) {
            script_hash = config.script;
            model.reset();
            active.clear();
            bad_script = false;
        }
        if (script_hash && !model && !bad_script) {
            Payloads::For needed(w.payloads(), agent);
            if (const PayloadBytes* bytes = w.payloads().fetch(script_hash, w.step_number())) {
                if (factory) model = factory(*bytes);
                if (!model) { tell_author(w, "the model is unavailable"); bad_script = pushed = true; }
            } else retry = true;
        }
        const auto entries = history(w, agent);
        if (!entries) retry = true;
        else {
            uint64_t latest = 0, done = 0;
            for (size_t i = 0; i < entries->size(); ++i) {
                const auto& entry = (*entries)[i];
                if (input(entry.kind)) latest = i + 1;
                if (entry.kind == uint8_t(Kind::End)) done = std::max(done, entry.basis);
            }
            if (!initialized) {
                seen = done;
                for (const auto& entry : *entries) next_token = std::max(next_token, entry.call);
                initialized = true;
            }
            if (model && latest > seen) {
                for (const auto& call : active) model->cancel(call.id);
                const bool person_talking = talking(*entries);
                const uint8_t last = (*entries)[size_t(latest - 1)].kind;
                if (!person_talking || last == uint8_t(Kind::Words)) {
                    uint64_t basis = entries->size();
                    for (size_t i = size_t(latest); i < entries->size(); ++i)
                        if (!input((*entries)[i].kind) && (*entries)[i].kind != uint8_t(Kind::Heard)) { basis = (*entries)[i].basis; break; }
                    ModelRequest request;
                    if (snapshot(w, agent, *entries, basis, request)) {
                        seen = latest;
                        for (uint32_t i = 0; i < config.parallel; ++i) {
                            request.slot = i;
                            const uint64_t id = model->start(request);
                            if (id) active.push_back({id, ++next_token, request});
                        }
                    } else retry = true;
                }
            }
        }
        if (model) for (const ModelEvent& event : model->poll()) {
            const auto found = std::find_if(active.begin(), active.end(), [&](const Active& call) { return call.id == event.call; });
            if (found == active.end()) continue;
            const uint64_t token = found->token;
            if (event.piece.kind == ModelEventKind::End) {
                std::erase_if(active, [&](const Active& call) { return call.id == event.call; });
                if (std::any_of(active.begin(), active.end(), [&](const Active& call) { return call.request.basis == event.request.basis; })) continue;
            }
            Message out;
            out.from = agent;
            out.target = event.piece.target;
            out.text = w.payloads().put(event.piece.text.data(), event.piece.text.size(), w.step_number());
            out.call = event.piece.kind == ModelEventKind::Tool || event.piece.kind == ModelEventKind::Message ? ++next_token : token;
            out.basis = event.request.basis;
            out.slot = event.request.slot;
            out.index = event.index;
            out.kind = kind_of(event.piece.kind);
            w.send(agent, out);
            pushed = true;
        }
        if (pushed) push(w);
        if (!wait(w, agent, (model && model->active()) || retry ? 0.01 : kForever)) return;
    }
}

} // namespace dv::agents
