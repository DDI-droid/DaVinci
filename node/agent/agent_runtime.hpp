#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <unordered_map>
#include <utility>

#include "agent/protocol.hpp"
#include "agent/shared_world.hpp"
#include "agent/turns.hpp"

namespace dv::agent {

// The answer to a call nothing here handles.
constexpr uint32_t kUnknownCall = 0xFFFFFFFFu;

// Inside the board's agent process: the shared world, mapped before anything else, and the turns it answers.
class AgentRuntime {
public:
    // Maps the world first, then the turn block; ends the process with the reason if either cannot be mapped.
    AgentRuntime(int argc, char** argv);

    World& world() { return world_->world(); }
    Turns& turns() { return *turns_; }
    int control() const { return kControlFd; }
    const AgentArgs& args() const { return args_; }

    // Writes its answer into `answer` and returns the answer's kind and length.
    using Handler = std::function<std::pair<uint32_t, size_t>(std::span<const std::byte> call, std::span<std::byte> answer)>;
    void on(uint32_t kind, Handler h) { handlers_[kind] = std::move(h); }

    // A control frame to the main process; safe from any thread.
    bool send(uint32_t kind, std::span<const std::byte> body);
    // The session is loaded: the main process may start handing turns.
    bool ready() { return send(uint32_t(Msg::Ready), {}); }
    // Answers turns until the main process kills this process or goes away.
    [[noreturn]] void serve();

private:
    AgentArgs args_;
    std::unique_ptr<SharedWorld> world_;
    std::unique_ptr<Turns> turns_;
    std::unordered_map<uint32_t, Handler> handlers_;
    std::mutex send_mu_;
};

// Ends the agent process with a reason the main process finds in its log.
[[noreturn]] void quit(const char* fmt, ...);

} // namespace dv::agent
