#include "agent/system_turns.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <string_view>
#include <utility>

#include "agent/turn_commands.hpp"
#include "davinci/bytes.hpp"
#include "davinci/framework.hpp"

namespace dv::code_process {

namespace {

constexpr double kNsPerSecond = 1e9;
constexpr double kNsPerMs = 1e6;

// DaVinci's own systems that agents' code can't change in any way, and why; DaVinci's own C++ can.
constexpr const char* kSeesEveryStep = "it has to see every step";
constexpr const char* kRunsAgentsCode = "it runs agents' code";
constexpr std::pair<std::string_view, const char*> kFixedSystems[] = {
    {"dv.code_process", kRunsAgentsCode}, {"dv.code_process.observers", kRunsAgentsCode}, {"dv.payloads", kSeesEveryStep},
    {"dv.text.changed", kSeesEveryStep},  {"dv.derive", kSeesEveryStep},                  {"dv.save", kSeesEveryStep},
    {World::kRunning, kRunsAgentsCode},
};

Author agent_author(uint16_t agent) { return Author{kLocalDevice, agent}; }

// How a turn longer than a whole step is told; empty for any other. No board steps more than once a millisecond.
std::string too_long(World& w, uint64_t ns) {
    if (double(ns) <= kNsPerMs) return {};
    const double step = kNsPerSecond / steps_per_second(w);
    if (double(ns) <= step) return {};
    char text[96];
    std::snprintf(text, sizeof(text), "took %.1f ms, longer than a whole step of %.1f ms, which the board waits for", double(ns) / kNsPerMs, step / kNsPerMs);
    return text;
}

} // namespace

SystemTurns::SystemTurns(World& w, Host& host) : w_(w), host_(host) {}

SystemTurns::~SystemTurns() {
    for (const auto& [name, e] : systems_) w_.remove_system(name);
}

World::SystemFn SystemTurns::turn_of(const std::string& name) {
    return [this, name](World&) { run(name); };
}

void SystemTurns::open(const SessionState& kept) {
    gone_ = kept.gone;
    for (const std::string& name : gone_) w_.remove_system(name);
    for (const KeptSystem& k : kept.systems) {
        if (w_.has_system(k.name) != k.replaced) {
            host_.tell(k.agent, "system " + k.name + " is not back: " + (k.replaced ? "the board has none of that name now" : "the board has another of that name now"));
            continue;
        }
        systems_[k.name] = Entry{k.behavior, k.agent, k.replaced};
        if (k.replaced) {
            w_.replace_system(k.name, turn_of(k.name), agent_author(k.agent));
            w_.set_how_often(k.name, k.how_often);
        } else {
            w_.agent_system(k.name, turn_of(k.name), k.how_often, agent_author(k.agent));
        }
        w_.set_counts_from(k.name, k.counts_from);
        w_.enable_system(k.name, k.on);
        if (k.entity) w_.set_entity(k.name, k.entity);
    }
}

void SystemTurns::add(const std::vector<SystemEntry>& asked, uint16_t agent) {
    using Ask = SystemEntry::Ask;
    forget_ended();
    for (const SystemEntry& s : asked) {
        if (s.ask == Ask::Add) start(s, agent);
        else if (s.ask == Ask::Replace) replace(s, agent);
        else if (s.ask == Ask::SetHowOften) set_how_often(s, agent);
        else if (s.ask == Ask::EnableAuthor && s.agent) w_.enable_author(s.agent, s.on);
        else if (s.ask == Ask::EnableAuthor) host_.tell(agent, "agent 0 is DaVinci itself and can't be switched off");
    }
}

void SystemTurns::start(const SystemEntry& s, uint16_t agent) {
    std::string name = s.name;
    if (name.empty()) {
        name = "once";
        for (int i = 2; w_.has_system(name); ++i) name = "once " + std::to_string(i);
    }
    if (w_.has_system(name)) {
        host_.tell(agent, "a system named " + name + " already runs on the board: it is " + holder(name, agent) +
                              ". This one is not added; give it another name, or change that one with replace_system");
        return;
    }
    if (s.entity && !w_.alive(s.entity)) return host_.tell(agent, "system " + name + ": its entity is not on the board, so it is not added");
    host_.allow(s.behavior);
    systems_[name] = Entry{s.behavior, agent};
    w_.agent_system(name, turn_of(name), s.how_often, agent_author(agent));
    if (s.entity) w_.set_entity(name, s.entity);
    if (s.name.empty() && !w_.author_enabled(agent)) host_.once_ran(s.behavior, "this agent is switched off, so its once() code waits until it is on again\n");
}

void SystemTurns::replace(const SystemEntry& s, uint16_t agent) {
    if (!changeable(s.name, agent)) return;
    host_.allow(s.behavior);
    const auto had = systems_.find(s.name);
    const bool replaced = had == systems_.end() || had->second.replaced;
    systems_[s.name] = Entry{s.behavior, agent, replaced};
    w_.replace_system(s.name, turn_of(s.name), agent_author(agent));
}

void SystemTurns::set_how_often(const SystemEntry& s, uint16_t agent) {
    if (!changeable(s.name, agent)) return;
    if (s.how_often.once && !systems_.contains(s.name)) {
        host_.tell(agent, "system " + s.name + " is DaVinci's own and goes on running; only an agent's code for it, handed in with replace_system, can run once");
        return;
    }
    w_.set_how_often(s.name, s.how_often);
}

// Whether agents' code can change this system; its author is told why not.
bool SystemTurns::changeable(const std::string& name, uint16_t agent) {
    const auto* fixed = std::find_if(std::begin(kFixedSystems), std::end(kFixedSystems), [&](const auto& s) { return s.first == name; });
    const std::vector<World::SystemInfo> all = w_.systems();
    const bool asynchronous = std::any_of(all.begin(), all.end(), [&](const World::SystemInfo& s) { return s.name == name && s.asynchronous; });
    if (!w_.has_system(name)) host_.tell(agent, "there is no system named " + name + " on the board to change");
    else if (fixed != std::end(kFixedSystems)) host_.tell(agent, "agents' code can't change system " + name + ": " + fixed->second);
    else if (asynchronous) host_.tell(agent, "agents' code can't change system " + name + ": it is asynchronous");
    else return true;
    return false;
}

std::string SystemTurns::holder(const std::string& name, uint16_t agent) const {
    const auto had = systems_.find(name);
    if (had == systems_.end()) return "DaVinci's own";
    return had->second.agent == agent ? "yours" : "agent " + std::to_string(had->second.agent) + "'s";
}

void SystemTurns::forget_ended() {
    std::erase_if(systems_, [&](const auto& s) {
        const auto& [name, e] = s;
        const bool ended = !w_.has_system(name);
        if (ended && e.replaced) gone_.push_back(name);
        return ended;
    });
}

void SystemTurns::loaded(const std::vector<SystemEntry>& loaded) {
    forget_ended();
    for (const auto& [name, e] : systems_) {
        const bool here = std::any_of(loaded.begin(), loaded.end(), [&, b = e.behavior](const SystemEntry& s) { return s.behavior == b; });
        if (!here) host_.tell(e.agent, "system " + name + ": its code no longer loads, so it is off until replace_system hands in code that does");
        w_.set_crashed(name, !here || host_.disabled(e.behavior));
    }
}

std::vector<KeptSystem> SystemTurns::kept() const {
    std::vector<KeptSystem> out;
    for (World::SystemInfo& s : w_.systems()) {
        const auto e = systems_.find(s.name);
        if (e == systems_.end()) continue;
        const uint64_t from = s.how_often.seconds > 0 ? w_.counts_from(s.name) : 0;
        out.push_back({std::move(s.name), e->second.behavior, e->second.agent, s.how_often, s.on, e->second.replaced, from, s.entity});
    }
    return out;
}

uint64_t SystemTurns::behavior(const std::string& name) const {
    auto it = systems_.find(name);
    return it == systems_.end() ? 0 : it->second.behavior;
}

// While no code process is attached the board's step goes on without it. One that ran once has run, also when its turn ended the code process.
void SystemTurns::run(const std::string& name) {
    if (!host_.attached()) return w_.still_due();
    Entry& e = systems_.at(name);
    const bool once = w_.runs_once();
    Writer call;
    call.u64(e.behavior);
    call.u8(once);
    std::memcpy(host_.message().data(), call.buf().data(), call.size());
    const uint64_t began = Turns::clock_ns();
    const Waited end = host_.call(kRunSystem, call.size());
    if (end == Waited::Answered) {
        if (const std::string told = e.slow ? std::string() : too_long(w_, Turns::clock_ns() - began); !told.empty()) {
            e.slow = true;
            host_.tell(e.agent, "system " + name + " " + told);
        }
        return finish(name, once, host_.answer());
    }
    if (once) {
        if (!host_.once_failed(e.behavior)) host_.tell(e.agent, "system " + name + ": the code process ended while it ran, and it does not run again");
        return;
    }
    w_.still_due();
    if (!host_.disabled(e.behavior)) return;
    w_.set_crashed(name, true);
    host_.tell(e.agent, "system " + name + ": its code crashed or ran past its deadline, so it is off until replace_system hands in corrected code");
}

// What the system left is applied at its place in the step, then what went wrong, if anything, is told once.
void SystemTurns::finish(const std::string& name, bool once, std::span<const std::byte> answer) {
    SystemOutcome out;
    if (!decode(answer, out)) out.error = "the code process answered its turn with something unreadable";
    CommandsApplied applied = apply_commands(w_, out.commands);
    if (!applied.error.empty() && out.error.empty()) out.error = "its commands stopped at " + applied.error;
    Entry& e = systems_.at(name);
    if (once && host_.once_ran(e.behavior, out.output + (out.error.empty() ? "" : out.error + "\n"))) return;
    if (e.error == out.error) return;
    e.error = out.error;
    if (!out.error.empty()) host_.tell(e.agent, "system " + name + ": " + out.error);
}

} // namespace dv::code_process
