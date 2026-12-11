#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <vector>
#include <sys/types.h>

#include "agent/shared_world.hpp"

namespace dv::agent {

// Frames between the main process and the board's agent process, and on the Clang CLI's socket.
enum class Msg : uint32_t {
    // Agent: the world is mapped and the session loaded; turns may start. Carries a LoadResult.
    Ready = 1,
    // Agent, and the node to the CLI: what one Compile did. Carries a CompileResult.
    Compiled = 2,
    // Node to the CLI: a fresh session has taken over. Carries its LoadResult.
    Retired = 3,
    // Node to the CLI: the agent process's state and what happened since the last look. Carries a StatusReport.
    Report = 4,
    // Node to the CLI, then it closes: too many clients at once. Carries the reason as text.
    Busy = 5,
    // Node to the CLI, then it closes: the board runs without agent code. Carries the cause and how to fix it as text.
    Off = 6,
    // Main, first of all: the snippets to compile again before turns start. Carries a LoadRequest.
    Load = 16,
    // Main, and the CLI to the node: C++ to compile into the board's session. Carries a CompileRequest.
    Compile = 17,
    // CLI: retire the session for a fresh one. Empty.
    Retire = 18,
    // CLI: how is the board's agent process. Carries an AskRequest.
    Ask = 19,
};

// The Clang CLI's socket, in a directory of the board's that only the node's user may enter.
constexpr const char* kCliDirName = "agent-cli";
constexpr const char* kCliSocketName = "clang.sock";
std::string cli_dir(const std::string& board);
std::string cli_socket(const std::string& board);

// What a new agent process names as running while it compiles snippet i of its session: kLoadingSnippet | i.
constexpr uint64_t kLoadingSnippet = uint64_t(1) << 63;
// ... and while it compiles the snippet a Compile sent: kCompilingSnippet | its id.
constexpr uint64_t kCompilingSnippet = uint64_t(1) << 62;
constexpr uint64_t kMarkerValue = kCompilingSnippet - 1;

// Turn kinds every agent process knows: the answer to a call nothing handles, and the call for an answer's next part.
constexpr uint32_t kUnknownCall = 0xFFFFFFFFu;
constexpr uint32_t kContinueCall = 0xFFFFFFFEu;
// The turn that runs the once-actions compiles queued; and what the turn thread names as running during one.
constexpr uint32_t kRunOnce = 0xFFFFFFFDu;
constexpr uint64_t kOnceAction = uint64_t(1) << 63;
// The turn that runs one system of agent code, named by its behavior (u64), which is never 0 and never has kOnceAction.
constexpr uint32_t kRunSystem = 0xFFFFFFFCu;
constexpr uint64_t kBehaviorMask = kOnceAction - 1;

// A system agent code registered: its name in the step's order, and the behavior its current code is.
struct SystemEntry {
    std::string name;
    uint64_t behavior = 0;
    bool operator==(const SystemEntry&) const = default;
};

// The agent process as the main process sees it, sent in a StatusReport as a number.
enum class AgentState : uint8_t { Starting, Attached, Waiting, Stopped };
// Its name for the harness; "unknown" for a number no state has.
const char* state_name(uint8_t state);

// What the board's agent session is: the snippets that compiled, in order, and the behaviors disabled after a crash.
struct SessionState {
    std::vector<std::string> snippets;
    std::vector<uint64_t> disabled;
    bool operator==(const SessionState&) const = default;
};

// The agent process's state for the harness, and what happened to it since the harness last asked.
struct StatusReport {
    uint8_t state = 0;
    int32_t pid = 0;
    uint64_t starts = 0;
    SessionState session;
    std::vector<std::string> notices;
    // The agent process's resident memory in bytes, as it last measured it.
    uint64_t resident = 0;
};

struct LoadRequest {
    std::vector<std::string> sources;
};

struct LoadResult {
    uint32_t loaded = 0, failed = 0;
    std::string diagnostics;
    // Every system the loaded snippets registered, in the order they did.
    std::vector<SystemEntry> systems;
};

struct CompileRequest {
    uint64_t id = 0;
    // Which agent sent it, for the history (Author::agent).
    uint16_t agent = 0;
    std::string source;
};

struct CompileResult {
    uint64_t id = 0;
    bool ok = false;
    std::string diagnostics;
    // What the snippet and its once-actions printed, and how many once-actions it queued.
    std::string output;
    uint32_t once = 0;
    // The failure damaged the session, which must be renewed; or the snippet was not compiled, in a damaged session.
    bool damaged = false, not_compiled = false;
    // The systems it registered, in order; none unless it compiled.
    std::vector<SystemEntry> systems;
};

// The answer of a kRunSystem turn: why the system did not run through, empty when it did, and the commands it left for
// the main process (TurnCommands).
struct SystemOutcome {
    std::string error;
    std::vector<std::byte> commands;
};

// The harness's question for the status; each agent has its own place in the notices.
struct AskRequest {
    uint16_t agent = 0;
};

std::vector<std::byte> encode(const AskRequest& m);
std::vector<std::byte> encode(const LoadRequest& m);
std::vector<std::byte> encode(const LoadResult& m);
std::vector<std::byte> encode(const CompileRequest& m);
std::vector<std::byte> encode(const CompileResult& m);
std::vector<std::byte> encode(const StatusReport& m);
std::vector<std::byte> encode(const SystemOutcome& m);
bool decode(std::span<const std::byte> b, AskRequest& m);
bool decode(std::span<const std::byte> b, SystemOutcome& m);
bool decode(std::span<const std::byte> b, LoadRequest& m);
bool decode(std::span<const std::byte> b, LoadResult& m);
bool decode(std::span<const std::byte> b, CompileRequest& m);
bool decode(std::span<const std::byte> b, CompileResult& m);
bool decode(std::span<const std::byte> b, StatusReport& m);

// The descriptors the agent process starts with, in this order from kFirstFd.
enum : int { kFirstFd = 3, kWorldFd = kFirstFd, kTurnsFd, kControlFd, kHandedFds = 3 };

// What the main process tells the agent process on its command line.
struct AgentArgs {
    WorldPlace place;
    pid_t parent = 0;
    // The Clang engine library; empty means the one beside the agent executable.
    std::string engine;
    // Leave crashes to the system's core dumps; otherwise the process dies at once and is restarted at once.
    bool core_dumps = false;
    // The process's data memory limit in bytes (RLIMIT_DATA); 0 for none.
    uint64_t memory_limit = 0;
    // A failed parse names the argument.
    std::string error;
};

AgentArgs parse_agent_args(int argc, char** argv);
std::string world_arg(const WorldPlace& p);

} // namespace dv::agent
