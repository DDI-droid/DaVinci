#include "agent/behaviors.hpp"

#include <algorithm>
#include <cstring>
#include <stdexcept>
#include <xxhash.h>

#include "agent/api.hpp"
#include "agent/once.hpp"
#include "davinci/framework.hpp"

namespace dv::code_process {

namespace {

thread_local std::string_view t_snippet;
thread_local bool t_active = false;
constexpr std::string_view kObserverMark = "observer:";
constexpr std::string_view kOnceMark = "once:";
constexpr std::string_view kFunctionMark = "function:";

void require_scope(const char* what) {
    if (!t_active) throw std::logic_error(std::string(what) + " registers from a snippet's top-level code only");
}

std::string named(std::string name) {
    if (name.empty()) throw std::invalid_argument("a system needs a name");
    return name;
}

// None for the main node, whose world this is.
Id other(Machine machine) {
    if (!machine.id) throw std::invalid_argument("entity 0 is no machine whose tree has systems");
    return machine.id == kMainMachine ? Id{} : machine.id;
}

PlainCode function(PlainCode code) {
    if (!code.at) throw std::invalid_argument("the code of a system or an observer is a plain function, not a lambda that captures");
    return code;
}

} // namespace

uint64_t behavior_of(std::string_view snippet, std::string_view name) {
    uint64_t seed = 0;
    if (snippet.size() == 9 && snippet.front() == '\0') std::memcpy(&seed, snippet.data() + 1, sizeof(seed));
    else seed = XXH3_64bits(snippet.data(), snippet.size());
    uint64_t h = XXH3_64bits_withSeed(name.data(), name.size(), seed) & kBehaviorMask;
    return h ? h : 1;
}

uint64_t observer_behavior_of(std::string_view snippet, std::string_view name) {
    return behavior_of(snippet, std::string(kObserverMark) + std::string(name));
}

uint64_t function_behavior_of(std::string_view snippet, std::string_view name) {
    return behavior_of(snippet, std::string(kFunctionMark) + std::string(name));
}

Behaviors& Behaviors::get() {
    static Behaviors b;
    return b;
}

Behaviors::Scope::Scope(std::string_view snippet) : prev_(t_snippet), prev_active_(t_active) {
    t_snippet = snippet;
    t_active = true;
}

Behaviors::Scope::~Scope() {
    t_snippet = prev_;
    t_active = prev_active_;
}

void Behaviors::stage(SystemEntry entry, PlainCode code) {
    const auto same = [&](const StagedSystem& s) { return s.code.at && s.entry.behavior == entry.behavior && s.entry.machine == entry.machine; };
    const bool taken = entry.ask == SystemEntry::Ask::Add && std::any_of(staged_systems_.begin(), staged_systems_.end(), same);
    if (entry.awaited()) OnceQueue::get().add();
    staged_systems_.push_back({std::move(entry), taken ? PlainCode{} : code});
}

void Behaviors::add_system(std::string name, PlainCode code, HowOften how_often, Id entity, Id machine) {
    require_scope("dv::code_process::system");
    const uint64_t behavior = behavior_of(t_snippet, name);
    stage({.name = named(std::move(name)), .behavior = behavior, .how_often = how_often, .entity = entity, .machine = machine}, function(code));
}

void Behaviors::add_system(std::string name, PlainCode code, Asynchronous, Id machine) {
    require_scope("dv::code_process::system");
    const uint64_t behavior = behavior_of(t_snippet, name);
    stage({.name = named(std::move(name)), .behavior = behavior, .asynchronous = true, .machine = machine}, function(code));
}

void Behaviors::add_once(PlainCode code) {
    require_scope("dv::code_process::once");
    const uint64_t behavior = behavior_of(t_snippet, std::string(kOnceMark) + std::to_string(staged_systems_.size()));
    stage({"", behavior, SystemEntry::Ask::Add, once()}, function(code));
}

void Behaviors::replace_system(std::string name, PlainCode code, Id machine) {
    require_scope("dv::code_process::replace_system");
    const uint64_t behavior = behavior_of(t_snippet, name);
    stage({.name = named(std::move(name)), .behavior = behavior, .ask = SystemEntry::Ask::Replace, .machine = machine}, function(code));
}

void Behaviors::set_how_often(std::string name, HowOften how_often) {
    require_scope("dv::code_process::set_how_often");
    stage({named(std::move(name)), 0, SystemEntry::Ask::SetHowOften, how_often});
}

void Behaviors::enable_author(uint16_t agent, bool on) {
    require_scope("dv::code_process::enable_author");
    stage({"", 0, SystemEntry::Ask::EnableAuthor, {}, agent, on});
}

void Behaviors::add_observer(ObserverEntry entry, TypeDesc (*describe)(), PlainCode code) {
    require_scope("dv::code_process::on");
    entry.behavior = observer_behavior_of(t_snippet, entry.name);
    staged_observers_.push_back({std::move(entry), describe, function(code)});
}

Registered Behaviors::commit(const std::vector<std::pair<std::string, PlainCode>>& functions) {
    Registered out;
    std::lock_guard lock(mu_);
    for (const auto& [name, code] : functions) {
        const uint64_t behavior = functions_.try_emplace(code.at, function_behavior_of(t_snippet, name)).first->second;
        kept_[behavior] = code;
        out.functions.push_back(behavior);
    }
    // In another machine's tree code goes by its function, as in a turn, and never runs here.
    for (StagedSystem& s : staged_systems_) {
        if (s.entry.machine) s.entry.behavior = of(s.code.at);
        else if (s.code.at) kept_[s.entry.behavior] = s.code;
        out.systems.push_back(std::move(s.entry));
    }
    for (StagedObserver& o : staged_observers_) {
        if (o.entry.machine) o.entry.behavior = of(o.code.at);
        else kept_[o.entry.behavior] = o.code;
        o.entry.type = o.describe();
        out.observers.push_back(std::move(o.entry));
    }
    staged_systems_.clear();
    staged_observers_.clear();
    return out;
}

void Behaviors::drop() {
    staged_systems_.clear();
    staged_observers_.clear();
}

void Behaviors::take_over() {
    std::lock_guard lock(mu_);
    for (const auto& [behavior, code] : kept_) running_[behavior] = code;
    kept_.clear();
}

void Behaviors::forget_kept() {
    std::lock_guard lock(mu_);
    kept_.clear();
}

uint64_t Behaviors::behavior(void* function) {
    std::lock_guard lock(mu_);
    return of(function);
}

uint64_t Behaviors::of(void* function) const {
    const auto at = functions_.find(function);
    return at == functions_.end() ? 0 : at->second;
}

PlainCode Behaviors::code(uint64_t behavior, uint64_t queries) {
    std::lock_guard lock(mu_);
    const auto found = running_.find(behavior);
    if (found == running_.end() || !queries) return found == running_.end() ? PlainCode{} : found->second;
    const auto makes = running_.find(queries);
    if (makes == running_.end()) return {};
    return {found->second.at, 0, reinterpret_cast<decltype(PlainCode::queries)>(makes->second.at)};
}

// What a value is only its code knows, which takes it by reference; here it is an address.
bool Behaviors::run(const PlainCode& code, World& w, Id id, const void* value) {
    if (!code.at) return false;
    if (code.takes == 1) reinterpret_cast<void (*)(World&)>(code.at)(w);
    else if (code.takes == 2) reinterpret_cast<void (*)(World&, Id)>(code.at)(w, id);
    else reinterpret_cast<void (*)(World&, Id, const void*)>(code.at)(w, id, value);
    return true;
}

void system(std::string name, SystemCode fn, HowOften how_often) { Behaviors::get().add_system(std::move(name), fn.plain(), how_often); }

void system(Id entity, std::string name, EntityFn fn, HowOften how_often) {
    Behaviors::get().add_system(std::move(name), fn.plain(), how_often, entity);
}

void system(std::string name, SystemFn fn, Asynchronous) { Behaviors::get().add_system(std::move(name), fn.plain(), asynchronous); }

void system(Machine machine, std::string name, SystemCode fn, HowOften how_often) {
    Behaviors::get().add_system(std::move(name), fn.plain(), how_often, {}, other(machine));
}

void system(Machine machine, std::string name, SystemFn fn, Asynchronous) {
    Behaviors::get().add_system(std::move(name), fn.plain(), asynchronous, other(machine));
}

void replace_system(Machine machine, std::string name, SystemCode fn) { Behaviors::get().replace_system(std::move(name), fn.plain(), other(machine)); }

void replace_system(std::string name, SystemCode fn) { Behaviors::get().replace_system(std::move(name), fn.plain()); }

void set_how_often(std::string name, HowOften how_often) { Behaviors::get().set_how_often(std::move(name), how_often); }

void enable_author(uint16_t agent, bool on) { Behaviors::get().enable_author(agent, on); }

void observe(World::Hears what, Id entity, std::string name, TypeDesc (*describe)(), World::ObserverFn fn, Existing existing) {
    Behaviors::get().add_observer({.name = std::move(name), .hears = what, .entity = entity, .existing = existing}, describe, fn.plain());
}

void observe(Machine machine, std::string name, TypeDesc (*describe)(), World::ObserverFn fn) {
    Behaviors::get().add_observer({.name = std::move(name), .machine = other(machine)}, describe, fn.plain());
}

} // namespace dv::code_process
