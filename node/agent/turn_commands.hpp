#pragma once
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "agent/protocol.hpp"
#include "davinci/agent_types.hpp"
#include "davinci/payloads.hpp"
#include "davinci/world.hpp"

// What only the board process may apply from a turn: payloads it put or missed, then its structural changes, its events and what it asked of the systems and observers, in the turn's order.
namespace dv::code_process {

enum class Command : uint16_t { Payload = 1, Register, Create, Destroy, Set, Remove, Parent, Copy, Event, Fetch, Twin, ToFront, PlaceAbove, Asked };

// The code process's side: its world is deferred; the payloads agents' code puts, and those it misses, wait for the turn's end.
class TurnCommands {
public:
    explicit TurnCommands(World& w);
    TurnCommands(const TurnCommands&) = delete;
    TurnCommands& operator=(const TurnCommands&) = delete;

    // Everything the turn left for the board process, leaving none.
    std::vector<std::byte> take();
    // How many payloads the turn looked for in vain; the board process has them loaded.
    size_t missed() const { return missed_.size(); }

private:
    World& w_;
    std::vector<std::span<const std::byte>> puts_;
    std::unordered_map<Hash128, bool, Hash128Hash> missed_;
};

// The board process's side: each command is a write of the board's world; what does not fit is refused.
struct CommandsApplied {
    size_t applied = 0, refused = 0;
    // The first command that could not be read stops the rest.
    std::string error;
    // Problems the board had with them, a line each, for whoever wrote the code.
    std::string reported;
};
// `ask` does what the turn asked of the systems and observers, one at a time.
CommandsApplied apply_commands(World& board, std::span<const std::byte> commands, const std::function<void(const Registered&)>& ask = {});

// What an asynchronous system on its copy asks of the systems, as get_registered reads it.
std::vector<std::byte> put_ask(World::SystemAsk& a);

// While it lives, `to` hears of the board's problems.
class ProblemsTo {
public:
    ProblemsTo(World& w, std::function<void(const std::string&)> to) : w_(w), before_(std::exchange(w.on_error, std::move(to))) {}
    ~ProblemsTo() { w_.on_error = std::move(before_); }
    ProblemsTo(const ProblemsTo&) = delete;
    ProblemsTo& operator=(const ProblemsTo&) = delete;

private:
    World& w_;
    std::function<void(const std::string&)> before_;
};

} // namespace dv::code_process
