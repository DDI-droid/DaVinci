#pragma once
#include <cstdint>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "compiler/code.hpp"
#include "davinci/bytes.hpp"
#include "davinci/world.hpp"

namespace dv::code_process {

// Frames between the board process, the agent process and the code process, and on the Clang CLI's socket.
enum class Msg : uint32_t {
    // Code process: the session is loaded and turns may start. Carries a LoadResult.
    Ready = 1,
    // Code process, and the node to the CLI: what became of one snippet. Carries a CompileResult.
    Compiled = 2,
    // Node to the CLI: a fresh session has taken over. Carries its LoadResult.
    Retired = 3,
    // Node to the CLI: the code process's state and what happened since the last look. Carries a StatusReport.
    Report = 4,
    // Node to the CLI, then it closes: too many clients at once. Carries the reason as text.
    Busy = 5,
    // Node to the CLI, then it closes: the board runs without agent code. Carries the cause and how to fix it as text.
    Off = 6,
    // Code process, first of all: which build it is and what it offers agents' code. Carries a Hello.
    Hello = 7,
    // Agent process: what came of one Compile, or of an Again. Carries a CompiledCode.
    Code = 8,
    // Agent process: it compiles the next snippet, of which what it was asked for can have many. Empty.
    Compiling = 9,
    // Board process to the code process: the session's compiled code is in its file (kCodeFd). Empty.
    Load = 16,
    // Board process to the agent process, and the CLI to the node: C++ for the board's session. Carries a CompileRequest.
    Compile = 17,
    // CLI: retire the session for a fresh one. Empty.
    Retire = 18,
    // CLI: how is the code process. Carries an AskRequest.
    Ask = 19,
    // Board process to the code process: one more snippet's compiled code, to load and run. Carries a StartRequest.
    Start = 20,
    // Board process to the agent process, before anything else: a new compiler for this code process. Carries an OpenRequest.
    Open = 21,
    // Board process to the agent process: a snippet compiled before, whose names later ones use. Carries its compiler::Code.
    Know = 22,
    // Board process to the agent process: whether the snippet compiled last has started (u8).
    Started = 23,
    // Board process to the agent process: snippets to compile again for another build. Carries an AgainRequest.
    Again = 24,
    // Board process to the agent process: one of the agents' own systems, to run on its copy. Carries a RunRequest.
    Run = 25,
    // Board process to the agent process: maker routes over their private connection, before any session.
    MakerSetup = 26,
};

// The Clang CLI's socket, in a directory of the board's that only the node's user may enter.
constexpr const char* kClangCliDirName = "clang-cli";
constexpr const char* kCliSocketName = "clang.sock";
std::string cli_dir(const std::string& board);
std::string cli_socket(const std::string& board);

// What a new code process names as running while it loads snippet i of its session: kLoadingSnippet | i.
constexpr uint64_t kLoadingSnippet = uint64_t(1) << 63;
// ... and while it starts the snippet a Start sent: kStartingSnippet | its id.
constexpr uint64_t kStartingSnippet = uint64_t(1) << 62;
constexpr uint64_t kMarkerValue = kStartingSnippet - 1;

// Turn kinds every code process knows: the answer to a call nothing handles, and the call for an answer's next part.
constexpr uint32_t kUnknownCall = 0xFFFFFFFFu;
constexpr uint32_t kContinueCall = 0xFFFFFFFEu;
// The turn that brings what agents' code's world says of the board's systems (World::Mirrored); its answer is empty.
constexpr uint32_t kShowSystems = 0xFFFFFFFDu;
// The turn that runs systems of agent code one after another: a SystemToRun for each, and a SystemOutcome from each.
constexpr uint32_t kRunSystem = 0xFFFFFFFCu;
// What a thread adds to the behavior it names while that runs once: it never runs again, so a crash disables nothing.
constexpr uint64_t kOnceAction = uint64_t(1) << 63;
constexpr uint64_t kBehaviorMask = kOnceAction - 1;
// The turn that runs agent code's observers for what one round of the board's observers heard (an ObserverRound).
constexpr uint32_t kRunObservers = 0xFFFFFFFBu;
// The turn from which on the code that a Start brought runs, in place of what it replaces; empty, as its answer.
constexpr uint32_t kTakeOver = 0xFFFFFFFAu;

// One thing agent code asked of the board's systems.
struct SystemEntry {
    using Ask = World::SystemAsk::Kind;
    // The system's name in the step's order; empty for one that once(fn) made, which the board names.
    std::string name;
    // What its code is, when it brings code.
    uint64_t behavior = 0;
    Ask ask = Ask::Add;
    HowOften how_often;
    // Which author EnableAuthor switches; Enable, EnableAuthor: on or off.
    uint16_t agent = 0;
    bool on = true;
    // The one an added system belongs to, if any.
    Id entity;
    // Where an added one goes.
    World::Place place;
    // An added one runs beside the steps.
    bool asynchronous = false;
    // The machine whose tree it is for; none for the main node.
    Id machine;
    // The behavior of what makes a system of its code, if a turn handed that in and it takes queries.
    uint64_t queries = 0;
    bool operator==(const SystemEntry&) const = default;
    // Whether the answer to its snippet waits for it: code that runs once, now.
    bool awaited() const { return !machine && ask == Ask::Add && how_often == dv::once(); }
};

// An observer agent code registered: its name, the behavior its current code is, and what it hears, of which type and entity.
struct ObserverEntry {
    std::string name;
    uint64_t behavior = 0;
    TypeDesc type;
    World::Hears hears = World::Hears::Event;
    Id entity;
    Existing existing = Existing::Skip;
    // Nothing is added: the one by this name goes.
    bool removed = false;
    // The machine whose tree it is for; none for the main node.
    Id machine;
    bool operator==(const ObserverEntry&) const = default;
};

// What a snippet puts into the trees of iPads: the name there, and the behavior of its function; 0 for a lambda, which is one of its own.
using OnIPads = std::vector<std::pair<std::string, uint64_t>>;

// The behaviors of all that one snippet registered, and of the functions it defines.
struct Brought {
    uint32_t snippet = 0;
    std::vector<uint64_t> behaviors, functions;
    OnIPads on_ipads;
};

// What a snippet, or a whole session, asked for, in the order it did, and which snippet brought which code.
struct Registered {
    std::vector<SystemEntry> systems;
    std::vector<ObserverEntry> observers;
    // The behaviors of the functions it defines, which a turn can hand in as code.
    std::vector<uint64_t> functions;
    std::vector<Brought> snippets;
    bool empty() const { return systems.empty() && observers.empty(); }
    // Everything it brings code for.
    std::set<uint64_t> behaviors() const;
};

// What one observer of agent code heard in a round: an event, or a component's value; for one that was added, no bytes.
struct HeardEvent {
    Id id;
    uint64_t step = 0;
    uint64_t behavior = 0;
    std::vector<std::byte> event;
};

// The call of a kRunObservers turn.
struct ObserverRound {
    std::vector<HeardEvent> events;
};

// The answer of a kRunObservers turn: the first failure of each observer that failed, what they printed, and the commands they left.
struct ObserversOutcome {
    std::vector<std::pair<uint64_t, std::string>> errors, printed;
    std::vector<std::byte> commands;
};

// The code process as the board process sees it, sent in a StatusReport as a number.
enum class CodeProcessState : uint8_t { Starting, Attached, Waiting, Stopped };
// Its name for the Clang CLI; "unknown" for a number no state has.
const char* state_name(uint8_t state);

// A system of agent code as the board runs it. The snippets only give its code back when they load again.
struct KeptSystem {
    std::string name;
    // 0 for one of DaVinci's own, which only keeps what agents' code set on it.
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
    // Its neighbour, for one that agents' code placed.
    World::Place place;
    bool asynchronous = false;
    // As in its SystemEntry.
    uint64_t queries = 0;
    bool operator==(const KeptSystem&) const = default;
};

// A snippet that compiled and started: its source, the agent that wrote it, and its compiler::Code as bytes, empty where it no longer compiles.
struct KeptSnippet {
    std::string source;
    uint16_t agent = 0;
    std::vector<std::byte> code;
    // Which snippet it is for the compiler; 0 until it was compiled once.
    uint32_t id = 0;
    // The snippets its library needs, the behaviors it registered, and those of its functions, which a turn can hand in as code.
    std::vector<uint32_t> needs;
    std::vector<uint64_t> behaviors, functions;
    OnIPads on_ipads;
    // It has finished and nothing uses it, so it has no library and isn't loaded.
    bool rests = false;
    bool operator==(const KeptSnippet&) const = default;
};

// An observer of agent code as the board runs it.
struct KeptObserver {
    ObserverEntry entry;
    uint16_t agent = 0;
    bool operator==(const KeptObserver&) const = default;
};

// What the board's agent session is: its snippets, in order, the behaviors disabled after a crash, and what the board runs of them.
struct SessionState {
    std::vector<KeptSnippet> snippets;
    std::vector<uint64_t> disabled;
    std::vector<KeptSystem> systems;
    // DaVinci's own that agents' code stopped or replaced, which don't come back by themselves.
    std::vector<std::string> gone, gone_observers;
    std::vector<KeptObserver> observers;
    std::vector<uint16_t> authors_off;
    // The code process's build the snippets were compiled for; for any other their code counts for nothing.
    std::string build;
    uint8_t processor = compiler::kHostProcessor;
    bool operator==(const SessionState&) const = default;
};
// The parts of it that change and are saved each on its own: all the snippets, or the last one, which is new.
enum class SessionPart : uint8_t { Snippets, LastSnippet, Disabled, Systems };

// The code process's state for the Clang CLI, and what happened since its last look. Of the session it carries the sources and the disabled behaviors.
struct StatusReport {
    uint8_t state = 0;
    int32_t pid = 0;
    uint64_t starts = 0;
    SessionState session;
    std::vector<std::string> notices;
    // The code process's resident memory in bytes, as it last measured it.
    uint64_t resident = 0;
};

struct Hello {
    std::string build;
    // The program and its libraries: agents' code may use what they export.
    std::vector<std::string> exports;
};

struct OpenRequest {
    std::vector<std::string> exports;
    // How long one compile may take.
    uint32_t deadline_ms = 0;
    // The number its first compile gets: the code process may have code with the ones before.
    uint32_t first_number = 1;
    uint8_t processor = 0; // 0 this machine, 1 another x64, 2 another arm64.
    bool reuse = false; // Keep that processor's existing session when its inputs match.
};

struct CompiledCode {
    uint64_t id = 0;
    bool ok = false;
    // Clang's errors and warnings.
    std::string diagnostics;
    // A compiler::Code.
    std::vector<std::byte> code;
    // Nothing compiles any more: the compiler couldn't take in the session's code, which has to be compiled again.
    bool lost = false;
    // Snippets of the board compiled again: those this one uses, which start before it, and those that use what it changes.
    std::vector<std::vector<std::byte>> first, users;
    // The board's components it gives other fields, and the code that doesn't fit them.
    std::vector<TypeDesc> changed;
    std::vector<compiler::Unfit> unfit;
    // The number its next compile gets.
    uint32_t next_number = 1;
    std::string target_build;
};

struct AgainRequest {
    uint64_t id = 0;
    std::vector<uint32_t> snippets;
};

// Where among the copies its own is prepared, and which system it is by its name there.
struct RunRequest {
    uint32_t place = 0;
    std::string system;
};

// The compiler::Code of a snippet, and of the board's snippets that start again before and after it.
struct StartRequest {
    uint64_t id = 0;
    std::vector<std::byte> code;
    std::vector<std::vector<std::byte>> first, users;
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
    // From the board process: the components that agents' code gave the board, and the snippets that go on running.
    std::vector<compiler::Component> components;
    std::vector<uint32_t> running;
};

struct CompileResult {
    uint64_t id = 0;
    bool ok = false;
    std::string diagnostics;
    // What the snippet and its run-once code printed, and how many of its systems run once.
    std::string output;
    uint32_t once = 0;
    // What it registered, in order; nothing unless it started.
    Registered registered;
};

// A system's code and the entity it belongs to, as they lie in the message. One that runs once, or that nothing is known of yet, has the turn alone.
struct SystemToRun {
    uint64_t behavior = 0, queries = 0;
    Id entity;
    bool once = false, alone = false;
};

// What came of it: why it did not finish (empty if it did), its commands, what it printed and how many nanoseconds it took.
struct SystemOutcome {
    std::string error;
    std::vector<std::byte> commands;
    std::string output;
    uint64_t took = 0;
    // From one that takes queries and had the turn alone, once the board has all their types: what it reads and writes.
    std::optional<SystemAccess> takes;
};

void put_outcome(Writer& w, const SystemOutcome& m);
SystemOutcome get_outcome(Reader& r);

// The Clang CLI's status question; each agent has its own place in the notices.
struct AskRequest {
    uint16_t agent = 0;
};

std::vector<std::byte> encode(const AskRequest& m);
std::vector<std::byte> encode(const Hello& m);
std::vector<std::byte> encode(const OpenRequest& m);
std::vector<std::byte> encode(const CompiledCode& m);
std::vector<std::byte> encode(const AgainRequest& m);
std::vector<std::byte> encode(const RunRequest& m);
std::vector<std::byte> encode(const StartRequest& m);
std::vector<std::byte> encode(const LoadResult& m);
std::vector<std::byte> encode(const CompileRequest& m);
std::vector<std::byte> encode(const CompileResult& m);
std::vector<std::byte> encode(const StatusReport& m);
std::vector<std::byte> encode(const ObserverRound& m);
std::vector<std::byte> encode(const ObserversOutcome& m);
std::vector<std::byte> encode(const World::Mirrored& m);
bool decode(std::span<const std::byte> b, World::Mirrored& m);
bool decode(std::span<const std::byte> b, AskRequest& m);
bool decode(std::span<const std::byte> b, ObserverRound& m);
bool decode(std::span<const std::byte> b, ObserversOutcome& m);

using compiler::get_desc;
using compiler::put_desc;
void put_how_often(Writer& w, HowOften h);
HowOften get_how_often(Reader& r);
void put_place(Writer& w, const World::Place& p);
World::Place get_place(Reader& r);
void put_observer(Writer& w, const ObserverEntry& o);
ObserverEntry get_observer(Reader& r);
void put_on_ipads(Writer& w, const OnIPads& all);
OnIPads get_on_ipads(Reader& r);
void put_registered(Writer& w, const Registered& m);
Registered get_registered(Reader& r);
bool decode(std::span<const std::byte> b, Hello& m);
bool decode(std::span<const std::byte> b, OpenRequest& m);
bool decode(std::span<const std::byte> b, CompiledCode& m);
bool decode(std::span<const std::byte> b, AgainRequest& m);
bool decode(std::span<const std::byte> b, RunRequest& m);
bool decode(std::span<const std::byte> b, StartRequest& m);
bool decode(std::span<const std::byte> b, LoadResult& m);
bool decode(std::span<const std::byte> b, CompileRequest& m);
bool decode(std::span<const std::byte> b, CompileResult& m);
bool decode(std::span<const std::byte> b, StatusReport& m);

// The descriptors the code process starts with, in this order from kFirstFd.
enum : int { kFirstFd = 3, kWorldFd = kFirstFd, kTurnsFd, kCodeFd, kControlFd };
// Those of the agent process after the board's memory: its systems' copies, and its socket.
enum : int { kCopiesFd = kWorldFd + 1, kAgentSocketFd };

} // namespace dv::code_process
