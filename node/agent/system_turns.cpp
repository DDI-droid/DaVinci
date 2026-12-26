#include "agent/system_turns.hpp"

#include <cstring>

#include "agent/turn_commands.hpp"
#include "davinci/bytes.hpp"

namespace dv::board_process {

SystemTurns::SystemTurns(World& w, Host& host) : w_(w), host_(host) {}

SystemTurns::~SystemTurns() {
    for (const auto& [name, e] : systems_) w_.remove_system(name);
}

void SystemTurns::add(const std::vector<SystemEntry>& systems, uint16_t agent) {
    for (const SystemEntry& s : systems) {
        if (auto it = systems_.find(s.name); it != systems_.end()) {
            it->second = Entry{s.behavior, {}};
            continue;
        }
        if (w_.has_system(s.name)) {
            host_.notice("a system named " + s.name + " already runs on the board; agent code's system of that name is not added");
            continue;
        }
        systems_[s.name] = Entry{s.behavior, {}};
        w_.agent_system(s.name, [this, name = s.name](World&) { run(name); }, Author{kLocalDevice, agent});
    }
}

void SystemTurns::loaded(const std::vector<SystemEntry>& systems) {
    for (auto it = systems_.begin(); it != systems_.end();) {
        bool kept = false;
        for (const SystemEntry& s : systems) kept |= s.name == it->first;
        if (kept) {
            ++it;
            continue;
        }
        w_.remove_system(it->first);
        it = systems_.erase(it);
    }
    add(systems, 0);
}

uint64_t SystemTurns::behavior(const std::string& name) const {
    auto it = systems_.find(name);
    return it == systems_.end() ? 0 : it->second.behavior;
}

// While no board process is attached, or the behavior crashed one, the board's step goes on without it.
void SystemTurns::run(const std::string& name) {
    uint64_t b = behavior(name);
    if (!b || !host_.attached() || host_.disabled(b)) return;
    Writer call;
    call.u64(b);
    std::memcpy(host_.message().data(), call.buf().data(), call.size());
    if (host_.call(kRunSystem, call.size()) != Waited::Answered) return;
    finish(name, host_.answer());
}

// What the system left is applied at its place in the step, then what went wrong, if anything, is told once.
void SystemTurns::finish(const std::string& name, std::span<const std::byte> answer) {
    SystemOutcome out;
    if (!decode(answer, out)) out.error = "the board process answered its turn with something unreadable";
    CommandsApplied applied = apply_commands(w_, out.commands);
    if (!applied.error.empty() && out.error.empty()) out.error = "its commands stopped at " + applied.error;
    auto it = systems_.find(name);
    if (it == systems_.end() || it->second.error == out.error) return;
    it->second.error = out.error;
    if (!out.error.empty()) host_.notice("system " + name + ": " + out.error);
}

} // namespace dv::board_process
