#pragma once
#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <span>
#include <string>
#include <vector>

#include "agent/host.hpp"
#include "agent/telling.hpp"
#include "agent/turn_commands.hpp"
#include "davinci/world.hpp"

namespace dv::code_process {

class ShownSystems {
public:
    void show(World& w, Host& host, const std::vector<std::string>& observers, bool active, uint16_t agent);
private:
    std::pair<pid_t, uint64_t> shown_;
    std::vector<std::byte> shown_list_;
    bool list_too_long_ = false;
};

// The board process's side of agent systems: each is a board system that runs in a turn of the code process, or an asynchronous one in a process of its own.
class SystemTurns final : Elsewhere {
public:
    SystemTurns(World& w, Host& host, Telling& telling);
    ~SystemTurns();
    SystemTurns(const SystemTurns&) = delete;
    SystemTurns& operator=(const SystemTurns&) = delete;

    // The systems the board's session kept, in their order, before a code process is there to run them.
    void open(const SessionState& kept);
    // What a compile or a turn asked for, in order; the board reports what it refuses. A new system runs last in Systems, after all of DaVinci's own, unless it says where.
    void add(const std::vector<SystemEntry>& asked, uint16_t agent);
    // A code process loaded the session: a system it has no code for, or whose code crashed one, stays off until it's replaced.
    void loaded(const Registered& loaded);
    // Adds one of the agents' own systems, which runs in the agent process.
    void run_in_agent_process(const std::string& name, const std::string& what, uint16_t agent);
    void run_library_in_agent_process(const std::string& name, const std::string& what, uint16_t hand = 0);
    // These behaviors have new code: an asynchronous system runs what it started with, so it starts again, and what the queries of any other take is asked again.
    void start_again(const std::set<uint64_t>& behaviors);
    // Before the session keeps them: those that ran once or were removed have left the board.
    void forget_ended();
    // The systems as the session keeps them.
    std::vector<KeptSystem> kept() const;
    bool empty() const { return systems_.empty(); }
    // The behavior a system of agent code runs now; 0 for a name agent code has no system by.
    uint64_t behavior(const std::string& name) const;

private:
    // A system that takes queries as the board runs it, once its code has told what those are.
    struct Known;
    struct Entry {
        uint64_t behavior = 0;
        // As in its SystemEntry.
        uint64_t queries = 0;
        uint16_t agent = 0;
        // The one it belongs to, if any.
        Id entity;
        // Its code named a place, so the session keeps that too.
        bool placed = false;
        // The answer to its snippet waits for it.
        bool awaited = false;
        // What its last turn printed, and what went wrong in it: the next is told only what is new.
        std::string printed, wrong;
        // Whether it took longer than a step, which is told once.
        bool slow = false;
        // It runs beside the steps, in a process of its own.
        bool asynchronous = false;
        // None for one that takes the World, and until its code has told: it runs alone.
        std::shared_ptr<Known> known;
    };
    void open(const KeptSystem& k);
    void run_beside(const std::string& name);
    void heard(const std::string& name, uint16_t agent, const std::string& what, bool ended);
    void asked(uint16_t agent, std::span<const std::byte> ask);
    void change(const SystemEntry& s, uint16_t agent);
    void start(const SystemEntry& s, uint16_t agent);
    void start_own(const std::string& name, uint16_t agent);
    void refuse(const std::string& why);
    // Whoever waits for run-once code gets the reason as its answer.
    void refuse(const SystemEntry& s, const std::string& why);
    void replace(const SystemEntry& s, uint16_t agent);
    void set_how_often(const SystemEntry& s, uint16_t agent);
    bool changeable(const std::string& name);
    bool replaceable(const std::string& name);
    // What agents' code set on one of DaVinci's own systems, for the session to keep.
    void note_setting(const std::string& name, uint16_t agent);
    void apply_setting(const KeptSystem& k);
    std::string taken(const std::string& name, uint16_t agent) const;
    World::SystemFn turn_of(const std::string& name);
    void run(const std::string& name);
    void run(std::span<QuerySystem* const> group, const Needs& needs) override;
    void start(uint32_t thread, std::span<const SystemToRun> systems);
    void finish(const std::string& name, bool once, const SystemOutcome& out);
    void forget(const std::string& name, Entry& e);
    // After a turn that ended the code process, with the system that ran then.
    void switch_off(const std::string& name);
    void crashed(uint64_t behavior, const std::string& how);
    void answer_awaited();

    World& w_;
    Host& host_;
    Telling& telling_;
    std::map<std::string, Entry> systems_;
    // The agents' own, in the agent process.
    std::set<std::string> agents_own_;
    std::set<std::string> library_agents_;
    // DaVinci's own that agents' code changed and left DaVinci's.
    std::map<std::string, KeptSystem> settings_;
};

} // namespace dv::code_process
