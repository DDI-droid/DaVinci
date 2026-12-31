#pragma once
#include <cstdint>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "agent/host.hpp"
#include "agent/telling.hpp"
#include "davinci/world.hpp"

namespace dv::code_process {

// The board process's side of agent observers: each is one of the board's too, and what an agent's heard in a round goes to them as one turn.
class ObserverTurns {
public:
    ObserverTurns(World& w, Host& host, Telling& telling, bool direct = false);
    ~ObserverTurns();
    ObserverTurns(const ObserverTurns&) = delete;
    ObserverTurns& operator=(const ObserverTurns&) = delete;

    // Those the board's session kept, before a code process is there to run them.
    void open(const std::vector<KeptObserver>& kept);
    // A compile's or a turn's observers: a new name hears from now on, the agent's own that hears the same runs its new behavior, a name of DaVinci's or another agent's is refused.
    void add(const std::vector<ObserverEntry>& observers, uint16_t agent);
    // A code process loaded the session: an observer it has no code for goes.
    void loaded(const Registered& loaded);
    // Observers of types that got other fields hear those from now on.
    void follow_types(const std::vector<TypeDesc>& changed);
    // The observers as the session keeps them.
    std::vector<KeptObserver> kept() const;
    std::vector<std::string> names() const;
    // The system dv.code_process.observers runs this in each round.
    void round();
    bool empty() const { return observers_.empty(); }
    // The behavior an observer of agent code runs now; 0 for a name agent code has no observer by.
    uint64_t behavior(const std::string& name) const;

private:
    struct Observer {
        ObserverEntry entry;
        uint16_t agent = 0;
        TypeId type = kNoType;
        // What it last failed with, so one failing on every event is told once.
        std::string error = {};
    };
    struct Heard {
        std::shared_ptr<Observer> by;
        HeardEvent event;
    };

    std::string board_name(const std::string& name) const { return direct_ ? name : "agent code's observer " + name; }
    bool gone(Id entity) const { return entity && !w_.alive(entity); }
    bool ended(const Observer& o) const;
    void forget_ended();
    const Observer* named(const std::string& name) const;
    void listen(const ObserverEntry& e, uint16_t agent);
    void watch(const std::shared_ptr<Observer>& o, Existing existing);
    void refuse(const std::string& why);
    bool davincis(const std::string& name) const;
    void take_away(const std::string& name);
    void remove(const std::string& name);
    void hear(const std::shared_ptr<Observer>& o, Id id, const void* value);
    bool too_late(const Heard& h) const;
    std::vector<Heard> next(uint16_t agent);
    void turn(std::vector<Heard> told, uint16_t agent);
    void finish(const ObserverRound& call, uint16_t agent, std::span<const std::byte> answer);

    World& w_;
    Host& host_;
    Telling& telling_;
    bool direct_ = false;
    // Shared with the board's observer of each.
    std::vector<std::shared_ptr<Observer>> observers_;
    // What is still to be told, in order.
    std::vector<Heard> heard_;
    // What went wrong in each agent's last turn, beside its observers' own failures.
    std::map<uint16_t, std::string> wrong_;
};

} // namespace dv::code_process
