#include "agent/system_turns.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <set>
#include <string_view>
#include <utility>

#include "davinci/bytes.hpp"
#include "davinci/copy.hpp"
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
    {"dv.load", "it reads the board's files"}, {World::kRunning, kRunsAgentsCode},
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

// A system's place by its neighbour in the same phase: the one before it, or else the one after it.
World::Place place_of(const std::vector<World::SystemInfo>& all, size_t i) {
    const World::Phase phase = all[i].phase;
    if (i > 0 && all[i - 1].phase == phase) return {phase, all[i - 1].name, false};
    if (i + 1 < all.size() && all[i + 1].phase == phase) return {phase, all[i + 1].name, true};
    return {phase};
}

} // namespace

SystemTurns::SystemTurns(World& w, Host& host, Telling& telling) : w_(w), host_(host), telling_(telling) {}

SystemTurns::~SystemTurns() {
    forget_ended();
    for (const auto& [name, e] : systems_) w_.stop_system(name);
    for (const std::string& name : agents_own_)
        if (w_.has_system(name)) w_.stop_system(name);
    if (w_.has_system(World::kRunning)) on_async_news(w_, {});
}

World::SystemFn SystemTurns::turn_of(const std::string& name) {
    return [this, name](World&) { run(name); };
}

void SystemTurns::open(const SessionState& kept) {
    for (const std::string& name : kept.gone) w_.stop_system(name);
    for (const std::string& name : kept.gone_observers) w_.stop_observer(name);
    for (const KeptSystem& k : kept.systems) open(k);
}

void SystemTurns::open(const KeptSystem& k) {
    if (!k.behavior) {
        settings_[k.name] = k;
        return apply_setting(k);
    }
    if (k.entity && !w_.alive(k.entity)) return;
    if (k.replaced ? !w_.in_library(k.name) : w_.has_system(k.name)) {
        host_.tell(k.agent, "system " + k.name + " is not back: " + (k.replaced ? "the board has none of that name now" : "the board has another of that name now"));
        return;
    }
    systems_[k.name] = Entry{.behavior = k.behavior, .agent = k.agent, .entity = k.entity, .placed = k.place != World::Place{}, .asynchronous = k.asynchronous};
    if (k.asynchronous) run_beside(k.name);
    else if (k.replaced) w_.replace_system(k.name, turn_of(k.name), agent_author(k.agent));
    else w_.agent_system(k.name, turn_of(k.name), k.how_often, agent_author(k.agent), k.place, k.entity);
    apply_setting(k);
}

// Adds it, or gives it its code of now.
void SystemTurns::run_beside(const std::string& name) {
    const Entry& e = systems_.at(name);
    run_beside(name, host_.asynchronous(e.behavior), e.agent);
}

void SystemTurns::run_in_agent_process(const std::string& name, const std::string& what, uint16_t agent) {
    agents_own_.insert(name);
    run_beside(name, host_.in_agent_process(what), agent);
}

void SystemTurns::start_again(const std::set<uint64_t>& behaviors) {
    forget_ended();
    for (const auto& [name, e] : systems_)
        if (e.asynchronous && behaviors.contains(e.behavior) && !host_.disabled(e.behavior)) run_beside(name);
}

void SystemTurns::run_beside(const std::string& name, AsyncStart start, uint16_t agent) {
    async_system(w_, name, std::move(start), agent_author(agent));
    on_async_news(
        w_, [this](const std::string& system, Author author, const std::string& what, bool ended) { heard(system, author.agent, what, ended); },
        [this](Author author, std::span<const std::byte> ask) { asked(author.agent, ask); });
}

// What an asynchronous system handed in about the systems, as if its author had.
void SystemTurns::asked(uint16_t agent, std::span<const std::byte> ask) {
    Reader in(ask);
    const ProblemsTo told(w_, [&](const std::string& why) { host_.tell(agent, why); });
    host_.on_asked(get_registered(in), agent);
}

// What an asynchronous system's author should know, such as why it crashed.
void SystemTurns::heard(const std::string& name, uint16_t agent, const std::string& what, bool ended) {
    const uint64_t code = behavior(name);
    if (!ended || !code) return telling_.say(agent, "system " + name + (ended ? " crashed" : ""), what);
    host_.disable(code);
    crashed(code, "crashed: " + what);
}

void SystemTurns::apply_setting(const KeptSystem& k) {
    w_.set_how_often(k.name, k.how_often);
    w_.set_counts_from(k.name, k.counts_from);
    w_.enable_system(k.name, k.on);
}

void SystemTurns::add(const std::vector<SystemEntry>& asked, uint16_t agent) {
    forget_ended();
    for (const SystemEntry& s : asked) change(s, agent);
}

