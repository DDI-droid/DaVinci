#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <utility>
#include <vector>
#include <sys/types.h>

#include "agent/shared_world.hpp"
#include "davinci/bytes.hpp"

namespace dv::code_process {

// Frames between the board process and the code process, and on the Clang CLI's socket.
enum class Msg : uint32_t {
    // Code process: the world is mapped and the session loaded; turns may start. Carries a LoadResult.
    Ready = 1,
    // Code process, and the node to the CLI: what one Compile did. Carries a CompileResult.
    Compiled = 2,
    // Node to the CLI: a fresh session has taken over. Carries its LoadResult.
    Retired = 3,
    // Node to the CLI: the code process's state and what happened since the last look. Carries a StatusReport.
    Report = 4,
    // Node to the CLI, then it closes: too many clients at once. Carries the reason as text.
    Busy = 5,
    // Node to the CLI, then it closes: the board runs without agent code. Carries the cause and how to fix it as text.
    Off = 6,
    // Board process, first of all: the snippets to compile again before turns start. Carries a LoadRequest.
    Load = 16,
    // Board process, and the CLI to the node: C++ to compile into the board's session. Carries a CompileRequest.
    Compile = 17,
    // CLI: retire the session for a fresh one. Empty.
    Retire = 18,
    // CLI: how is the code process. Carries an AskRequest.
    Ask = 19,
};

// The Clang CLI's socket, in a directory of the board's that only the node's user may enter.
constexpr const char* kClangCliDirName = "clang-cli";
constexpr const char* kCliSocketName = "clang.sock";
std::string cli_dir(const std::string& board);
std::string cli_socket(const std::string& board);

// What a new code process names as running while it compiles snippet i of its session: kLoadingSnippet | i.
constexpr uint64_t kLoadingSnippet = uint64_t(1) << 63;
// ... and while it compiles the snippet a Compile sent: kCompilingSnippet | its id.
constexpr uint64_t kCompilingSnippet = uint64_t(1) << 62;
constexpr uint64_t kMarkerValue = kCompilingSnippet - 1;

// Turn kinds every code process knows: the answer to a call nothing handles, and the call for an answer's next part.
constexpr uint32_t kUnknownCall = 0xFFFFFFFFu;
constexpr uint32_t kContinueCall = 0xFFFFFFFEu;
// The turn that brings the list World::systems() gives agent code (World::SystemInfo each); its answer is empty.
constexpr uint32_t kShowSystems = 0xFFFFFFFDu;
// The turn that runs one system of agent code, named by its behavior (u64), and whether it runs once (u8).
constexpr uint32_t kRunSystem = 0xFFFFFFFCu;
// What the turn thread adds to the behavior it names while that runs once: it never runs again, so a crash disables nothing.
constexpr uint64_t kOnceAction = uint64_t(1) << 63;
constexpr uint64_t kBehaviorMask = kOnceAction - 1;
// The turn that runs agent code's observers for what one round of the board's observers heard (an ObserverRound).
constexpr uint32_t kRunObservers = 0xFFFFFFFBu;

// One thing agent code asked of the board's systems.
struct SystemEntry {
    enum class Ask : uint8_t { Add, Replace, SetHowOften, EnableAuthor };
    // The system's name in the step's order; empty for one that once(fn) made, which the board names.
    std::string name;
    // What its code is, when it brings code.
    uint64_t behavior = 0;
    Ask ask = Ask::Add;
    HowOften how_often;
    // Which author EnableAuthor switches, and to what.
    uint16_t agent = 0;
    bool on = true;
    // The one an added system belongs to, if any.
    Id entity;
    bool operator==(const SystemEntry&) const = default;
};

// An observer agent code registered: its name, the behavior its current code is, and what it hears, of which type and entity.
struct ObserverEntry {
    std::string name;
    uint64_t behavior = 0;
    TypeDesc type;
    World::Hears hears = World::Hears::Event;
    Id entity;
    Existing existing = Existing::Skip;
};

// What a snippet, or a whole session, asked for, in the order it did.
struct Registered {
    std::vector<SystemEntry> systems;
    std::vector<ObserverEntry> observers;
    bool empty() const { return systems.empty() && observers.empty(); }
};

// What one round of the board's observers heard, an event or a component's value, for the agent code observers that hear it, in their order.
struct HeardEvent {
    Id id;
    uint64_t step = 0;
    std::vector<uint64_t> behaviors;
    std::vector<std::byte> event;
};

// The call of a kRunObservers turn.
struct ObserverRound {
    std::vector<HeardEvent> events;
};

// The answer of a kRunObservers turn: the first failure of each observer that failed, and the commands they left.
struct ObserversOutcome {
    std::vector<std::pair<uint64_t, std::string>> errors;
    std::vector<std::byte> commands;
};

// The code process as the board process sees it, sent in a StatusReport as a number.
enum class CodeProcessState : uint8_t { Starting, Attached, Waiting, Stopped };
// Its name for the Clang CLI; "unknown" for a number no state has.
const char* state_name(uint8_t state);

// A system of agent code as the board runs it. The snippets only give its code back when they compile again.
struct KeptSystem {
    std::string name;
    uint64_t behavior = 0;
    uint16_t agent = 0;
    HowOften how_often;
    bool on = true;
    // It was one of DaVinci's own until agents' code replaced it.
    bool replaced = false;
    // The step its seconds count from, for one that has any.
    uint64_t counts_from = 0;
    // The one it belongs to, if any.
    Id entity;
    bool operator==(const KeptSystem&) const = default;
};

// What the board's agent session is: the snippets that compiled, in order, the behaviors disabled after a crash, and what the board runs of them.
struct SessionState {
    std::vector<std::string> snippets;
    std::vector<uint64_t> disabled;
    std::vector<KeptSystem> systems;
    // DaVinci's own that agents' code replaced and that ran once, which don't come back by themselves.
    std::vector<std::string> gone;
    // Each observer's behavior and the agent that wrote it.
    std::vector<std::pair<uint64_t, uint16_t>> observers;
    std::vector<uint16_t> authors_off;
    bool operator==(const SessionState&) const = default;
};

// The code process's state for the Clang CLI, and what happened since its last look. Of the session it carries the snippets and the disabled behaviors.
struct StatusReport {
    uint8_t state = 0;
    int32_t pid = 0;
    uint64_t starts = 0;
    SessionState session;
    std::vector<std::string> notices;
    // The code process's resident memory in bytes, as it last measured it.
    uint64_t resident = 0;
};

struct LoadRequest {
    std::vector<std::string> sources;
};

struct LoadResult {
    uint32_t loaded = 0, failed = 0;
    std::string diagnostics;
    // Everything the loaded snippets registered, in the order they did.
    Registered registered;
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
    // What the snippet and its once() code printed, and how many once() calls it made.
    std::string output;
    uint32_t once = 0;
    // The failure damaged the session, which must be renewed; or the snippet was not compiled, in a damaged session.
    bool damaged = false, not_compiled = false;
    // What it registered, in order; nothing unless it compiled.
    Registered registered;
};

// A kRunSystem turn's answer: why the system did not finish (empty if it did), its commands, and what it printed if it runs once.
struct SystemOutcome {
    std::string error;
    std::vector<std::byte> commands;
    std::string output;
};

// The Clang CLI's status question; each agent has its own place in the notices.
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
std::vector<std::byte> encode(const ObserverRound& m);
std::vector<std::byte> encode(const ObserversOutcome& m);
std::vector<std::byte> encode(const std::vector<World::SystemInfo>& m);
bool decode(std::span<const std::byte> b, std::vector<World::SystemInfo>& m);
bool decode(std::span<const std::byte> b, AskRequest& m);
bool decode(std::span<const std::byte> b, SystemOutcome& m);
bool decode(std::span<const std::byte> b, ObserverRound& m);
bool decode(std::span<const std::byte> b, ObserversOutcome& m);

// A component or event type's layout, as agent code and the board process send it to each other.
void put_desc(Writer& w, const TypeDesc& d);
TypeDesc get_desc(Reader& r);
void put_how_often(Writer& w, HowOften h);
HowOften get_how_often(Reader& r);
bool decode(std::span<const std::byte> b, LoadRequest& m);
bool decode(std::span<const std::byte> b, LoadResult& m);
bool decode(std::span<const std::byte> b, CompileRequest& m);
bool decode(std::span<const std::byte> b, CompileResult& m);
bool decode(std::span<const std::byte> b, StatusReport& m);

// The descriptors the code process starts with, in this order from kFirstFd.
enum : int { kFirstFd = 3, kWorldFd = kFirstFd, kTurnsFd, kControlFd, kHandedFds = 3 };

// What the board process tells the code process on its command line.
struct CodeProcessArgs {
    WorldPlace place;
    pid_t parent = 0;
    // The Clang engine library; empty means the one beside the code process executable.
    std::string engine;
    // Leave crashes to the system's core dumps; otherwise the code process dies and is restarted at once.
    bool core_dumps = false;
    // The code process's data memory limit in bytes (RLIMIT_DATA); 0 for none.
    uint64_t memory_limit = 0;
    // A failed parse names the argument.
    std::string error;
};

CodeProcessArgs parse_code_process_args(int argc, char** argv);
std::string world_arg(const WorldPlace& p);

} // namespace dv::code_process
