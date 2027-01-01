#include "davinci/lib/tree_systems.hpp"

#include <algorithm>
#include <iterator>
#include <optional>
#include <string_view>

#include "davinci/bytes.hpp"
#include "davinci/payloads.hpp"

namespace dv {

namespace {

using tree_systems::Listed;
using Phase = World::Phase;
using List = std::vector<Listed>;

constexpr uint32_t kListMagic = 0x4C535644;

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
    {"dv.cursor", Phase::Systems, true},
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

template <class L> auto* find(L& list, const std::string& name) {
    const auto found = std::find_if(list.begin(), list.end(), [&](const Listed& s) { return s.name == name; });
    return found == list.end() ? nullptr : &*found;
}

// Unless it is there.
void put_own(List& list, const Own& own) {
    if (find(list, own.name)) return;
    const auto next = std::find_if(list.begin(), list.end(), [&](const Listed& s) {
        const Own* other = own_named(s.name);
        return other && other > &own;
    });
    Listed& s = *list.insert(next, Listed{});
    s.name = own.name;
    s.phase = own.phase;
}

List decoded(std::span<const std::byte> bytes) {
    List list;
    Reader in(bytes);
    for (in.u32(); !in.done();) {
        Listed& s = list.emplace_back();
        s.name = in.str();
        s.on = in.u8() != 0;
        s.how_often.seconds = in.get<double>();
        s.phase = Phase(in.u8());
        s.asynchronous = in.u8() != 0;
        s.code = in.get<Hash128>();
        if (!s.code) {
            if (!in.u8()) continue;
            s.author.agent = in.u16();
            s.since = in.u64();
            s.snippet = in.u32();
            s.behavior = in.u64();
            s.why = in.str();
            s.crashed = in.u8() != 0;
            const auto [observer, size] = in.bytes();
            if (size) s.observer.assign(observer, observer + size);
            continue;
        }
        s.snippet = in.u32();
        s.author.agent = in.u16();
        s.author_on = in.u8() != 0;
        s.since = in.u64();
        s.why = in.str();
        s.crashed = in.u8() != 0;
        s.behavior = in.u64();
        const auto [native, size] = in.bytes();
        if (size) s.native.assign(native, native + size);
        const auto [observer, observer_size] = in.bytes();
        if (observer_size) s.observer.assign(observer, observer + observer_size);
        for (uint32_t n = in.u32(); n && !in.done(); --n) s.libraries.push_back(in.get<Hash128>());
    }
    return list;
}

// Why not is reported.
bool changeable(World& w, const std::string& name) {
    const char* why = tree_systems::fixed_there(name);
    if (why) w.report("agents' code can't change system %s: %s", name.c_str(), why);
    return !why;
}

template <class Change> void change_one(World& w, Id machine, const std::string& name, Change&& change) {
    if (!changeable(w, name)) return;
    std::optional<List> list = tree_systems::list(w, machine);
    if (!list) return;
    Listed* s = find(*list, name);
    if (!s) return w.report("there is no system named %s in the tree of machine %llx to change", name.c_str(), (unsigned long long)machine.v);
    change(*list, *s);
    tree_systems::set_list(w, machine, *list);
}

// The main node's world is its own tree.
bool is_this(const World& w, Machine machine) { return machine.id == kMainMachine && w.alive(kMainMachine); }

void put_davincis(World& w, Id machine, MachineKind kind) {
    std::optional<List> list = tree_systems::list(w, machine);
    if (!list) return;
    for (const Own& own : kOwn)
        if (comes_with(own, kind)) put_own(*list, own);
    tree_systems::set_list(w, machine, *list);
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

const char* fixed_there(const std::string& name) {
    const bool before = std::find(std::begin(kBeforeTheList), std::end(kBeforeTheList), name) != std::end(kBeforeTheList);
    return before ? "a machine needs it before its list can arrive" : fixed(name);
}

std::string not_in_tree(const std::string& name) {
    return own_named(name) ? std::string() : "DaVinci has no system or observer named " + name + " for the tree of another machine";
}

void install(World& w) {
    if (!w.has_observer("on_join_ipad")) w.on_add<IPad>("on_join_ipad", [](World& w, Id machine) { put_davincis(w, machine, MachineKind::IPad); });
    if (!w.has_observer("on_join_node")) w.on_add<Node>("on_join_node", [](World& w, Id machine) { put_davincis(w, machine, MachineKind::Node); });
}

// The fixed ones are always in it.
std::optional<List> read(World& w, Hash128 list) {
    const PayloadBytes* bytes = list ? w.payloads().fetch(list, w.step_number()) : nullptr;
    if (list && !bytes) return std::nullopt;
    List all = bytes ? decoded(*bytes) : List{};
    for (const Own& own : kOwn)
        if (fixed(own.name)) put_own(all, own);
    return all;
}

std::optional<List> list(World& w, Id machine) {
    const TreeSystems* systems = w.get<TreeSystems>(machine);
    if (!systems) {
        w.report("entity %llx is no machine whose tree has systems", (unsigned long long)machine.v);
        return std::nullopt;
    }
    std::optional<List> list = read(w, systems->list);
    if (!list) w.report("the systems of machine %llx are on their way; try again in a step", (unsigned long long)machine.v);
    return list;
}

void set_list(World& w, Id machine, const List& list) {
    Writer out;
    out.u32(kListMagic);
    for (const Listed& s : list) {
        out.str(s.name);
        out.u8(s.on);
        out.put(s.how_often.seconds);
        out.u8(uint8_t(s.phase));
        out.u8(s.asynchronous);
        out.put(s.code);
        if (!s.code) {
            out.u8(!s.why.empty());
            if (s.why.empty()) continue;
            out.u16(s.author.agent);
            out.u64(s.since);
            out.u32(s.snippet);
            out.u64(s.behavior);
            out.str(s.why);
            out.u8(s.crashed);
            out.bytes(s.observer.data(), s.observer.size());
            continue;
        }
        out.u32(s.snippet);
        out.u16(s.author.agent);
        out.u8(s.author_on);
        out.u64(s.since);
        out.str(s.why);
        out.u8(s.crashed);
        out.u64(s.behavior);
        out.bytes(s.native.data(), s.native.size());
        out.bytes(s.observer.data(), s.observer.size());
        out.u32(uint32_t(s.libraries.size()));
        for (Hash128 library : s.libraries) out.put(library);
    }
    w.set(machine, TreeSystems{w.payloads().put(out.buf().data(), out.size(), w.step_number())});
}

bool is_list(std::span<const std::byte> start) { return Reader(start).u32() == kListMagic; }

std::vector<Hash128> code_in(std::span<const std::byte> list) {
    std::vector<Hash128> code;
    for (const Listed& s : decoded(list)) {
        if (s.code) code.push_back(s.code);
        for (Hash128 library : s.libraries)
            if (library != s.code) code.push_back(library);
    }
    return code;
}

void open(World& w) {
    w.query<const TreeSystems>().each([&](Id, const TreeSystems& systems) { w.payloads().fetch(systems.list, w.step_number()); });
}

Follower::Follower(World& w, RunCode run_code) : w_(w), run_code_(run_code) {
    for (const Own& own : kOwn) stop(w_, own.name);
}

bool Follower::any_ended() const {
    return std::any_of(agents_.begin(), agents_.end(), [](const auto& a) { return !a.second.ended->empty(); });
}

// What ended here is written into the list, so the main node knows it and it stays off when this machine comes back.
void Follower::follow(Id machine) {
    const TreeSystems* systems = w_.alive(machine) ? w_.get<TreeSystems>(machine) : nullptr;
    if (!systems || (systems->list == list_ && !any_ended())) return;
    const Hash128 now = systems->list;
    std::optional<List> list = read(w_, now);
    if (!list) return;
    leave_out_agents(*list);
    follow_davincis(*list);
    list_ = follow_agents(*list) ? std::optional(now) : std::nullopt;
    if (!any_ended()) return;
    for (Listed& s : *list)
        if (const auto here = agents_.find(s.name); here != agents_.end() && here->second.is(s) && !here->second.ended->empty()) {
            s.why = *here->second.ended;
            s.crashed = !s.why.empty();
        }
    set_list(w_, machine, *list);
}

void Follower::follow_davincis(const List& list) {
    for (const Own& own : kOwn) {
        const Listed* s = find(list, own.name);
        if (!s || !s->runs()) stop(w_, own.name);
        // An agent's own takes its place once its code is here.
        if (!s || !s->runs() || s->code) continue;
        w_.system(s->name);
        if (w_.how_often(s->name) != s->how_often) w_.set_how_often(s->name, s->how_often);
    }
}

const PayloadBytes* Follower::code_of(const Listed& s) {
    for (Hash128 library : s.libraries)
        if (!w_.payloads().fetch(library, w_.step_number())) return nullptr;
    return w_.payloads().fetch(s.code, w_.step_number());
}

// Those that the list doesn't have any more, and those whose new code is here.
void Follower::leave_out_agents(const List& list) {
    std::erase_if(agents_, [&](const auto& a) {
        const Listed* s = find(list, a.first);
        const bool wanted = s && s->code && s->runs();
        const bool stays = wanted && (a.second.is(*s) || (a.second.ended->empty() && !code_of(*s)));
        if (!stays && a.second.added) take_away(a.first);
        return !stays;
    });
}

// From the last to the first, so that each goes before those after it. False while some code is on its way.
bool Follower::follow_agents(const List& list) {
    bool all = true;
    std::string next;
    for (auto s = list.rbegin(); s != list.rend(); ++s) {
        if (!s->code || !s->runs()) continue;
        auto here = agents_.find(s->name);
        const PayloadBytes* code = here == agents_.end() ? code_of(*s) : nullptr;
        if (code) here = run(*s, *code, next);
        all &= here != agents_.end() && here->second.is(*s);
        if (here == agents_.end() || !here->second.added || !w_.has_system(s->name)) continue;
        if (w_.how_often(s->name) != s->how_often) w_.set_how_often(s->name, s->how_often);
        if (!own_named(s->name)) next = s->name;
    }
    return all;
}

// One in the place of DaVinci's own runs where that one did.
std::map<std::string, Follower::Running>::iterator Follower::run(const Listed& s, const PayloadBytes& code, const std::string& next) {
    if (own_named(s.name)) stop(w_, s.name);
    const auto at = agents_.insert_or_assign(s.name, Running{s.code, s.since}).first;
    Running& here = at->second;
    const ipad_code::Place place = own_named(s.name) ? ipad_code::Place{{}, s.name} : ipad_code::Place{next, {}};
    const Author author{kLocalDevice, s.author.agent};
    *here.ended = run_code_ ? run_code_(w_, s.name, code, place, author, [ended = here.ended](const std::string& why) { *ended = why; })
                            : "this app can't run agents' code";
    here.added = here.ended->empty();
    return at;
}

void Follower::take_away(const std::string& name) {
    if (w_.has_system(name)) w_.stop_system(name);
    if (w_.has_observer(name)) w_.remove_observer(name, own_named(name) != nullptr);
}

} // namespace tree_systems

bool World::system(Machine machine, const std::string& name) {
    if (is_this(*this, machine)) return system(name);
    if (asks(machine)) {
        ask(machine, SystemAsk::Kind::Start, name);
        return true;
    }
    std::optional<List> list = tree_systems::list(*this, machine.id);
    if (!list) return false;
    if (const Listed* had = find(*list, name)) {
        const std::string whose = had->code ? "agent " + std::to_string(had->author.agent) + "'s" : "DaVinci's own";
        report("%s is already in the tree of machine %llx and %s: it is %s", name.c_str(), (unsigned long long)machine.id.v, had->runs() ? "on" : "switched off", whose.c_str());
        return false;
    }
    if (!changeable(*this, name)) return false;
    if (const std::string why = tree_systems::not_in_tree(name); !why.empty()) {
        report("%s", why.c_str());
        return false;
    }
    put_own(*list, *own_named(name));
    tree_systems::set_list(*this, machine.id, *list);
    return true;
}

void World::set_how_often(Machine machine, const std::string& name, HowOften how_often) {
    if (is_this(*this, machine)) return set_how_often(name, how_often);
    if (asks(machine)) {
        ask(machine, SystemAsk::Kind::SetHowOften, name).how_often = how_often;
        return;
    }
    if (how_often.once) return report("system %s goes on running in that machine's tree, so it can't be told to run once", name.c_str());
    change_one(*this, machine.id, name, [&](List&, Listed& s) { s.how_often = how_often; });
}

void World::enable_system(Machine machine, const std::string& name, bool on) {
    if (is_this(*this, machine)) return enable_system(name, on);
    if (asks(machine)) {
        ask(machine, SystemAsk::Kind::Enable, name).on = on;
        return;
    }
    change_one(*this, machine.id, name, [&](List&, Listed& s) { s.on = on; });
}

void World::remove_system(Machine machine, const std::string& name) {
    if (is_this(*this, machine)) return stop_system(name);
    if (asks(machine)) {
        ask(machine, SystemAsk::Kind::Remove, name);
        return;
    }
    change_one(*this, machine.id, name, [](List& list, Listed& s) {
        if (s.code && own_named(s.name)) {
            const std::string name = s.name;
            s = Listed{};
            s.name = name;
            s.phase = own_named(name)->phase;
        } else list.erase(list.begin() + (&s - list.data()));
    });
}

std::vector<World::SystemInfo> World::systems(Machine machine) {
    if (is_this(*this, machine)) return systems();
    const List list = tree_systems::list(*this, machine.id).value_or(List{});
    return {list.begin(), list.end()};
}

World::SystemAsk& World::ask(Machine machine, SystemAsk::Kind kind, const std::string& name) {
    SystemAsk& a = ask(kind, name);
    a.machine = machine.id;
    return a;
}

World::SystemAsk* World::ask_for(Machine machine, SystemAsk::Kind kind, const std::string& name, PlainCode code) {
    if (!asks(machine)) {
        const char* why = machine.id ? "only code that an agent hands in is compiled for another machine" : "that is no machine whose tree has systems";
        report("%s is not put into the tree of machine %llx: %s", name.c_str(), (unsigned long long)machine.id.v, why);
        return nullptr;
    }
    SystemAsk& a = ask(machine, kind, name);
    a.code = code;
    return &a;
}

void World::system(Machine machine, std::string name, SystemCode fn, HowOften how_often) {
    if (is_this(*this, machine)) return system(std::move(name), std::move(fn), how_often);
    if (SystemAsk* a = ask_for(machine, SystemAsk::Kind::Add, name, fn.plain())) a->how_often = how_often;
}

void World::system(Machine machine, std::string name, SystemFn fn, Asynchronous) {
    if (is_this(*this, machine)) return system(std::move(name), std::move(fn), asynchronous);
    if (SystemAsk* a = ask_for(machine, SystemAsk::Kind::Add, name, fn.plain())) a->asynchronous = true;
}

void World::replace_system(Machine machine, const std::string& name, SystemCode fn) {
    if (is_this(*this, machine)) return replace_system(name, std::move(fn));
    ask_for(machine, SystemAsk::Kind::Replace, name, fn.plain());
}

void World::observe(Machine machine, TypeId t, std::string name, ObserverFn fn) {
    if (is_this(*this, machine)) return observe(Hears::Event, t, std::move(name), std::move(fn), {});
    if (SystemAsk* a = ask_for(machine, SystemAsk::Kind::Observe, name, fn.plain())) a->type = described(t);
}

} // namespace dv