void SystemTurns::change(const SystemEntry& s, uint16_t agent) {
    using Ask = SystemEntry::Ask;
    switch (s.ask) {
    case Ask::Add: return start(s, agent);
    case Ask::Start: return start_own(s.name, agent);
    case Ask::Replace: return replace(s, agent);
    case Ask::SetHowOften: return set_how_often(s, agent);
    case Ask::Enable:
        if (!changeable(s.name)) return;
        note_setting(s.name, agent);
        return w_.enable_system(s.name, s.on);
    case Ask::Remove:
        if (!changeable(s.name)) return;
        settings_.erase(s.name);
        w_.stop_system(s.name);
        return forget_ended();
    case Ask::EnableAuthor:
        if (s.agent) return w_.enable_author(s.agent, s.on);
        return refuse("agent 0 is DaVinci itself and can't be switched off");
    // Among a turn's observers.
    case Ask::Observe:
    case Ask::RemoveObserver: return;
    }
}

void SystemTurns::start(const SystemEntry& s, uint16_t agent) {
    std::string name = s.name;
    if (name.empty()) {
        name = "once";
        for (int i = 2; w_.has_system(name); ++i) name = "once " + std::to_string(i);
    }
    if (w_.has_system(name)) return refuse(s, taken(name, agent) + ". This one is not added; give it another name, or change that one with replace_system");
    if (!s.behavior) return refuse(s, "system " + name + " is not added: its code is no function that a snippet defines");
    if (s.entity && !w_.alive(s.entity)) return refuse(s, "system " + name + ": its entity is not on the board, so it is not added");
    const std::string& beside = s.place.beside;
    if (!beside.empty() && !w_.has_system(beside) && !w_.in_library(beside))
        refuse("there is no system named " + beside + ", so " + name + " runs " + (s.place.before ? "last" : "first") + " in Systems");
    host_.allow(s.behavior);
    systems_[name] = Entry{.behavior = s.behavior, .agent = agent, .entity = s.entity, .placed = s.place != World::Place{}, .awaited = s.awaited(), .asynchronous = s.asynchronous};
    if (s.asynchronous) return run_beside(name);
    w_.agent_system(name, turn_of(name), s.how_often, agent_author(agent), s.place, s.entity);
    answer_awaited();
}

void SystemTurns::refuse(const std::string& why) { w_.report("%s", why.c_str()); }

void SystemTurns::refuse(const SystemEntry& s, const std::string& why) {
    if (!s.awaited() || !host_.once_ran(s.behavior, why + "\n")) refuse(why);
}

// One of DaVinci's own, a system or an observer or both, as DaVinci adds it.
void SystemTurns::start_own(const std::string& name, uint16_t agent) {
    if (w_.system(name)) {
        settings_.erase(name);
        return;
    }
    if (w_.has_system(name)) refuse(taken(name, agent) + ", so it isn't started again");
    else if (w_.has_observer(name)) refuse("an observer named " + name + " already runs on the board: it is DaVinci's own, so it isn't started again");
    else refuse("DaVinci's library has no system or observer named " + name);
}

void SystemTurns::replace(const SystemEntry& s, uint16_t agent) {
    if (!replaceable(s.name)) return;
    if (!s.behavior) return refuse("system " + s.name + " is not replaced: its code is no function that a snippet defines");
    host_.allow(s.behavior);
    Entry& e = systems_[s.name];
    if (e.awaited) host_.once_ran(e.behavior, "system " + s.name + " was replaced before it ran\n");
    e = Entry{.behavior = s.behavior, .agent = agent, .entity = e.entity, .placed = e.placed, .asynchronous = e.asynchronous};
    if (e.asynchronous) return run_beside(s.name);
    settings_.erase(s.name);
    w_.replace_system(s.name, turn_of(s.name), agent_author(agent));
}

void SystemTurns::set_how_often(const SystemEntry& s, uint16_t agent) {
    if (!replaceable(s.name)) return;
    if (s.how_often.once && !systems_.contains(s.name))
        return refuse("system " + s.name + " is DaVinci's own and goes on running; only an agent's code for it, handed in with replace_system, can run once");
    if (const auto e = systems_.find(s.name); e != systems_.end() && e->second.asynchronous)
        return refuse("system " + s.name + " is asynchronous and runs until it returns, so it has no how often to set");
    note_setting(s.name, agent);
    w_.set_how_often(s.name, s.how_often);
}

void SystemTurns::note_setting(const std::string& name, uint16_t agent) {
    if (!systems_.contains(name)) settings_[name] = {.name = name, .agent = agent};
}

// Whether agents' code can stop this system or switch it on and off; why not is refused.
bool SystemTurns::changeable(const std::string& name) {
    const auto* fixed = std::find_if(std::begin(kFixedSystems), std::end(kFixedSystems), [&](const auto& s) { return s.first == name; });
    if (!w_.has_system(name)) refuse("there is no system named " + name + " on the board to change");
    else if (fixed != std::end(kFixedSystems)) refuse("agents' code can't change system " + name + ": " + fixed->second);
    else return true;
    return false;
}

// Whether agents' code can also give it new code, or say how often it runs.
bool SystemTurns::replaceable(const std::string& name) {
    if (!changeable(name)) return false;
    const std::vector<World::SystemInfo> all = w_.systems();
    const bool asynchronous = !systems_.contains(name) && std::any_of(all.begin(), all.end(), [&](const World::SystemInfo& s) { return s.name == name && s.asynchronous; });
    if (asynchronous) refuse("agents' code can't change system " + name + ": it is one of DaVinci's own asynchronous ones");
    return !asynchronous;
}

