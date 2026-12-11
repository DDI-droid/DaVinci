#pragma once
#include <cstdint>
#include <set>
#include <span>
#include <string>
#include <vector>

#include "agent/host.hpp"
#include "davinci/world.hpp"

namespace dv::agent {

// The main process's side of agent code's observers: the board's world observes each event type they hear, and what
// one round of the board's observers heard goes to the agent process as one turn at the round's end, so what the
// observers change or send is heard in the next round.
class ObserverTurns {
public:
    ObserverTurns(World& w, Host& host);
    ~ObserverTurns();
    ObserverTurns(const ObserverTurns&) = delete;
    ObserverTurns& operator=(const ObserverTurns&) = delete;

    // A compile's observers: a new name hears from the next event on, after those registered before it; a known one
    // runs its new behavior.
    void add(const std::vector<ObserverEntry>& observers, uint16_t agent);
    // What a process that loaded the session registered: those observers stay or join, any other goes.
    void loaded(const std::vector<ObserverEntry>& observers);
    // The behavior an observer of agent code runs now; 0 for a name agent code has no observer by.
    uint64_t behavior(const std::string& name) const;

private:
    struct Observer {
        std::string name;
        uint64_t behavior = 0;
        TypeId type = kNoType;
        // What it last failed with, so one failing on every event is told once.
        std::string error;
    };
    struct Heard {
        TypeId type;
        Id id;
        uint64_t step;
        std::vector<std::byte> event;
    };

    Observer* find(const std::string& name);
    void watch(TypeId t, uint16_t agent);
    void unwatch_unheard();
    void hear(TypeId t, Id id, const void* event);
    void round();
    bool turn(const ObserverRound& call);
    void finish(const ObserverRound& call, std::span<const std::byte> answer);

    World& w_;
    Host& host_;
    uint64_t hook_;
    // In the order they were registered, which is the order they hear an event in.
    std::vector<Observer> observers_;
    std::set<TypeId> watched_;
    std::vector<Heard> heard_;
};

} // namespace dv::agent
