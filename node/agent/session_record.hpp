#pragma once
#include <optional>

#include "agent/protocol.hpp"
#include "davinci/world.hpp"

namespace dv::board_process {

// The board's agent session in the world, on a node-owned element under the board element: saved, never synced.
struct AgentSession {
    // Payload: the snippets in order, each length-prefixed; a new snippet only appends, so packs store just its bytes.
    Hash128 snippets;
    // Payload: the ids of behaviors disabled after a crash, eight bytes each.
    Hash128 disabled;
};

// Reads and writes the board's agent session where the board keeps it.
class SessionRecord {
public:
    SessionRecord(World& w, Id board);
    // Empty when the board has none yet; nothing when one is saved but cannot be read.
    std::optional<SessionState> read();
    // Makes the session element the first time.
    void write(const SessionState& s);

private:
    Id find();

    World& w_;
    Id board_;
};

} // namespace dv::board_process

DV_FIELDS(dv::board_process::AgentSession, snippets, disabled)

namespace dv {
template <> struct ComponentTraits<board_process::AgentSession> {
    static constexpr Storage storage = Storage::Sparse;
    static constexpr uint32_t flags = kTypeNoSync;
};
} // namespace dv
