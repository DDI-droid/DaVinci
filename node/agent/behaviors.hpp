#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "agent/protocol.hpp"
#include "davinci/world.hpp"

// The systems and observers agent code registers in the board's agent process: staged while their snippet compiles,
// kept once it compiled.
namespace dv::agent {

// The same name in the same snippet text is the same behavior, in every process that loads the session.
uint64_t behavior_of(std::string_view snippet, std::string_view name);
// An observer's behavior, apart from a system's of the same name.
uint64_t observer_behavior_of(std::string_view snippet, std::string_view name);

class Behaviors {
public:
    using SystemFn = std::function<void(World&)>;
    using ObserverFn = World::ObserverFn;
    static Behaviors& get();

    // While a scope lives on a thread, registrations stage for the snippet compiling there, whose text names them.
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

    // Both throw outside a scope: behaviors are registered by a snippet's top-level code.
    void add_system(std::string name, SystemFn fn);
    // `describe` is called once the snippet compiled, when the layouts of the structs it defined are known.
    void add_observer(std::string name, TypeDesc (*describe)(), ObserverFn fn);

    // The snippet compiled: what it staged is kept and returned, in order, for the main process.
    Registered commit();
    // The snippet failed: what it staged never runs.
    void drop();

    // Runs a behavior's code; false when this process has none by that number.
    bool run_system(uint64_t behavior, World& w);
    bool run_observer(uint64_t behavior, World& w, Id id, const void* event);

private:
    struct StagedSystem {
        SystemEntry entry;
        std::shared_ptr<const SystemFn> fn;
    };
    struct StagedObserver {
        std::string name;
        uint64_t behavior;
        TypeDesc (*describe)();
        std::shared_ptr<const ObserverFn> fn;
    };
    template <class Fn> std::shared_ptr<const Fn> kept(const std::unordered_map<uint64_t, std::shared_ptr<const Fn>>& from, uint64_t behavior);

    // Only the compile thread stages; the turn thread runs what was kept.
    std::vector<StagedSystem> staged_systems_;
    std::vector<StagedObserver> staged_observers_;
    std::mutex mu_;
    std::unordered_map<uint64_t, std::shared_ptr<const SystemFn>> systems_;
    std::unordered_map<uint64_t, std::shared_ptr<const ObserverFn>> observers_;
};

} // namespace dv::agent
