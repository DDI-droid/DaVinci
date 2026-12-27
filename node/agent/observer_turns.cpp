#include "agent/observer_turns.hpp"

#include <algorithm>
#include <cstring>

#include "agent/turn_commands.hpp"

namespace dv::code_process {

namespace {

// What one event adds to a round's call beside its bytes and behaviors, at most: its id, step and two counts.
constexpr size_t kEventOverhead = 32;
constexpr size_t kRoundOverhead = 16;

size_t wire_size(const HeardEvent& e) { return kEventOverhead + e.behaviors.size() * sizeof(uint64_t) + e.event.size(); }

std::string watch_name(TypeId t) { return "agent code's observers of type " + std::to_string(t); }

} // namespace

ObserverTurns::ObserverTurns(World& w, Host& host) : w_(w), host_(host) {}

ObserverTurns::~ObserverTurns() {
    for (TypeId t : watched_) w_.remove_observer(watch_name(t));
}

ObserverTurns::Observer* ObserverTurns::find(const std::string& name) {
    for (Observer& o : observers_)
        if (o.name == name) return &o;
    return nullptr;
}

uint64_t ObserverTurns::behavior(const std::string& name) const {
    for (const Observer& o : observers_)
        if (o.name == name) return o.behavior;
    return 0;
}

void ObserverTurns::add(const std::vector<ObserverEntry>& observers, uint16_t agent) {
    for (const ObserverEntry& e : observers) listen(e, agent);
    unwatch_unheard();
}

void ObserverTurns::listen(const ObserverEntry& e, uint16_t agent) {
    const TypeId t = register_agent_type(w_, e.event);
    if (t == kNoType) {
        std::erase_if(observers_, [&](const Observer& o) { return o.name == e.name; });
        host_.tell(agent, "observer " + e.name + ": its event type " + e.event.name + " cannot be on this board, so it hears nothing");
        return;
    }
    watch(t);
    if (Observer* o = find(e.name)) *o = Observer{e.name, e.behavior, agent, t, {}};
    else observers_.push_back(Observer{e.name, e.behavior, agent, t, {}});
}

void ObserverTurns::loaded(const std::vector<ObserverEntry>& observers) {
    std::erase_if(observers_, [&](const Observer& o) {
        return std::none_of(observers.begin(), observers.end(), [&](const ObserverEntry& e) { return e.name == o.name; });
    });
    const auto& agents = host_.session().observers;
    for (const ObserverEntry& e : observers) {
        const auto by = std::find_if(agents.begin(), agents.end(), [&](const auto& o) { return o.first == e.behavior; });
        listen(e, by == agents.end() ? uint16_t(0) : by->second);
    }
    unwatch_unheard();
}

void ObserverTurns::watch(TypeId t) {
    if (!watched_.insert(t).second) return;
    w_.observe(World::Hears::Event, t, watch_name(t), [this, t](World&, Id id, const void* event) { hear(t, id, event); }, {});
}

void ObserverTurns::unwatch_unheard() {
    for (auto it = watched_.begin(); it != watched_.end();) {
        if (std::any_of(observers_.begin(), observers_.end(), [&](const Observer& o) { return o.type == *it; })) {
            ++it;
            continue;
        }
        w_.remove_observer(watch_name(*it));
        it = watched_.erase(it);
    }
}

void ObserverTurns::hear(TypeId t, Id id, const void* event) {
    auto* p = static_cast<const std::byte*>(event);
    heard_.push_back({t, id, w_.event_step(), std::vector<std::byte>(p, p + w_.store().type(t).size)});
}

// What an agent's observers leave is written as that agent. Without a code process observers go on without agent code's.
void ObserverTurns::round() {
    if (heard_.empty()) return;
    const std::vector<Heard> heard = std::move(heard_);
    heard_.clear();
    std::vector<uint16_t> agents;
    for (const Observer& o : observers_)
        if (w_.author_enabled(o.agent) && std::find(agents.begin(), agents.end(), o.agent) == agents.end()) agents.push_back(o.agent);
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
    for (const Heard& h : heard) {
        HeardEvent e{h.id, h.step, {}, {}};
        for (const Observer& o : observers_)
            if (o.type == h.type && o.agent == agent && !host_.disabled(o.behavior)) e.behaviors.push_back(o.behavior);
        if (e.behaviors.empty()) continue;
        e.event = h.event;
        if (!call.events.empty() && bytes + wire_size(e) > host_.message().size()) {
            if (!turn(call)) return;
            call.events.clear();
            bytes = kRoundOverhead;
        }
        bytes += wire_size(e);
        call.events.push_back(std::move(e));
    }
    if (!call.events.empty()) turn(call);
}

// False when the turn ended the code process, so the rest of the round goes unheard.
bool ObserverTurns::turn(const ObserverRound& call) {
    std::vector<std::byte> body = encode(call);
    std::span<std::byte> message = host_.message();
    if (body.size() > message.size()) {
        host_.notice("an event bigger than a turn's message was not heard by agent code's observers");
        return true;
    }
    std::memcpy(message.data(), body.data(), body.size());
    if (host_.call(kRunObservers, body.size()) != Waited::Answered) return false;
    finish(call, host_.answer());
    return true;
}

// What the observers left is applied before the round's changes are collected; a failure is told once per observer.
void ObserverTurns::finish(const ObserverRound& call, std::span<const std::byte> answer) {
    ObserversOutcome out;
    if (!decode(answer, out)) {
        host_.notice("agent code's observers answered their turn with something unreadable");
        return;
    }
    CommandsApplied applied = apply_commands(w_, out.commands);
    if (!applied.error.empty()) host_.notice("agent code's observers' commands stopped at " + applied.error);
    for (Observer& o : observers_) {
        bool heard = std::any_of(call.events.begin(), call.events.end(), [&](const HeardEvent& e) {
            return std::find(e.behaviors.begin(), e.behaviors.end(), o.behavior) != e.behaviors.end();
        });
        if (!heard) continue;
        std::string error;
        for (const auto& [behavior, why] : out.errors)
            if (behavior == o.behavior) error = why;
        if (error == o.error) continue;
        o.error = error;
        if (!error.empty()) host_.tell(o.agent, "observer " + o.name + ": " + error);
    }
}

} // namespace dv::code_process
