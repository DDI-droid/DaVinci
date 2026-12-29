#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

#include "agent/program.hpp"
#include "agent/protocol.hpp"
#include "agent/shared_world.hpp"
#include "agent/turn_commands.hpp"
#include "agent/turns.hpp"

namespace dv::code_process {

// A turn's answer, of any size: what does not fit one message goes in parts.
struct Answer {
    uint32_t kind = kUnknownCall;
    std::vector<std::byte> bytes;
};

// The code process's resident memory, from /proc/self/statm; 0 when it cannot be read.
uint64_t resident_bytes();

// One of the threads that take turns, with a World of its own over the shared store, so that several change it at the same time.
struct TurnThread {
    std::unique_ptr<World> world;
    std::unique_ptr<TurnCommands> commands;
    Turns* turns = nullptr;
    // The systems that take queries as this world runs them, by their behavior, each with the function it was made of.
    std::unordered_map<uint64_t, std::pair<void*, std::shared_ptr<QuerySystem>>> systems;
};

// The code process maps the shared world before loading code and answers its turns.
class CodeProcessRuntime {
public:
    // Maps the world first, then the turn block; ends the code process with the reason if either cannot be mapped.
    CodeProcessRuntime(int argc, char** argv);

    // Deferred: agent code changes values in place and leaves everything else to the board process (TurnCommands). The first thread's, which takes every turn that is out alone.
    World& world() { return *threads_[0].world; }
    TurnCommands& commands() { return *threads_[0].commands; }
    Turns& turns() { return *turns_; }
    std::span<TurnThread> threads() { return threads_; }
    int control() const { return kControlFd; }

    using Handler = std::function<Answer(std::span<const std::byte> call)>;
    void on(uint32_t kind, Handler h) {
        on_any(kind, [h = std::move(h)](TurnThread&, std::span<const std::byte> call) { return h(call); });
    }
    // A turn that any of the threads takes.
    using ThreadHandler = std::function<Answer(TurnThread& on, std::span<const std::byte> call)>;
    void on_any(uint32_t kind, ThreadHandler h) { handlers_[kind] = std::move(h); }

    // Marks the calling thread as one that takes these turns, or as the load thread, so a fault on it is blamed on what that thread runs.
    static void as_thread(Faulted role, Turns& turns);
    // A control frame to the board process; safe from any thread.
    bool send(uint32_t kind, std::span<const std::byte> body);
    // Answers turns until the board process kills the code process or goes away.
    [[noreturn]] void serve();

private:
    [[noreturn]] void serve(TurnThread& on);

    std::unique_ptr<SharedWorld> shared_;
    std::vector<TurnThread> threads_;
    std::unique_ptr<Turns> turns_;
    std::unordered_map<uint32_t, ThreadHandler> handlers_;
    std::mutex send_mu_;
};

} // namespace dv::code_process
