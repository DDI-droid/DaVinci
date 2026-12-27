#include "agent/observer_turns.hpp"

#include <algorithm>
#include <cstring>
#include <utility>

#include "agent/turn_commands.hpp"

namespace dv::code_process {

namespace {

// What one event adds to a round's call beside its bytes, at most: its id, step, behavior and a count.
constexpr size_t kEventOverhead = 32;
constexpr size_t kRoundOverhead = 16;

size_t wire_size(const HeardEvent& e) { return kEventOverhead + e.event.size(); }

// The board's observer for one of agent code's.
std::string board_name(const std::string& name) { return "agent code's observer " + name; }

bool heard_by(const ObserverRound& round, uint64_t behavior) {
    return std::any_of(round.events.begin(), round.events.end(), [&](const HeardEvent& e) { return e.behavior == behavior; });
}

} // namespace

ObserverTurns::ObserverTurns(World& w, Host& host) : w_(w), host_(host) {}

ObserverTurns::~ObserverTurns() {
    for (const auto& o : observers_) w_.remove_observer(board_name(o->name));
}

uint64_t ObserverTurns::behavior(const std::string& name) const {
    for (const auto& o : observers_)
        if (o->name == name) return o->behavior;
    return 0;
}

void ObserverTurns::add(const std::vector<ObserverEntry>& observers, uint16_t agent) {
    std::erase_if(observers_, [&](const auto& o) { return gone(o->entity); });
    for (const ObserverEntry& e : observers) {
        if (gone(e.entity)) {
            host_.tell(agent, "observer " + e.name + ": its entity is not on the board, so it is not added");
            continue;
        }
        host_.allow(e.behavior);
        listen(e, agent);
    }
}

void ObserverTurns::listen(const ObserverEntry& e, uint16_t agent) {
    const TypeId t = register_agent_type(w_, e.type);
    if (t == kNoType) {
        remove(e.name);
        host_.tell(agent, "observer " + e.name + ": its type " + e.type.name + " cannot be on this board, so it hears nothing");
        return;
    }
    const Observer next{e.name, e.behavior, agent, e.hears, t, e.entity, {}};
    const auto same = std::find_if(observers_.begin(), observers_.end(), [&](const auto& o) {
        return o->name == e.name && o->agent == agent && o->hears == e.hears && o->type == t && o->entity == e.entity;
    });
    // One that hears the same keeps its place and misses nothing.
    if (same != observers_.end() && e.existing == Existing::Skip) {
        **same = next;
        return;
    }
    remove(e.name);
    const auto o = observers_.emplace_back(std::make_shared<Observer>(next));
    w_.observe(e.hears, t, board_name(e.name), [this, o](World&, Id id, const void* value) { hear(*o, id, value); },
               {e.entity, e.existing, Author{kLocalDevice, agent}});
}

void ObserverTurns::remove(const std::string& name) {
    w_.remove_observer(board_name(name));
    std::erase_if(observers_, [&](const auto& o) { return o->name == name; });
}

// What the session already heard of isn't told again. A name it has more than once has its newest code last.
void ObserverTurns::loaded(const std::vector<ObserverEntry>& observers) {
    const auto names = [&](auto from, const std::string& name) {
        return std::any_of(from, observers.end(), [&](const ObserverEntry& e) { return e.name == name; });
    };
    const std::vector<std::shared_ptr<Observer>> had = observers_;
    for (const auto& o : had)
        if (!names(observers.begin(), o->name)) remove(o->name);
    const auto& agents = host_.session().observers;
    for (auto e = observers.begin(); e != observers.end(); ++e) {
        if (gone(e->entity) || names(std::next(e), e->name)) continue;
        const auto by = std::find_if(agents.begin(), agents.end(), [&](const auto& o) { return o.first == e->behavior; });
        ObserverEntry again = *e;
        again.existing = Existing::Skip;
        listen(again, by == agents.end() ? uint16_t(0) : by->second);
    }
}

void ObserverTurns::hear(const Observer& o, Id id, const void* value) {
    const auto* bytes = static_cast<const std::byte*>(value);
    const size_t size = o.hears == World::Hears::Added ? 0 : w_.store().type(o.type).size;
    heard_.push_back({o.agent, {id, w_.event_step(), o.behavior, {bytes, bytes + size}}});
}

// What an agent's observers leave is written as that agent. Without a code process observers go on without agent code's.
void ObserverTurns::round() {
    if (heard_.empty()) return;
    const std::vector<Heard> heard = std::exchange(heard_, {});
    std::vector<uint16_t> agents;
    for (const Heard& h : heard)
        if (std::find(agents.begin(), agents.end(), h.agent) == agents.end()) agents.push_back(h.agent);
    const Author own = w_.author();
    w_.collect(own);
    for (uint16_t agent : agents) {
        if (!host_.attached()) break;
        const Author author{kLocalDevice, agent};
        w_.set_author(author);
        tell(heard, agent);
        w_.collect(author);
    }
    w_.set_author(own);
}

// A round too big for one message goes in several.
void ObserverTurns::tell(const std::vector<Heard>& heard, uint16_t agent) {
    ObserverRound call;
    size_t bytes = kRoundOverhead;
    for (const auto& [by, e] : heard) {
        if (by != agent || host_.disabled(e.behavior)) continue;
        if (!call.events.empty() && bytes + wire_size(e) > host_.message().size()) {
            if (!turn(call, agent)) return;
            call.events.clear();
            bytes = kRoundOverhead;
        }
        bytes += wire_size(e);
        call.events.push_back(e);
    }
    if (!call.events.empty()) turn(call, agent);
}

// False when the turn ended the code process, so the rest of the round goes unheard.
bool ObserverTurns::turn(const ObserverRound& call, uint16_t agent) {
    std::vector<std::byte> body = encode(call);
    std::span<std::byte> message = host_.message();
    if (body.size() > message.size()) {
        host_.tell(agent, "an event bigger than a turn's message was not heard by agent code's observers");
        return true;
    }
    std::memcpy(message.data(), body.data(), body.size());
    if (host_.call(kRunObservers, body.size()) == Waited::Answered) {
        finish(call, agent, host_.answer());
        return true;
    }
    for (const auto& o : observers_)
        if (heard_by(call, o->behavior) && host_.disabled(o->behavior))
            host_.tell(agent, "observer " + o->name + ": its code crashed or ran past its deadline, so it is off");
    return false;
}

// What the observers left is applied before the round's changes are collected; a failure is told once per observer.
void ObserverTurns::finish(const ObserverRound& call, uint16_t agent, std::span<const std::byte> answer) {
    ObserversOutcome out;
    if (!decode(answer, out)) {
        host_.tell(agent, "agent code's observers answered their turn with something unreadable");
        return;
    }
    CommandsApplied applied = apply_commands(w_, out.commands);
    if (!applied.error.empty()) host_.tell(agent, "agent code's observers' commands stopped at " + applied.error);
    for (const auto& o : observers_) {
        if (!heard_by(call, o->behavior)) continue;
        std::string error;
        for (const auto& [behavior, why] : out.errors)
            if (behavior == o->behavior) error = why;
        if (error == o->error) continue;
        o->error = error;
        if (!error.empty()) host_.tell(agent, "observer " + o->name + ": " + error);
    }
}

} // namespace dv::code_process
