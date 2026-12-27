#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include "davinci/payloads.hpp"
#include "davinci/world.hpp"

// What only the board process may apply from a turn: payloads, then structural changes and events, in the turn's order.
namespace dv::code_process {

enum class Command : uint16_t { Payload = 1, Register, Create, Destroy, Set, Remove, Parent, Copy, Event, Fetch };

// The code process's side: its world is deferred; the payloads agents' code puts, and those it misses, wait for the turn's end.
class TurnCommands {
public:
    explicit TurnCommands(World& w);
    TurnCommands(const TurnCommands&) = delete;
    TurnCommands& operator=(const TurnCommands&) = delete;

    // Everything the turn left for the board process, leaving none.
    std::vector<std::byte> take();

private:
    // Notes a payload that is not here, for the board process to bring; `ask` lets it ask a peer.
    bool miss(Hash128 h, bool ask);

    World& w_;
    std::vector<std::span<const std::byte>> puts_;
    std::unordered_map<Hash128, bool, Hash128Hash> missed_;
};

// The board process's side: each command is a write of the board's world; what does not fit is refused.
struct CommandsApplied {
    size_t applied = 0, refused = 0;
    // The first command that could not be read stops the rest.
    std::string error;
};
CommandsApplied apply_commands(World& board, std::span<const std::byte> commands);

// The board's type for a layout agent code sent; kNoType if unsound or a new layout for a board type.
TypeId register_agent_type(World& board, const TypeDesc& d);

} // namespace dv::code_process
