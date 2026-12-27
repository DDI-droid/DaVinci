#include "agent/behaviors.hpp"

#include <stdexcept>
#include <xxhash.h>

#include "agent/api.hpp"

namespace dv::code_process {

namespace {

thread_local std::string_view t_snippet;
thread_local bool t_active = false;
constexpr std::string_view kObserverMark = "observer:";

void require_scope(const char* what) {
    if (!t_active) throw std::logic_error(std::string(what) + " registers from a snippet's top-level code only");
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

void Behaviors::add_system(std::string name, SystemFn fn) {
    require_scope("dv::code_process::system");
    uint64_t behavior = behavior_of(t_snippet, name);
    staged_systems_.push_back({SystemEntry{std::move(name), behavior}, std::make_shared<const SystemFn>(std::move(fn))});
}

void Behaviors::add_observer(std::string name, TypeDesc (*describe)(), ObserverFn fn) {
    require_scope("dv::code_process::on");
    uint64_t behavior = observer_behavior_of(t_snippet, name);
    staged_observers_.push_back({std::move(name), behavior, describe, std::make_shared<const ObserverFn>(std::move(fn))});
}

Registered Behaviors::commit() {
    Registered out;
    std::lock_guard lock(mu_);
    for (StagedSystem& s : staged_systems_) {
        systems_[s.entry.behavior] = std::move(s.fn);
        out.systems.push_back(std::move(s.entry));
    }
    for (StagedObserver& o : staged_observers_) {
        observers_[o.behavior] = std::move(o.fn);
        out.observers.push_back(ObserverEntry{std::move(o.name), o.behavior, o.describe()});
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

void system(std::string name, std::function<void(World&)> fn, HowOften) { Behaviors::get().add_system(std::move(name), std::move(fn)); }

void replace_system(std::string name, std::function<void(World&)> fn) { Behaviors::get().add_system(std::move(name), std::move(fn)); }

void set_how_often(std::string, HowOften) {}

void enable_author(uint16_t, bool) {}

void observe(std::string name, TypeDesc (*describe)(), World::ObserverFn fn) {
    Behaviors::get().add_observer(std::move(name), describe, std::move(fn));
}

} // namespace dv::code_process
