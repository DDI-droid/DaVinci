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

// Systems agent code registers in the board's agent process: staged while their snippet compiles, kept once it compiled.
namespace dv::agent {

// The same name in the same snippet text is the same behavior, in every process that loads the session.
uint64_t behavior_of(std::string_view snippet, std::string_view name);

class Systems {
public:
    using Fn = std::function<void(World&)>;
    static Systems& get();

    // While a scope lives on a thread, system() stages for the snippet compiling there, whose text names its behaviors.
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

    // Throws outside a scope: systems are registered by a snippet's top-level code.
    void add(std::string name, Fn fn);
    // The snippet compiled: what it staged is kept and returned, in order, for the main process.
    std::vector<SystemEntry> commit();
    // The snippet failed: what it staged never runs.
    void drop();

    // Runs a behavior's code on the world; false when this process has none by that number.
    bool run(uint64_t behavior, World& w);

private:
    struct Staged {
        SystemEntry entry;
        std::shared_ptr<const Fn> fn;
    };
    // Only the compile thread stages; the turn thread runs what was kept.
    std::vector<Staged> staged_;
    std::mutex mu_;
    std::unordered_map<uint64_t, std::shared_ptr<const Fn>> kept_;
};

} // namespace dv::agent
