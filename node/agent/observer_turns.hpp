#pragma once
#include <cstdint>
#include <set>
#include <span>
#include <string>
#include <vector>

#include "agent/host.hpp"
#include "davinci/world.hpp"

namespace dv::code_process {

// The board process's side of agent observers: each heard event type is observed, and a round's events go as one turn.
class ObserverTurns {
public:
    ObserverTurns(World& w, Host& host);
    ~ObserverTurns();
    ObserverTurns(const ObserverTurns&) = delete;
    ObserverTurns& operator=(const ObserverTurns&) = delete;

    // A compile's observers: a new name hears from the next event on, a known one runs its new behavior.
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
    void tell(std::vector<Heard> heard);
    bool turn(const ObserverRound& call);
    void finish(const ObserverRound& call, std::span<const std::byte> answer);

    World& w_;
    Host& host_;
    // In the order they were registered, which is the order they hear an event in.
    std::vector<Observer> observers_;
    std::set<TypeId> watched_;
    std::vector<Heard> heard_;
    // The author of the watch that heard last, as whom what the observers left is written.
    Author heard_by_;
};

} // namespace dv::code_process
