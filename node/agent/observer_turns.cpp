#include "agent/observer_turns.hpp"

#include <algorithm>
#include <cstring>
#include <iterator>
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

const ObserverTurns::Observer* ObserverTurns::named(const std::string& name) const {
    for (const auto& o : observers_)
        if (o->name == name) return o.get();
    return nullptr;
}

uint64_t ObserverTurns::behavior(const std::string& name) const {
    const Observer* o = named(name);
    return o ? o->behavior : 0;
}

void ObserverTurns::add(const std::vector<ObserverEntry>& observers, uint16_t agent) {
    forget_ended();
    for (const ObserverEntry& e : observers) {
        if (const Observer* had = named(e.name); had && had->agent != agent) {
            host_.tell(agent, "an observer named " + e.name + " already runs on the board: it is agent " + std::to_string(had->agent) +
                                  "'s. This one is not added; give it another name");
            continue;
        }
        if (gone(e.entity)) {
            host_.tell(agent, "observer " + e.name + ": its entity is not on the board, so it is not added");
            continue;
        }
        host_.allow(e.behavior);
        host_.keep_observer(e.behavior, agent);
        listen(e, agent);
    }
}

// One of an entity went with it, also when that entity is back under its own id since.
void ObserverTurns::forget_ended() {
    std::erase_if(observers_, [&](const auto& o) {
        if (gone(o->entity)) w_.remove_observer(board_name(o->name));
        return !w_.has_observer(board_name(o->name));
    });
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
    w_.observe(e.hears, t, board_name(e.name), [this, o](World&, Id id, const void* value) { hear(o, id, value); },
               {e.entity, e.existing, Author{kLocalDevice, agent}});
}

void ObserverTurns::remove(const std::string& name) {
    w_.remove_observer(board_name(name));
    std::erase_if(observers_, [&](const auto& o) { return o->name == name; });
}

// What the session already heard of isn't told again. A name it has more than once has its newest code last; one it doesn't keep was refused.
void ObserverTurns::loaded(const std::vector<ObserverEntry>& observers) {
    forget_ended();
    const auto& agents = host_.session().observers;
    const auto kept = [&](const ObserverEntry& e) { return std::find_if(agents.begin(), agents.end(), [&](const auto& o) { return o.first == e.behavior; }); };
    const auto names = [&](auto from, const std::string& name) {
        return std::any_of(from, observers.end(), [&](const ObserverEntry& e) { return e.name == name && kept(e) != agents.end(); });
    };
    const std::vector<std::shared_ptr<Observer>> had = observers_;
    for (const auto& o : had)
        if (!names(observers.begin(), o->name)) remove(o->name);
    for (auto e = observers.begin(); e != observers.end(); ++e) {
        const auto by = kept(*e);
        if (by == agents.end() || gone(e->entity) || names(std::next(e), e->name)) continue;
        ObserverEntry again = *e;
        again.existing = Existing::Skip;
        listen(again, by->second);
    }
}

// One whose code is off hears nothing, also not later.
void ObserverTurns::hear(const std::shared_ptr<Observer>& o, Id id, const void* value) {
    if (host_.disabled(o->behavior)) return;
    const auto* bytes = static_cast<const std::byte*>(value);
    const size_t size = o->hears == World::Hears::Added ? 0 : w_.store().type(o->type).size;
    heard_.push_back({o, {id, w_.event_step(), o->behavior, {bytes, bytes + size}}});
}

// By the time its turn comes: its author is off, it went with its entity, or the entity no longer has what changed.
bool ObserverTurns::too_late(const Heard& h) const {
    const Observer& o = *h.by;
    if (!w_.author_enabled(o.agent)) return true;
    return o.hears != World::Hears::Removed && (gone(o.entity) || (o.hears == World::Hears::Changed && !w_.store().has(h.event.id, o.type)));
}

// What an agent's observers leave is written as that agent. What can't be told while there is no code process waits for the next one.
void ObserverTurns::round() {
    if (heard_.empty() || !host_.attached()) return;
    const Author own = w_.author();
    w_.collect(own);
    while (!heard_.empty() && host_.attached()) {
        const Author author{kLocalDevice, heard_.front().by->agent};
        w_.set_author(author);
        turn(next(author.agent), author.agent);
        w_.collect(author);
    }
    w_.set_author(own);
}

// What an agent's observers are told in one turn: as much as fits its message, in order.
std::vector<ObserverTurns::Heard> ObserverTurns::next(uint16_t agent) {
    std::vector<Heard> told, rest;
    size_t bytes = kRoundOverhead;
    bool full = false;
    for (Heard& h : heard_) {
        const bool theirs = h.by->agent == agent;
        if (theirs && too_late(h)) continue;
        full = full || (theirs && !told.empty() && bytes + wire_size(h.event) > host_.message().size());
        if (theirs && !full) bytes += wire_size(h.event);
        (theirs && !full ? told : rest).push_back(std::move(h));
    }
    heard_ = std::move(rest);
    return told;
}

// When the code process ends in it, what comes after the one that ran then waits, except what is for code that is off now.
void ObserverTurns::turn(std::vector<Heard> told, uint16_t agent) {
    if (told.empty()) return;
    ObserverRound call;
    for (const Heard& h : told) call.events.push_back(h.event);
    std::vector<std::byte> body = encode(call);
    std::span<std::byte> message = host_.message();
    if (body.size() > message.size()) return host_.tell(agent, "an event bigger than a turn's message was not heard by agent code's observers");
    std::memcpy(message.data(), body.data(), body.size());
    if (host_.call(kRunObservers, body.size()) == Waited::Answered) return finish(call, agent, host_.answer());
    for (const auto& o : observers_)
        if (heard_by(call, o->behavior) && host_.disabled(o->behavior))
            host_.tell(agent, "observer " + o->name + ": its code crashed or ran past its deadline, so it is off");
    const auto left = told.begin() + ptrdiff_t(std::min(host_.begun(), told.size()));
    heard_.insert(heard_.begin(), std::make_move_iterator(left), std::make_move_iterator(told.end()));
    std::erase_if(heard_, [&](const Heard& h) { return host_.disabled(h.event.behavior); });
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
