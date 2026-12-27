#pragma once
#include <optional>

#include "agent/protocol.hpp"
#include "davinci/world.hpp"

namespace dv::code_process {

// The board's agent session in the world, on an entity of the main node's under the board's root: saved, never synced.
struct AgentSession {
    // Payload: the ids of behaviors disabled after a crash, eight bytes each.
    Hash128 disabled;
    // Payload: the systems the board runs of them and their settings, its observers' authors, and the authors that are off.
    Hash128 systems;
};

// One snippet of the session, on an entity of its own under the session's, so that a new one is all there is to save.
struct AgentSnippet {
    // Payload: the build it was compiled for, its source, its author and its compiled code.
    Hash128 snippet;
    // Its place among them.
    uint32_t place = 0;
};

// Reads and writes the board's agent session where the board keeps it.
class SessionRecord {
public:
    SessionRecord(World& w, Id board);
    // Empty when the board has none yet; nothing when one is saved but cannot be read.
    std::optional<SessionState> read();
    // Writes this part and leaves the others as they are; the first time it makes the entity.
    void write(const SessionState& s, SessionPart part);

private:
    Id find();
    void keep_snippet(Id session, const SessionState& s, size_t place);

    World& w_;
    Id board_;
};

} // namespace dv::code_process

DV_FIELDS(dv::code_process::AgentSession, disabled, systems)
DV_FIELDS(dv::code_process::AgentSnippet, snippet, place)

namespace dv {
template <> struct ComponentTraits<code_process::AgentSession> {
    static constexpr Storage storage = Storage::Sparse;
    static constexpr uint32_t flags = kTypeNoSync;
};
template <> struct ComponentTraits<code_process::AgentSnippet> : ComponentTraits<code_process::AgentSession> {};
} // namespace dv
