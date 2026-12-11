#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "davinci/world.hpp"

// What agent code did in a turn that only the main process may apply (the doc's commands, as Bevy's Commands and flecs's
// deferred mode): payloads first, so each exists before anything names it, then the store's structural changes in the
// order code made them, then the writes and events routed to owners.
namespace dv::agent {

enum class Command : uint16_t { Payload = 1, Register, Create, Destroy, Set, Remove, Parent, Copy, Take, Move, Event };

// The agent process's side: its world is deferred, and the payloads agent code stores are kept for the turn's answer.
class TurnCommands {
public:
    explicit TurnCommands(World& w);
    TurnCommands(const TurnCommands&) = delete;
    TurnCommands& operator=(const TurnCommands&) = delete;

    // Everything the turn left for the main process, leaving none.
    std::vector<std::byte> take();

private:
    World& w_;
    std::vector<std::vector<std::byte>> payloads_;
};

// The main process's side: each command is a write of the board's own world, so Access applies and a write to another
// device's element goes to its owner. Nothing the agent process sent is trusted: what does not fit the board is refused.
struct CommandsApplied {
    size_t applied = 0, refused = 0;
    // The first command that could not be read stops the rest.
    std::string error;
};
CommandsApplied apply_commands(World& board, std::span<const std::byte> commands);

// The board's type for a layout agent code sent: the one it has already, or a new one, or a new version of one of agent
// code's own; kNoType for an unsound layout or a new layout for one of the board's own types.
TypeId register_agent_type(World& board, const TypeDesc& d);

} // namespace dv::agent
