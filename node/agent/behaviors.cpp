#include "agent/behaviors.hpp"

#include <algorithm>
#include <stdexcept>
#include <xxhash.h>

#include "agent/api.hpp"

namespace dv::code_process {

namespace {

thread_local std::string_view t_snippet;
thread_local bool t_active = false;
constexpr std::string_view kObserverMark = "observer:";
constexpr std::string_view kOnceMark = "once:";

void require_scope(const char* what) {
    if (!t_active) throw std::logic_error(std::string(what) + " registers from a snippet's top-level code only");
}

std::string named(std::string name) {
    if (name.empty()) throw std::invalid_argument("a system needs a name");
    return name;
}

} // namespace

uint64_t behavior_of(std::string_view snippet, std::string_view name) {
    uint64_t h = XXH3_64bits_withSeed(name.data(), name.size(), XXH3_64bits(snippet.data(), snippet.size())) & kBehaviorMask;
    return h ? h : 1;
}

uint64_t observer_behavior_of(std::string_view snippet, std::string_view name) {
    return behavior_of(snippet, std::string(kObserverMark) + std::string(name));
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

void Behaviors::stage(SystemEntry entry, SystemFn fn) {
    const bool taken = entry.ask == SystemEntry::Ask::Add && std::any_of(staged_systems_.begin(), staged_systems_.end(),
                                                                          [&](const StagedSystem& s) { return s.fn && s.entry.behavior == entry.behavior; });
    staged_systems_.push_back({std::move(entry), fn && !taken ? std::make_shared<const SystemFn>(std::move(fn)) : nullptr});
}

void Behaviors::add_system(std::string name, SystemFn fn, HowOften how_often, Id entity) {
    require_scope("dv::code_process::system");
    const uint64_t behavior = behavior_of(t_snippet, name);
    stage({.name = named(std::move(name)), .behavior = behavior, .how_often = how_often, .entity = entity}, std::move(fn));
}

void Behaviors::add_once(SystemFn fn) {
    require_scope("dv::code_process::once");
    const uint64_t behavior = behavior_of(t_snippet, std::string(kOnceMark) + std::to_string(staged_systems_.size()));
    stage({"", behavior, SystemEntry::Ask::Add, once()}, std::move(fn));
}

void Behaviors::replace_system(std::string name, SystemFn fn) {
    require_scope("dv::code_process::replace_system");
    const uint64_t behavior = behavior_of(t_snippet, name);
    stage({named(std::move(name)), behavior, SystemEntry::Ask::Replace}, std::move(fn));
}

void Behaviors::set_how_often(std::string name, HowOften how_often) {
    require_scope("dv::code_process::set_how_often");
    stage({named(std::move(name)), 0, SystemEntry::Ask::SetHowOften, how_often});
}

void Behaviors::enable_author(uint16_t agent, bool on) {
    require_scope("dv::code_process::enable_author");
    stage({"", 0, SystemEntry::Ask::EnableAuthor, {}, agent, on});
}

void Behaviors::add_observer(ObserverEntry entry, TypeDesc (*describe)(), ObserverFn fn) {
    require_scope("dv::code_process::on");
    entry.behavior = observer_behavior_of(t_snippet, entry.name);
    staged_observers_.push_back({std::move(entry), describe, std::make_shared<const ObserverFn>(std::move(fn))});
}

Registered Behaviors::commit() {
    Registered out;
    std::lock_guard lock(mu_);
    for (StagedSystem& s : staged_systems_) {
        if (s.fn) systems_[s.entry.behavior] = std::move(s.fn);
        out.systems.push_back(std::move(s.entry));
    }
    for (StagedObserver& o : staged_observers_) {
        observers_[o.entry.behavior] = std::move(o.fn);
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

template <class Fn>
std::shared_ptr<const Fn> Behaviors::kept(const std::unordered_map<uint64_t, std::shared_ptr<const Fn>>& from, uint64_t behavior) {
    std::lock_guard lock(mu_);
    auto it = from.find(behavior);
    return it == from.end() ? nullptr : it->second;
}

bool Behaviors::run_system(uint64_t behavior, World& w) {
    std::shared_ptr<const SystemFn> fn = kept(systems_, behavior);
    if (fn) (*fn)(w);
    return fn != nullptr;
}

bool Behaviors::run_observer(uint64_t behavior, World& w, Id id, const void* event) {
    std::shared_ptr<const ObserverFn> fn = kept(observers_, behavior);
    if (fn) (*fn)(w, id, event);
    return fn != nullptr;
}

void system(std::string name, std::function<void(World&)> fn, HowOften how_often) {
    Behaviors::get().add_system(std::move(name), std::move(fn), how_often);
}

void system(Id entity, std::string name, std::function<void(World&, Id)> fn, HowOften how_often) {
    Behaviors::get().add_system(std::move(name), [entity, fn = std::move(fn)](World& w) { fn(w, entity); }, how_often, entity);
}

void replace_system(std::string name, std::function<void(World&)> fn) { Behaviors::get().replace_system(std::move(name), std::move(fn)); }

void set_how_often(std::string name, HowOften how_often) { Behaviors::get().set_how_often(std::move(name), how_often); }

void enable_author(uint16_t agent, bool on) { Behaviors::get().enable_author(agent, on); }

void observe(World::Hears what, Id entity, std::string name, TypeDesc (*describe)(), World::ObserverFn fn, Existing existing) {
    Behaviors::get().add_observer({.name = std::move(name), .hears = what, .entity = entity, .existing = existing}, describe, std::move(fn));
}

} // namespace dv::code_process
