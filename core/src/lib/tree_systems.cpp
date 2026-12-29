#include "davinci/lib/tree_systems.hpp"

#include <algorithm>
#include <iterator>
#include <optional>
#include <string_view>

#include "davinci/bytes.hpp"
#include "davinci/payloads.hpp"

namespace dv {

namespace {

using SystemInfo = World::SystemInfo;
using Phase = World::Phase;
using List = std::vector<SystemInfo>;

constexpr const char* kSeesEveryStep = "it has to see every step";
constexpr const char* kRunsAgentsCode = "it runs agents' code";
constexpr std::pair<std::string_view, const char*> kFixed[] = {
    {"dv.code_process", kRunsAgentsCode}, {"dv.code_process.observers", kRunsAgentsCode}, {"dv.payloads", kSeesEveryStep},
    {"dv.text.changed", kSeesEveryStep},  {"dv.derive", kSeesEveryStep},                  {"dv.save", kSeesEveryStep},
    {"dv.load", "it reads the board's files"}, {World::kRunning, kRunsAgentsCode},
};

// What brings a machine its list.
constexpr std::string_view kBeforeTheList[] = {"dv.network", "dv.sync", "dv.sync.send", "dv.payloads", "dv.load", World::kRunning};

// DaVinci's own that a machine's tree can have, in the order a step runs them.
constexpr struct Own {
    const char* name;
    Phase phase;
    // Only an iPad gets it when it joins: it is for a screen, a Pencil and fingers.
    bool ipads_only = false;
} kOwn[] = {
    {"dv.order.made", Phase::Receive},
    {"dv.receive_events", Phase::Receive},
    {"dv.streams", Phase::Systems},
    {"dv.lifetime", Phase::Systems},
    {"dv.text.layout", Phase::Systems},
    {"dv.ink.shape", Phase::Systems},
    {"dv.video.clock", Phase::Systems},
    {"dv.lasso", Phase::Systems, true},
    {"dv.selection", Phase::Systems, true},
    {"dv.parent_gone", Phase::Observers},
    {"dv.order", Phase::Observers},
    {"dv.held", Phase::Observers, true},
    {"dv.ink.cut.apply", Phase::Observers, true},
    {"dv.selection.tool", Phase::Observers, true},
    {"dv.text.changed", Phase::Publish},
    {"dv.derive", Phase::Publish},
    {"dv.send_events", Phase::Publish},
    {"dv.streams.changed", Phase::Publish},
    {"dv.scene", Phase::Publish, true},
    {"dv.render", Phase::Publish, true},
};

bool comes_with(const Own& own, MachineKind kind) { return kind == MachineKind::IPad || !own.ipads_only; }

const Own* own_named(const std::string& name) {
    const auto* found = std::find_if(std::begin(kOwn), std::end(kOwn), [&](const Own& own) { return own.name == name; });
    return found == std::end(kOwn) ? nullptr : found;
}

SystemInfo* find(List& list, const std::string& name) {
    const auto found = std::find_if(list.begin(), list.end(), [&](const SystemInfo& s) { return s.name == name; });
    return found == list.end() ? nullptr : &*found;
}

// Unless it is there.
void put_own(List& list, const Own& own) {
    if (find(list, own.name)) return;
    const auto next = std::find_if(list.begin(), list.end(), [&](const SystemInfo& s) { return own_named(s.name) > &own; });
    SystemInfo& s = *list.insert(next, SystemInfo{});
    s.name = own.name;
    s.phase = own.phase;
}

void set_list(World& w, Id machine, const List& list) {
    Writer out;
    for (const SystemInfo& s : list) {
        out.str(s.name);
        out.u8(s.on);
        out.put(s.how_often.seconds);
    }
    w.set(machine, TreeSystems{w.payloads().put(out.buf().data(), out.size(), w.step_number())});
}

List read(const PayloadBytes& bytes) {
    List list;
    for (Reader in(bytes); !in.done();) {
        SystemInfo& s = list.emplace_back();
        s.name = in.str();
        s.on = in.u8() != 0;
        s.how_often.seconds = in.get<double>();
        if (const Own* own = own_named(s.name)) s.phase = own->phase;
    }
    return list;
}

// Nothing while its bytes are on their way. The fixed ones are always in it.
std::optional<List> read(World& w, Hash128 named) {
    const PayloadBytes* bytes = named ? w.payloads().fetch(named, w.step_number()) : nullptr;
    if (named && !bytes) return std::nullopt;
    List list = bytes ? read(*bytes) : List{};
    for (const Own& own : kOwn)
        if (tree_systems::fixed(own.name)) put_own(list, own);
    return list;
}

// Why there is no list to read or change is reported.
std::optional<List> list_of(World& w, Id machine) {
    const TreeSystems* systems = w.get<TreeSystems>(machine);
    if (!systems) {
        w.report("entity %llx is no machine whose tree has systems", (unsigned long long)machine.v);
        return std::nullopt;
    }
    std::optional<List> list = read(w, systems->list);
    if (!list) w.report("the systems of machine %llx are on their way; try again in a step", (unsigned long long)machine.v);
    return list;
}

// Why not is reported.
bool changeable(World& w, const std::string& name) {
    const bool before = std::find(std::begin(kBeforeTheList), std::end(kBeforeTheList), name) != std::end(kBeforeTheList);
    const char* why = before ? "a machine needs it before its list can arrive" : tree_systems::fixed(name);
    if (why) w.report("agents' code can't change system %s: %s", name.c_str(), why);
    return !why;
}

template <class Change> void change_one(World& w, Id machine, const std::string& name, Change&& change) {
    if (!changeable(w, name)) return;
    std::optional<List> list = list_of(w, machine);
    if (!list) return;
    SystemInfo* s = find(*list, name);
    if (!s) return w.report("there is no system named %s in the tree of machine %llx to change", name.c_str(), (unsigned long long)machine.v);
    change(*list, *s);
    set_list(w, machine, *list);
}

// The main node's world is its own tree.
bool is_this(const World& w, Machine machine) { return machine.id == kMainMachine && w.alive(kMainMachine); }

void put_davincis(World& w, Id machine, MachineKind kind) {
    std::optional<List> list = list_of(w, machine);
    if (!list) return;
    for (const Own& own : kOwn)
        if (comes_with(own, kind)) put_own(*list, own);
    set_list(w, machine, *list);
}

void stop(World& w, const std::string& name) {
    w.stop_system(name);
    w.stop_observer(name);
}

} // namespace

namespace tree_systems {

std::vector<std::string> davincis(MachineKind kind) {
    std::vector<std::string> names;
    for (const Own& own : kOwn)
        if (comes_with(own, kind)) names.push_back(own.name);
    return names;
}

const char* fixed(const std::string& name) {
    const auto* found = std::find_if(std::begin(kFixed), std::end(kFixed), [&](const auto& s) { return s.first == name; });
    return found == std::end(kFixed) ? nullptr : found->second;
}

void install(World& w) {
    if (!w.has_observer("on_join_ipad")) w.on_add<IPad>("on_join_ipad", [](World& w, Id machine) { put_davincis(w, machine, MachineKind::IPad); });
    if (!w.has_observer("on_join_node")) w.on_add<Node>("on_join_node", [](World& w, Id machine) { put_davincis(w, machine, MachineKind::Node); });
}

void open(World& w) {
    w.query<const TreeSystems>().each([&](Id, const TreeSystems& systems) { w.payloads().fetch(systems.list, w.step_number()); });
}

Follower::Follower(World& w) : w_(w) {
    for (const Own& own : kOwn) stop(w_, own.name);
}

void Follower::follow(Id machine) {
    const TreeSystems* systems = w_.alive(machine) ? w_.get<TreeSystems>(machine) : nullptr;
    if (!systems || systems->list == list_) return;
    std::optional<List> list = dv::read(w_, systems->list);
    if (!list) return;
    list_ = systems->list;
    for (const Own& own : kOwn) {
        const SystemInfo* s = find(*list, own.name);
        if (!s || !s->on) {
            stop(w_, own.name);
            continue;
        }
        w_.system(s->name);
        if (w_.how_often(s->name) != s->how_often) w_.set_how_often(s->name, s->how_often);
    }
}

std::optional<std::vector<Listed>> read(World&, Hash128) { return std::vector<Listed>(1); }
std::optional<std::vector<Listed>> list(World&, Id) { return std::vector<Listed>(); }
void set_list(World&, Id, const std::vector<Listed>&) {}

} // namespace tree_systems

bool World::system(Machine machine, const std::string& name) {
    if (is_this(*this, machine)) return system(name);
    if (asks(machine)) {
        ask(machine, SystemAsk::Kind::Start, name);
        return true;
    }
    std::optional<List> list = list_of(*this, machine.id);
    if (!list) return false;
    if (const SystemInfo* had = find(*list, name)) {
        report("%s is already in the tree of machine %llx and %s: it is DaVinci's own", name.c_str(), (unsigned long long)machine.id.v, had->on ? "on" : "switched off");
        return false;
    }
    if (!changeable(*this, name)) return false;
    const Own* own = own_named(name);
    if (!own) {
        report("DaVinci has no system or observer named %s for the tree of another machine", name.c_str());
        return false;
    }
    put_own(*list, *own);
    set_list(*this, machine.id, *list);
    return true;
}

void World::set_how_often(Machine machine, const std::string& name, HowOften how_often) {
    if (is_this(*this, machine)) return set_how_often(name, how_often);
    if (asks(machine)) {
        ask(machine, SystemAsk::Kind::SetHowOften, name).how_often = how_often;
        return;
    }
    if (how_often.once) return report("system %s is DaVinci's own and goes on running, so it can't be told to run once", name.c_str());
    change_one(*this, machine.id, name, [&](List&, SystemInfo& s) { s.how_often = how_often; });
}

void World::enable_system(Machine machine, const std::string& name, bool on) {
    if (is_this(*this, machine)) return enable_system(name, on);
    if (asks(machine)) {
        ask(machine, SystemAsk::Kind::Enable, name).on = on;
        return;
    }
    change_one(*this, machine.id, name, [&](List&, SystemInfo& s) { s.on = on; });
}

void World::remove_system(Machine machine, const std::string& name) {
    if (is_this(*this, machine)) return stop_system(name);
    if (asks(machine)) {
        ask(machine, SystemAsk::Kind::Remove, name);
        return;
    }
    change_one(*this, machine.id, name, [](List& list, SystemInfo& s) { list.erase(list.begin() + (&s - list.data())); });
}

std::vector<World::SystemInfo> World::systems(Machine machine) {
    if (is_this(*this, machine)) return systems();
    return list_of(*this, machine.id).value_or(List{});
}

World::SystemAsk& World::ask(Machine machine, SystemAsk::Kind kind, const std::string& name) {
    SystemAsk& a = ask(kind, name);
    a.machine = machine.id;
    return a;
}

void World::system(Machine, std::string, SystemFn, HowOften) {}
void World::system(Machine, std::string, SystemFn, Asynchronous) {}
void World::replace_system(Machine, const std::string&, SystemFn) {}
void World::observe(Machine, TypeId, std::string, ObserverFn) {}

} // namespace dv
