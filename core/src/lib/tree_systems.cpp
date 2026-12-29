#include "davinci/lib/tree_systems.hpp"

#include <algorithm>
#include <iterator>
#include <optional>

#include "davinci/bytes.hpp"
#include "davinci/payloads.hpp"

namespace dv {

namespace {

using SystemInfo = World::SystemInfo;
using Phase = World::Phase;
using List = std::vector<SystemInfo>;

// DaVinci's own that a machine's tree can have, in the order a step runs them.
constexpr struct Own {
    const char* name;
    Phase phase;
    // Only a machine with a screen, a Pencil and fingers has a use for it.
    bool ipads_only = false;
} kOwn[] = {
    {"dv.order.made", Phase::Receive},
    {"dv.lifetime", Phase::Systems},
    {"dv.text.layout", Phase::Systems},
    {"dv.ink.shape", Phase::Systems},
    {"dv.video.clock", Phase::Systems},
    {"dv.parent_gone", Phase::Observers},
    {"dv.order", Phase::Observers},
    {"dv.held", Phase::Observers, true},
    {"dv.ink.cut.apply", Phase::Observers, true},
    {"dv.text.changed", Phase::Publish},
    {"dv.derive", Phase::Publish},
    {"dv.scene", Phase::Publish, true},
    {"dv.render", Phase::Publish, true},
};

bool runs_on(const Own& own, MachineKind kind) { return kind == MachineKind::IPad || !own.ipads_only; }

const Own* own_named(const std::string& name) {
    const auto* found = std::find_if(std::begin(kOwn), std::end(kOwn), [&](const Own& own) { return own.name == name; });
    return found == std::end(kOwn) ? nullptr : found;
}

SystemInfo* find(List& list, const std::string& name) {
    const auto found = std::find_if(list.begin(), list.end(), [&](const SystemInfo& s) { return s.name == name; });
    return found == list.end() ? nullptr : &*found;
}

SystemInfo as_added(const Own& own) {
    SystemInfo s;
    s.name = own.name;
    s.phase = own.phase;
    return s;
}

void set_list(World& w, Id machine, const List& list) {
    Writer out;
    for (const SystemInfo& s : list) {
        out.str(s.name);
        out.u8(s.on);
        out.put(s.how_often.seconds);
    }
    w.set(machine, TreeSystems{list.empty() ? Hash128{} : w.payloads().put(out.buf().data(), out.size(), w.step_number())});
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

// Nothing while its bytes are on their way.
std::optional<List> read(World& w, Hash128 list) {
    if (!list) return List{};
    const PayloadBytes* bytes = w.payloads().fetch(list, w.step_number());
    return bytes ? std::optional<List>(read(*bytes)) : std::nullopt;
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

template <class Change> void change_one(World& w, Id machine, const std::string& name, Change&& change) {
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
        if (runs_on(own, kind) && !find(*list, own.name)) list->push_back(as_added(own));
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
        if (runs_on(own, kind)) names.push_back(own.name);
    return names;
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
    std::optional<List> list = read(w_, systems->list);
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

} // namespace tree_systems

bool World::system(Machine machine, const std::string& name) {
    if (is_this(*this, machine)) return system(name);
    std::optional<List> list = list_of(*this, machine.id);
    if (!list || find(*list, name)) return false;
    const bool ipad = has<IPad>(machine.id);
    const Own* own = own_named(name);
    if (!own || !runs_on(*own, ipad ? MachineKind::IPad : MachineKind::Node)) {
        report("DaVinci's library has no system or observer named %s for %s's tree", name.c_str(), ipad ? "an iPad" : "a node");
        return false;
    }
    list->push_back(as_added(*own));
    set_list(*this, machine.id, *list);
    return true;
}

void World::set_how_often(Machine machine, const std::string& name, HowOften how_often) {
    if (is_this(*this, machine)) return set_how_often(name, how_often);
    if (how_often.once) return report("system %s is DaVinci's own and goes on running, so it can't be told to run once", name.c_str());
    change_one(*this, machine.id, name, [&](List&, SystemInfo& s) { s.how_often = how_often; });
}

void World::enable_system(Machine machine, const std::string& name, bool on) {
    if (is_this(*this, machine)) return enable_system(name, on);
    change_one(*this, machine.id, name, [&](List&, SystemInfo& s) { s.on = on; });
}

void World::remove_system(Machine machine, const std::string& name) {
    if (is_this(*this, machine)) return stop_system(name);
    change_one(*this, machine.id, name, [](List& list, SystemInfo& s) { list.erase(list.begin() + (&s - list.data())); });
}

std::vector<World::SystemInfo> World::systems(Machine machine) {
    if (is_this(*this, machine)) return systems();
    return list_of(*this, machine.id).value_or(List{});
}

} // namespace dv
