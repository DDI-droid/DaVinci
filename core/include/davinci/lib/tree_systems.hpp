#pragma once
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "davinci/framework.hpp"
#include "davinci/world.hpp"

// The systems of a machine's tree: a list on the machine's entity, saved and synced like any component, that says what runs on that machine, over that tree only.
namespace dv {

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

// The main node's two observers that put them there when a machine joins the board for the first time, on_join_ipad and on_join_node.
void install(World& w);

// Has every machine's list read from the board's files as it opens, so that none is still on its way when it is changed.
void open(World& w);

// On a machine: makes what runs there be what the list in its tree says.
class Follower {
public:
    // Until the list is here none of them runs, also not one that is added later.
    explicit Follower(World& w);
    void follow(Id machine);

private:
    World& w_;
    // The one it runs by, once there is one.
    std::optional<Hash128> list_;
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
