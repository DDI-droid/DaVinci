#include "agent/machine_systems.hpp"

#include <algorithm>

#include "agent/agent_components.hpp"
#include "davinci/payloads.hpp"

namespace dv::code_process {

namespace {

using tree_systems::Listed;
using List = std::vector<Listed>;

constexpr const char* kNoProcess = "an asynchronous system has a process of its own beside the steps, which an iPad doesn't have; give it to the main node";
constexpr const char* kGoesOn = "a system in an iPad's tree goes on running, so none there runs once; run it on the main node";

template <class All, class T> bool contains(const All& all, const T& value) { return std::find(all.begin(), all.end(), value) != all.end(); }

bool is_davincis(const World& w, const std::string& name) {
    const std::vector<World::LibraryInfo> library = w.library();
    return std::any_of(library.begin(), library.end(), [&](const World::LibraryInfo& own) { return own.name == name; });
}

std::string whose(const Listed& s, uint16_t agent) {
    if (!s.code) return "DaVinci's own";
    return s.author.agent == agent ? "one of yours" : "one of agent " + std::to_string(s.author.agent) + "'s";
}

std::string not_put(const std::string& what, Id machine, const std::string& why) {
    return what + " is not put into the tree of machine " + std::to_string(machine.v) + ": " + why;
}

} // namespace

void MachineSystems::change(const Registered& asked, uint16_t agent) {
    using Ask = SystemEntry::Ask;
    for (const SystemEntry& s : asked.systems) {
        const Machine machine{s.machine};
        if (!s.machine) continue;
        if (s.ask == Ask::Start) w_.system(machine, s.name);
        else if (s.ask == Ask::SetHowOften) w_.set_how_often(machine, s.name, s.how_often);
        else if (s.ask == Ask::Enable) w_.enable_system(machine, s.name, s.on);
        else if (s.ask == Ask::Remove) w_.remove_system(machine, s.name);
        else put(s, agent);
    }
    for (const ObserverEntry& o : asked.observers) {
        if (!o.machine) continue;
        const std::string why = put(New{.machine = o.machine, .name = o.name, .behavior = o.behavior, .observer = true}, agent);
        if (!why.empty()) w_.report("%s", not_put("observer " + o.name, o.machine, why).c_str());
    }
}

void MachineSystems::put(const SystemEntry& s, uint16_t agent) {
    const std::string why = s.asynchronous     ? kNoProcess
                            : s.how_often.once ? kGoesOn
                                               : put(New{s.machine, s.name, s.behavior, s.how_often, s.ask == SystemEntry::Ask::Replace}, agent);
    if (why.empty()) return;
    const std::string all = not_put("system " + s.name, s.machine, why);
    if (!s.awaited() || !host_.once_ran(s.behavior, all + "\n")) w_.report("%s", all.c_str());
}

// An observer that its own agent hands in again is replaced, as on the main node.
std::string MachineSystems::put(const New& n, uint16_t agent) {
    if (!w_.alive(n.machine) || !w_.has<IPad>(n.machine)) return "agents' code runs on the main node and on iPads so far, and this is no iPad";
    std::optional<List> list = tree_systems::list(w_, n.machine);
    if (!list) return "the list of its systems is still being read; send this again";
    auto s = std::find_if(list->begin(), list->end(), [&](const Listed& each) { return each.name == n.name; });
    const bool there = s != list->end(), replaces = n.replaces || (there && n.observer && s->code && s->author.agent == agent);
    if (const char* why = tree_systems::fixed_there(n.name)) return std::string("agents' code can't change it: ") + why;
    if (const std::string why = tree_systems::not_in_tree(n.name); !there && !why.empty() && is_davincis(w_, n.name)) return why;
    if (replaces && !there) return "there is none of that name to replace";
    if (replaces && !s->code && s->phase == World::Phase::Observers) return "there is no system named " + n.name + " there to replace: it is one of DaVinci's observers";
    if (there && !replaces) return "the name is taken there by " + whose(*s, agent) + "; give this one another name, or change that one with replace_system";
    const auto code = compiled(n);
    if (!code) return "it was not compiled for an iPad: its code is a function or a lambda of a snippet, named where the call stands";
    const Hash128 stored = store(code->second);
    if (!stored) return "the board can't have a component that it uses";
    if (!there) {
        s = list->insert(list->end(), Listed{});
        s->name = n.name;
        s->how_often = n.how_often;
    }
    s->code = stored;
    s->snippet = code->first;
    s->since = w_.step_number();
    s->author.agent = agent;
    s->author_on = w_.author_enabled(agent);
    s->why.clear();
    tree_systems::set_list(w_, n.machine, *list);
    return {};
}

// The newest snippet that puts this code into a tree by this name: the one that defines it, or one that uses that.
std::optional<std::pair<uint32_t, compiler::IPadCode>> MachineSystems::compiled(const New& n) const {
    const std::vector<KeptSnippet>& all = host_.session().snippets;
    uint32_t defines = 0;
    for (const KeptSnippet& s : all)
        if (contains(s.behaviors, n.behavior) || contains(s.functions, n.behavior)) defines = s.id;
    for (auto s = all.rbegin(); defines && s != all.rend(); ++s) {
        compiler::Code code;
        if (!contains(s->on_ipads, n.name) || !compiler::decode(s->code, code)) continue;
        const bool uses = std::any_of(code.uses.begin(), code.uses.end(), [&](const compiler::Use& u) { return u.id == defines; });
        if (uses || s->id == defines) return std::pair(s->id, std::move(code.ipad));
    }
    return std::nullopt;
}

Hash128 MachineSystems::store(const compiler::IPadCode& code) {
    for (const TypeDesc& d : code.components)
        if (bring_type(w_, d) == kNoType) return {};
    return w_.payloads().put(code.module.data(), code.module.size(), w_.step_number());
}

// What is refused replaces nothing, so a system goes only by replace_system.
std::set<uint32_t> MachineSystems::snippets(const Registered& asked, uint16_t agent) const {
    std::set<uint32_t> ids;
    w_.query<const TreeSystems>().each([&](Id machine, const TreeSystems& systems) {
        const auto replaced = [&](const Listed& s) {
            const auto by = [&](const SystemEntry& e) { return e.ask == SystemEntry::Ask::Replace && e.machine == machine && e.name == s.name; };
            const auto heard_by = [&](const ObserverEntry& e) { return s.author.agent == agent && e.machine == machine && e.name == s.name; };
            return std::any_of(asked.systems.begin(), asked.systems.end(), by) || std::any_of(asked.observers.begin(), asked.observers.end(), heard_by);
        };
        for (const Listed& s : tree_systems::read(w_, systems.list).value_or(List{}))
            if (s.code && !s.crashed && !replaced(s)) ids.insert(s.snippet);
    });
    return ids;
}

template <class Change> void MachineSystems::change_each(Change&& change) {
    std::vector<std::pair<Id, List>> lists;
    w_.query<const TreeSystems>().each([&](Id machine, const TreeSystems& systems) { lists.emplace_back(machine, tree_systems::read(w_, systems.list).value_or(List{})); });
    for (const auto& [machine, had] : lists) {
        List now = had;
        for (Listed& s : now)
            if (s.code) change(s);
        if (now != had) tree_systems::set_list(w_, machine, now);
    }
}

void MachineSystems::follow_code() {
    change_each([&](Listed& s) {
        const std::vector<KeptSnippet>& all = host_.session().snippets;
        const auto from = std::find_if(all.begin(), all.end(), [&](const KeptSnippet& each) { return each.id == s.snippet; });
        compiler::Code code;
        if (from == all.end() || !contains(from->on_ipads, s.name) || !compiler::decode(from->code, code)) return;
        if (const Hash128 now = store(code.ipad)) s.code = now;
    });
}

void MachineSystems::follow_authors() {
    if (authors_off_ == w_.authors_off()) return;
    authors_off_ = w_.authors_off();
    change_each([&](Listed& s) { s.author_on = w_.author_enabled(s.author.agent); });
}

// What had ended before this board opened was told then.
void MachineSystems::tell_ended() {
    w_.query<const TreeSystems>().each([&](Id machine, const TreeSystems& systems) {
        const auto had = seen_.find(machine.v);
        if (had != seen_.end() && had->second.list == systems.list) return;
        const std::optional<List> list = tree_systems::read(w_, systems.list);
        if (!list) return;
        Seen now{systems.list, {}};
        for (const Listed& s : *list) {
            if (!s.crashed) continue;
            now.ended.emplace(s.name, s.since);
            if (had == seen_.end() || had->second.ended.contains({s.name, s.since})) continue;
            host_.tell(s.author.agent, s.name + " is off on iPad " + std::to_string(machine.v) + " until corrected code is handed in for it: " + s.why);
        }
        seen_[machine.v] = std::move(now);
    });
}

} // namespace dv::code_process
