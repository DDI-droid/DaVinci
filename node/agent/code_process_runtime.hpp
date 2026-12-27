#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

#include "agent/protocol.hpp"
#include "agent/shared_world.hpp"
#include "agent/turn_commands.hpp"
#include "agent/turns.hpp"

namespace dv::board_process {

// A turn's answer, of any size: what does not fit one message goes in parts.
struct Answer {
    uint32_t kind = kUnknownCall;
    std::vector<std::byte> bytes;
};

// The board process's resident memory, from /proc/self/statm; 0 when it cannot be read.
uint64_t resident_bytes();

// The board process maps the shared world before loading code and answers its turns.
class BoardProcessRuntime {
public:
    // Maps the world first, then the turn block; ends the board process with the reason if either cannot be mapped.
    BoardProcessRuntime(int argc, char** argv);

    // Deferred: agent code changes values in place and leaves everything else to the main process (TurnCommands).
    World& world() { return *world_; }
    TurnCommands& commands() { return *commands_; }
    Turns& turns() { return *turns_; }
    int control() const { return kControlFd; }
    const BoardProcessArgs& args() const { return args_; }

    using Handler = std::function<Answer(std::span<const std::byte> call)>;
    void on(uint32_t kind, Handler h) { handlers_[kind] = std::move(h); }

    // Marks the calling thread as the turn or the compile thread, so a fault on it is blamed on what that thread runs.
    static void as_thread(Faulted role);
    // A control frame to the main process; safe from any thread.
    bool send(uint32_t kind, std::span<const std::byte> body);
    // Answers turns until the main process kills the board process or goes away.
    [[noreturn]] void serve();

private:
    void reply(const Answer& a);

    BoardProcessArgs args_;
    std::unique_ptr<SharedWorld> shared_;
    std::unique_ptr<World> world_;
    std::unique_ptr<TurnCommands> commands_;
    std::unique_ptr<Turns> turns_;
    std::unordered_map<uint32_t, Handler> handlers_;
    std::mutex send_mu_;
};

// Ends the board process with a reason the main process finds in its log.
[[noreturn]] void quit(const char* fmt, ...);

} // namespace dv::board_process
