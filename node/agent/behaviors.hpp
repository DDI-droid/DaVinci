#pragma once
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "agent/protocol.hpp"
#include "davinci/world.hpp"

// Systems and observers agent code registers: staged while their snippet starts, kept once it did, and run once it takes over.
namespace dv::code_process {

// The same name in the same snippet text is the same behavior, in every process that loads the session.
uint64_t behavior_of(std::string_view snippet, std::string_view name);
// An observer's behavior, apart from a system's of the same name.
uint64_t observer_behavior_of(std::string_view snippet, std::string_view name);
// A function's behavior, for code handed in without a snippet's top level.
uint64_t function_behavior_of(std::string_view snippet, std::string_view name);

class Behaviors {
public:
    static Behaviors& get();

    // While a scope lives on a thread, registrations stage for the snippet starting there, whose text names them.
    class Scope {
    public:
        explicit Scope(std::string_view snippet);
        ~Scope();
        Scope(const Scope&) = delete;
        Scope& operator=(const Scope&) = delete;

    private:
        std::string_view prev_;
        bool prev_active_;
    };

    // All throw outside a scope: a snippet's top-level code registers behaviors.
    void add_system(std::string name, PlainCode code, HowOften how_often = {}, Id entity = {}, Id machine = {});
    void add_system(std::string name, PlainCode code, Asynchronous, Id machine = {});
    void add_once(PlainCode code);
    void replace_system(std::string name, PlainCode code, Id machine = {});
    void set_how_often(std::string name, HowOften how_often);
    void enable_author(uint16_t agent, bool on);
    // `describe` is called once the snippet started, when the layouts of the structs it defined are known.
    void add_observer(ObserverEntry entry, TypeDesc (*describe)(), PlainCode code);

    // The snippet started: what it staged is kept and returned, in order, for the board process, and its functions are known by name.
    Registered commit(const std::vector<std::pair<std::string, PlainCode>>& functions = {});
    // The snippet failed: what it staged never runs.
    void drop();
    // From now on all that was kept runs, in place of what it replaces.
    void take_over();
    // Nothing kept since the last take_over() ever runs.
    void forget_kept();

    // The behavior of a function that a snippet defines, the same in every process; 0 for any other.
    uint64_t behavior(void* function);

    // The code that runs by that number, none when this process has none; for one that takes queries and that a turn handed in, with what makes a system of it.
    PlainCode code(uint64_t behavior, uint64_t queries = 0);
    // Runs a system's code, with the entity it belongs to, or an observer's, with whom it hears of and what; false for none.
    static bool run(const PlainCode& code, World& w, Id id = {}, const void* value = nullptr);
    bool run(uint64_t behavior, World& w, Id id = {}, const void* value = nullptr) { return run(code(behavior), w, id, value); }

private:
    struct StagedSystem {
        SystemEntry entry;
        // None for a setting, and for a name this snippet took already.
        PlainCode code;
    };
    struct StagedObserver {
        ObserverEntry entry;
        TypeDesc (*describe)();
        PlainCode code;
    };
    void stage(SystemEntry entry, PlainCode code = {});
    // The same as behavior(), for whoever has the lock.
    uint64_t of(void* function) const;

    // Only the load thread stages; those that take turns run what took over.
    std::vector<StagedSystem> staged_systems_;
    std::vector<StagedObserver> staged_observers_;
    std::mutex mu_;
    // The code of each behavior: what runs, and what will once it takes over.
    std::unordered_map<uint64_t, PlainCode> running_, kept_;
    std::unordered_map<void*, uint64_t> functions_;
};

} // namespace dv::code_process
