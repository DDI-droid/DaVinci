#pragma once
#include <cstdint>
#include <map>
#include <span>
#include <string>
#include <vector>

#include "agent/host.hpp"
#include "davinci/world.hpp"

namespace dv::agent {

// The main process's side of agent code's systems: each is a system of the board's world whose run is one turn of the
// board's agent process, at its place in the step's order of systems.
class SystemTurns {
public:
    SystemTurns(World& w, Host& host);
    ~SystemTurns();
    SystemTurns(const SystemTurns&) = delete;
    SystemTurns& operator=(const SystemTurns&) = delete;

    // A compile's systems: a new name joins the end of the order; a known one runs its new behavior from the next turn.
    void add(const std::vector<SystemEntry>& systems, uint16_t agent);
    // What a process that loaded the session registered: those systems stay or join, any other leaves the order.
    void loaded(const std::vector<SystemEntry>& systems);
    // The behavior a system of agent code runs now; 0 for a name agent code has no system by.
    uint64_t behavior(const std::string& name) const;

private:
    struct Entry {
        uint64_t behavior = 0;
        // What it last failed with, so a system failing every step is told once.
        std::string error;
    };
    void run(const std::string& name);
    void finish(const std::string& name, std::span<const std::byte> answer);

    World& w_;
    Host& host_;
    std::map<std::string, Entry> systems_;
};

} // namespace dv::agent
