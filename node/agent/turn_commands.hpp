#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "davinci/world.hpp"

// What only the main process may apply from a turn: payloads, then structural changes, then routed writes and events.
namespace dv::board_process {

enum class Command : uint16_t { Payload = 1, Register, Create, Destroy, Set, Remove, Parent, Copy, Move, Event };

// The board process's side: its world is deferred, and the payloads agent code stores are kept for the turn's answer.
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

// The main side: each command is a write of the board's world under Access; what does not fit is refused.
struct CommandsApplied {
    size_t applied = 0, refused = 0;
    // The first command that could not be read stops the rest.
    std::string error;
};
CommandsApplied apply_commands(World& board, std::span<const std::byte> commands);

// The board's type for a layout agent code sent; kNoType if unsound or a new layout for a board type.
TypeId register_agent_type(World& board, const TypeDesc& d);

} // namespace dv::board_process
