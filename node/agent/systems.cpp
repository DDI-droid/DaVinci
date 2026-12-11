#include "agent/systems.hpp"

#include <stdexcept>
#include <xxhash.h>

#include "agent/api.hpp"

namespace dv::agent {

namespace {
thread_local std::string_view t_snippet;
thread_local bool t_active = false;
} // namespace

uint64_t behavior_of(std::string_view snippet, std::string_view name) {
    uint64_t h = XXH3_64bits_withSeed(name.data(), name.size(), XXH3_64bits(snippet.data(), snippet.size())) & kBehaviorMask;
    return h ? h : 1;
}

Systems& Systems::get() {
    static Systems s;
    return s;
}

Systems::Scope::Scope(std::string_view snippet) : prev_(t_snippet), prev_active_(t_active) {
    t_snippet = snippet;
    t_active = true;
}

Systems::Scope::~Scope() {
    t_snippet = prev_;
    t_active = prev_active_;
}

void Systems::add(std::string name, Fn fn) {
    if (!t_active) throw std::logic_error("dv::agent::system registers a system from a snippet's top-level code only");
    uint64_t behavior = behavior_of(t_snippet, name);
    staged_.push_back({SystemEntry{std::move(name), behavior}, std::make_shared<const Fn>(std::move(fn))});
}

std::vector<SystemEntry> Systems::commit() {
    std::vector<SystemEntry> out;
    std::lock_guard lock(mu_);
    for (Staged& s : staged_) {
        kept_[s.entry.behavior] = std::move(s.fn);
        out.push_back(std::move(s.entry));
    }
    staged_.clear();
    return out;
}

void Systems::drop() { staged_.clear(); }

bool Systems::run(uint64_t behavior, World& w) {
    std::shared_ptr<const Fn> fn;
    {
        std::lock_guard lock(mu_);
        auto it = kept_.find(behavior);
        if (it == kept_.end()) return false;
        fn = it->second;
    }
    (*fn)(w);
    return true;
}

void system(std::string name, std::function<void(World&)> fn) { Systems::get().add(std::move(name), std::move(fn)); }

} // namespace dv::agent
