#pragma once
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "agent/host.hpp"
#include "davinci/lib/tree_systems.hpp"

namespace dv::code_process {

// Agents' own systems and observers in the trees of iPads, whose WebAssembly the session has. They run there; here is only the list of each tree.
class MachineSystems {
public:
    MachineSystems(World& w, Host& host) : w_(w), host_(host) {}

    // What was asked for another machine's tree; what can't go there is reported with the reason.
    void change(const Registered& asked, uint16_t agent);
    // The snippets whose code runs there, without what the agent's `asked` replaces.
    std::set<uint32_t> snippets(const Registered& asked, uint16_t agent) const;
    // The session's code changed, such as for a component's new fields, so every list has to follow.
    void all_behind();
    // Once a step: each list that is behind gets the code that the session has now, and what an agent wrote is off there too while the agent is switched off.
    void follow();
    // Once a step: the author of what crashed or ran too long hears so.
    void tell_ended();

private:
    // One to put into a tree.
    struct New {
        Id machine;
        std::string name;
        uint64_t behavior = 0;
        HowOften how_often;
        bool replaces = false, observer = false, asynchronous = false;
        const ObserverEntry* observation = nullptr;
    };
    void put(const SystemEntry& s, uint16_t agent);
    // Why it can't go there, or empty.
    std::string put(const New& n, uint16_t agent);
    bool follow(Id machine);
    std::optional<std::pair<uint32_t, compiler::Code>> compiled(const New& n) const;
    // Has the code's components on the board before its payload.
    Hash128 store(const compiler::Code& code, Id machine);
    bool native_bundle(const compiler::Code& code, Id machine, tree_systems::Listed& system, std::string* why = nullptr);

    // A machine's list as it was last looked at, and which of its systems had ended.
    struct Seen {
        Hash128 list;
        std::set<std::pair<std::string, uint64_t>> ended;
    };

    World& w_;
    Host& host_;
    std::map<uint64_t, Seen> seen_;
    std::vector<uint16_t> authors_off_;
    // The machines whose lists still have to follow, one that isn't here yet as soon as it is.
    std::set<uint64_t> behind_;
};

} // namespace dv::code_process
