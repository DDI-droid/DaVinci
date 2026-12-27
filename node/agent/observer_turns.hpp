#pragma once
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "agent/host.hpp"
#include "davinci/world.hpp"

namespace dv::code_process {

// The board process's side of agent observers: each is one of the board's too, and what an agent's heard in a round goes to them as one turn.
class ObserverTurns {
public:
    ObserverTurns(World& w, Host& host);
    ~ObserverTurns();
    ObserverTurns(const ObserverTurns&) = delete;
    ObserverTurns& operator=(const ObserverTurns&) = delete;

    // A compile's observers: a new name hears from now on, a known one that hears the same runs its new behavior.
    void add(const std::vector<ObserverEntry>& observers, uint16_t agent);
    // What a process that loaded the session registered: those observers stay or join, any other goes.
    void loaded(const std::vector<ObserverEntry>& observers);
    // The system dv.code_process.observers runs this in each round.
    void round();
    bool empty() const { return observers_.empty(); }
    // The behavior an observer of agent code runs now; 0 for a name agent code has no observer by.
    uint64_t behavior(const std::string& name) const;

private:
    struct Observer {
        std::string name;
        uint64_t behavior = 0;
        uint16_t agent = 0;
        World::Hears hears;
        TypeId type = kNoType;
        Id entity;
        // What it last failed with, so one failing on every event is told once.
        std::string error;
    };
    struct Heard {
        uint16_t agent;
        HeardEvent event;
    };

    bool gone(Id entity) const { return entity && !w_.alive(entity); }
    void listen(const ObserverEntry& e, uint16_t agent);
    void remove(const std::string& name);
    void hear(const Observer& o, Id id, const void* value);
    void tell(const std::vector<Heard>& heard, uint16_t agent);
    bool turn(const ObserverRound& call, uint16_t agent);
    void finish(const ObserverRound& call, uint16_t agent, std::span<const std::byte> answer);

    World& w_;
    Host& host_;
    // Shared with the board's observer of each.
    std::vector<std::shared_ptr<Observer>> observers_;
    std::vector<Heard> heard_;
};

} // namespace dv::code_process