std::string SystemTurns::taken(const std::string& name, uint16_t agent) const {
    const auto had = systems_.find(name);
    const std::string whose = had == systems_.end() ? "DaVinci's own" : had->second.agent == agent ? "yours" : "agent " + std::to_string(had->second.agent) + "'s";
    return "a system named " + name + " already runs on the board: it is " + whose;
}

void SystemTurns::forget_ended() {
    answer_awaited();
    std::erase_if(systems_, [&](const auto& s) { return !w_.has_system(s.first); });
}

// Run-once code that won't run now answers whoever waits for it with the reason.
void SystemTurns::answer_awaited() {
    for (auto& [name, e] : systems_) {
        if (!e.awaited) continue;
        std::string why;
        if (!w_.has_system(name)) why = "system " + name + " was removed before it ran\n";
        else if (!w_.author_enabled(e.agent)) why = "this agent is switched off, so its run-once code waits until it is on again\n";
        else continue;
        e.awaited = false;
        host_.once_ran(e.behavior, why);
    }
}

void SystemTurns::loaded(const Registered& loaded) {
    forget_ended();
    const std::set<uint64_t> here = loaded.behaviors();
    for (const auto& [name, e] : systems_) {
        const bool found = here.contains(e.behavior);
        if (!found) host_.tell(e.agent, "system " + name + ": its code no longer loads, so it is off until replace_system hands in code that does");
        w_.set_crashed(name, !found || host_.disabled(e.behavior));
    }
}

std::vector<KeptSystem> SystemTurns::kept() const {
    std::vector<KeptSystem> out;
    const std::vector<World::SystemInfo> all = w_.systems();
    for (size_t i = 0; i < all.size(); ++i) {
        const World::SystemInfo& s = all[i];
        const auto e = systems_.find(s.name);
        const auto set = settings_.find(s.name);
        if (e == systems_.end() && set == settings_.end()) continue;
        KeptSystem k{.name = s.name, .how_often = s.how_often, .on = s.on, .counts_from = s.how_often.seconds > 0 ? w_.counts_from(s.name) : 0, .entity = s.entity};
        k.agent = e == systems_.end() ? set->second.agent : e->second.agent;
        if (e != systems_.end()) {
            k.behavior = e->second.behavior;
            k.replaced = w_.in_library(s.name);
            k.asynchronous = e->second.asynchronous;
            if (e->second.placed) k.place = place_of(all, i);
        }
        out.push_back(std::move(k));
    }
    for (const auto& [name, k] : settings_)
        if (!w_.has_system(name)) out.push_back(k);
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
    call.id(e.entity);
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
        e.awaited = false;
        if (!host_.once_failed(e.behavior)) host_.tell(e.agent, "system " + name + ": the code process ended while it ran, and it does not run again");
        return;
    }
    w_.still_due();
    if (host_.disabled(e.behavior)) crashed(e.behavior, "crashed or ran past its deadline");
}

// Every system that runs this code is off, and its agent hears so.
void SystemTurns::crashed(uint64_t behavior, const std::string& how) {
    for (const auto& [name, e] : systems_) {
        if (e.behavior != behavior) continue;
        w_.set_crashed(name, true);
        host_.tell(e.agent, "system " + name + ": its code " + how + ", so it is off until replace_system hands in corrected code");
    }
}

// What the system left is applied at its place in the step, then its author hears what is new: what it printed, or what went wrong.
void SystemTurns::finish(const std::string& name, bool once, std::span<const std::byte> answer) {
    SystemOutcome out;
    if (!decode(answer, out)) out.error = "the code process answered its turn with something unreadable";
    Entry& e = systems_.at(name);
    const uint16_t agent = e.agent;
    const uint64_t behavior = e.behavior;
    const bool ran_once = std::exchange(e.awaited, false) || once;
    const std::string before = std::exchange(e.printed, out.output);
    // It can take this very system away.
    const CommandsApplied applied = apply_commands(w_, out.commands, [&](const Registered& asked) { host_.on_asked(asked, agent); });
    if (!applied.error.empty() && out.error.empty()) out.error = "its commands stopped at " + applied.error;
    const std::string wrong = applied.reported + (out.error.empty() ? "" : out.error + "\n");
    if (ran_once) {
        const std::string said = out.output + wrong;
        if (!host_.once_ran(behavior, said)) telling_.say(agent, "system " + name + " ran once", said);
        return;
    }
    if (!out.output.empty() && out.output != before) telling_.say(agent, "system " + name + " printed", out.output);
    const auto after = systems_.find(name);
    const bool again = after != systems_.end() && std::exchange(after->second.wrong, wrong) == wrong;
    if (!wrong.empty() && !again) telling_.say(agent, "system " + name, wrong);
}

} // namespace dv::code_process
