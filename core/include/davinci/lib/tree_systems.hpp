#pragma once
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "davinci/framework.hpp"
#include "davinci/ipad_code/ipad_code.hpp"
#include "davinci/world.hpp"

// The systems of a machine's tree: a list on the machine's entity, saved and synced like any component, that says what runs on that machine, over that tree only.
namespace dv {

class PayloadBytes;

// On each machine's entity but the main node's.
struct TreeSystems {
    // Payload: the systems and observers, by name, each with its settings.
    Hash128 list;
};

namespace tree_systems {

// DaVinci's own that a machine of this kind gets when it joins. The network and sync with the payloads they bring run from the start.
std::vector<std::string> davincis(MachineKind kind);

// Why agents' code can't change this one of DaVinci's systems, on any machine; null for all others. DaVinci's own C++ can.
const char* fixed(const std::string& name);

// The same in the tree of another machine, which also needs some of them before its list is there.
const char* fixed_there(const std::string& name);

// Why a machine's tree has none of DaVinci's own by this name, or empty.
std::string not_in_tree(const std::string& name);

// The main node's two observers that put them there when a machine joins the board for the first time, on_join_ipad and on_join_node.
void install(World& w);

// One of them, with what the machine needs to run an agent's own.
struct Listed : World::SystemInfo {
    // Its WebAssembly, a payload; none for one of DaVinci's own.
    Hash128 code;
    // A node's native code metadata and the behavior within the library.
    std::vector<std::byte> native, observer;
    std::vector<Hash128> libraries;
    uint64_t behavior = 0;
    // The snippet of the board's session that brought it, and the step it was handed in, which tells it from the same code before it.
    uint32_t snippet = 0;
    uint64_t since = 0;
    // What ended it on that machine, if it crashed there.
    std::string why;
    bool runs() const { return on && author_on && !crashed; }
    bool operator==(const Listed&) const = default;
};

// Nothing while its bytes are on their way.
std::optional<std::vector<Listed>> read(World& w, Hash128 list);
// The list of a machine; why there is none to read or change is reported.
std::optional<std::vector<Listed>> list(World& w, Id machine);
void set_list(World& w, Id machine, const std::vector<Listed>& list);

// Whether a payload that starts with these bytes is such a list, and the code that one names.
bool is_list(std::span<const std::byte> start);
std::vector<Hash128> code_in(std::span<const std::byte> list);

// Has every machine's list read from the board's files as it opens, so that none is still on its way when it is changed.
void open(World& w);

// On a machine: makes what runs there be what the list in its tree says.
class Follower {
public:
    using RunCode = decltype(&ipad_code::add);
    // Until the list is here none of them runs, also not one that is added later.
    Follower(World& w, RunCode run_code);
    void follow(Id machine);

private:
    // An agent's own that runs here: which one, and what ended it, if anything did.
    struct Running {
        Hash128 code;
        uint64_t since = 0;
        std::shared_ptr<std::string> ended = std::make_shared<std::string>();
        // Whether it came to run here at all.
        bool added = false;
        bool is(const Listed& s) const { return s.code == code && s.since == since; }
    };
    void leave_out_agents(const std::vector<Listed>& list);
    void follow_davincis(const std::vector<Listed>& list);
    bool follow_agents(const std::vector<Listed>& list);
    const PayloadBytes* code_of(const Listed& s);
    std::map<std::string, Running>::iterator run(const Listed& s, const PayloadBytes& code, const std::string& next);
    void take_away(const std::string& name);
    bool any_ended() const;

    World& w_;
    RunCode run_code_;
    // The one it runs by, once there is one; none while some of its code is on its way.
    std::optional<Hash128> list_;
    std::map<std::string, Running> agents_;
};

} // namespace tree_systems

// For a system that follows what each step changes: whether a step went by without it, after which it looks at everything again.
class MissedSteps {
public:
    explicit MissedSteps(const World& w) : next_(w.step_number()) {}
    bool operator()(const World& w) { return std::exchange(next_, w.step_number() + 1) != w.step_number(); }

private:
    uint64_t next_;
};

} // namespace dv

DV_FIELDS(dv::TreeSystems, list)
DV_SPARSE(dv::TreeSystems)
