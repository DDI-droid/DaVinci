#include "agent/observer_turns.hpp"

#include <algorithm>
#include <cstring>
#include <iterator>
#include <set>
#include <utility>

#include "agent/turn_commands.hpp"

namespace dv::code_process {

namespace {

// What one event adds to a round's call beside its bytes, at most: its id, step, behavior and a count.
constexpr size_t kEventOverhead = 32;
constexpr size_t kRoundOverhead = 16;

size_t wire_size(const HeardEvent& e) { return kEventOverhead + e.event.size(); }

bool heard_by(const ObserverRound& round, uint64_t behavior) {
    return std::any_of(round.events.begin(), round.events.end(), [&](const HeardEvent& e) { return e.behavior == behavior; });
}

} // namespace

ObserverTurns::ObserverTurns(World& w, Host& host, Telling& telling, bool direct) : w_(w), host_(host), telling_(telling), direct_(direct) {}

ObserverTurns::~ObserverTurns() {
    for (const auto& o : observers_) w_.remove_observer(board_name(o->entry.name), direct_);
}

const ObserverTurns::Observer* ObserverTurns::named(const std::string& name) const {
    for (const auto& o : observers_)
        if (o->entry.name == name) return o.get();
    return nullptr;
}

uint64_t ObserverTurns::behavior(const std::string& name) const {
    const Observer* o = named(name);
    return o ? o->entry.behavior : 0;
}

std::vector<std::string> ObserverTurns::names() const {
    std::vector<std::string> names;
    for (const auto& o : observers_)
        if (!ended(*o)) names.push_back(o->entry.name);
    return names;
}

// What the session already heard of isn't told again.
std::vector<KeptObserver> ObserverTurns::kept() const {
    std::vector<KeptObserver> out;
    for (const auto& o : observers_) {
        if (ended(*o)) continue;
        out.push_back({o->entry, o->agent});
        out.back().entry.existing = Existing::Skip;
    }
    return out;
}

void ObserverTurns::open(const std::vector<KeptObserver>& kept) {
    for (const KeptObserver& k : kept) {
        const ProblemsTo told(w_, [&](const std::string& why) { host_.tell(k.agent, why); });
        if (!gone(k.entry.entity)) listen(k.entry, k.agent);
    }
}

void ObserverTurns::add(const std::vector<ObserverEntry>& observers, uint16_t agent) {
    forget_ended();
    for (const ObserverEntry& e : observers) {
        if (e.machine) continue;
        const Observer* had = named(e.name);
        if (e.removed) take_away(e.name);
        else if (e.name.empty()) refuse("an observer of agents' code needs a name, by which it is replaced and removed, so this one is not added");
        else if (!direct_ && davincis(e.name)) refuse("an observer named " + e.name + " is in the library: it is DaVinci's own. This one is not added; give it another name");
        else if (had && had->agent != agent)
            refuse("an observer named " + e.name + " already runs on the board: it is agent " + std::to_string(had->agent) + "'s. This one is not added; give it another name");
        else if (!e.behavior) refuse("observer " + e.name + " is not added: its code is no function that a snippet defines");
        else if (gone(e.entity)) refuse("observer " + e.name + ": its entity is not on the board, so it is not added");
        else {
            host_.allow(e.behavior);
            listen(e, agent);
        }
    }
}

void ObserverTurns::refuse(const std::string& why) { w_.report("%s", why.c_str()); }

// One of an entity went with it, also when that entity is back under its own id since.
bool ObserverTurns::ended(const Observer& o) const { return gone(o.entry.entity) || !w_.has_observer(board_name(o.entry.name)); }

void ObserverTurns::forget_ended() {
    std::erase_if(observers_, [&](const auto& o) {
        if (!ended(*o)) return false;
        w_.remove_observer(board_name(o->entry.name), direct_);
        return true;
    });
}

// Also one that is stopped.
bool ObserverTurns::davincis(const std::string& name) const {
    const std::vector<World::LibraryInfo> library = w_.library();
    return std::any_of(library.begin(), library.end(), [&](const World::LibraryInfo& o) { return o.observer && o.name == name; });
}

// An agent's own by this name, or else DaVinci's, which stays in its library.
void ObserverTurns::take_away(const std::string& name) {
    if (behavior(name)) remove(name);
    else if (w_.has_observer(name)) w_.stop_observer(name);
    else refuse("there is no observer named " + name + " to remove");
}

void ObserverTurns::listen(const ObserverEntry& e, uint16_t agent) {
    // What is refused to new code is new too.
    wrong_.erase(agent);
    const TypeId t = bring_type(w_, e.type);
    if (t == kNoType) {
        remove(e.name);
        refuse("observer " + e.name + ": its type " + e.type.name + " cannot be on this board, so it hears nothing");
        return;
    }
    const Observer next{e, agent, t};
    const auto same = std::find_if(observers_.begin(), observers_.end(), [&](const auto& o) {
        return o->entry.name == e.name && o->agent == agent && o->entry.hears == e.hears && o->type == t && o->entry.entity == e.entity;
    });
    // One that hears the same keeps its place and misses nothing.
    if (same != observers_.end() && e.existing == Existing::Skip) {
        **same = next;
        return;
    }
    remove(e.name);
    watch(observers_.emplace_back(std::make_shared<Observer>(next)), e.existing);
}

void ObserverTurns::watch(const std::shared_ptr<Observer>& o, Existing existing) {
    w_.observe(o->entry.hears, o->type, board_name(o->entry.name), [this, o](World&, Id id, const void* value) { hear(o, id, value); },
               {.entity = o->entry.entity, .existing = existing, .author = Author{kLocalDevice, o->agent}, .agents = true});
}

// What the change itself did isn't told: the values are the ones there were.
void ObserverTurns::follow_types(const std::vector<TypeDesc>& changed) {
    for (const TypeDesc& d : changed)
        for (const auto& o : observers_) {
            const TypeId now = w_.store().find_type(d.name);
            if (o->entry.type.name != d.name || o->type == now) continue;
            o->entry.type = d;
            o->type = now;
            w_.remove_observer(board_name(o->entry.name), direct_);
            watch(o, Existing::Skip);
        }
}

void ObserverTurns::remove(const std::string& name) {
    w_.remove_observer(board_name(name), direct_);
    std::erase_if(observers_, [&](const auto& o) { return o->entry.name == name; });
}

void ObserverTurns::loaded(const Registered& loaded) {
    forget_ended();
    const std::set<uint64_t> here = loaded.behaviors();
    const std::vector<std::shared_ptr<Observer>> had = observers_;
    for (const auto& o : had) {
        if (here.contains(o->entry.behavior)) continue;
        telling_.say(o->agent, "observer " + o->entry.name, "its code no longer loads, so it is gone");
        remove(o->entry.name);
    }
}

// One whose code is off hears nothing, also not later.
void ObserverTurns::hear(const std::shared_ptr<Observer>& o, Id id, const void* value) {
    if (host_.disabled(o->entry.behavior)) return;
    const auto* bytes = static_cast<const std::byte*>(value);
    const size_t size = o->entry.hears == World::Hears::Added ? 0 : w_.store().type(o->type).size;
    heard_.push_back({o, {id, w_.event_step(), o->entry.behavior, {bytes, bytes + size}}});
}

// By the time its turn comes: its author is off, it went with its entity, or the entity no longer has what changed.
bool ObserverTurns::too_late(const Heard& h) const {
    const Observer& o = *h.by;
    if (!w_.author_enabled(o.agent)) return true;
    return o.entry.hears != World::Hears::Removed && (gone(o.entry.entity) || (o.entry.hears == World::Hears::Changed && !w_.store().has(h.event.id, o.type)));
}

// What an agent's observers leave is written as that agent. What can't be told while there is no code process waits for the next one.
void ObserverTurns::round() {
    if (heard_.empty() || !host_.attached()) return;
    const Author own = w_.author();
    w_.collect(own);
    while (host_.attached()) {
        const auto ready = std::find_if(heard_.begin(), heard_.end(), [&](const Heard& h) { return host_.ready_for_system(h.event.behavior); });
        if (ready == heard_.end()) break;
        const Author author{kLocalDevice, ready->by->agent};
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
        const bool theirs = h.by->agent == agent && host_.ready_for_system(h.event.behavior);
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
        if (heard_by(call, o->entry.behavior) && host_.disabled(o->entry.behavior))
            host_.tell(o->agent, "observer " + o->entry.name + ": its code crashed or ran past its deadline, so it is off");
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
    for (const auto& o : observers_) {
        if (!heard_by(call, o->entry.behavior)) continue;
        std::string error;
        for (const auto& [behavior, why] : out.errors)
            if (behavior == o->entry.behavior) error = why;
        if (error != o->error && !error.empty()) telling_.say(agent, "observer " + o->entry.name, error);
        o->error = error;
        for (const auto& [behavior, text] : out.printed)
            if (behavior == o->entry.behavior) telling_.say(agent, "observer " + o->entry.name + " printed", text);
    }
    // After their own, as it can change who hears what.
    const CommandsApplied applied = apply_commands(w_, out.commands, [&](const Registered& asked) { host_.on_asked(asked, agent); });
    const std::string wrong = applied.reported + (applied.error.empty() ? "" : "their commands stopped at " + applied.error + "\n");
    if (std::exchange(wrong_[agent], wrong) != wrong && !wrong.empty()) telling_.say(agent, "its observers", wrong);
}

} // namespace dv::code_process
