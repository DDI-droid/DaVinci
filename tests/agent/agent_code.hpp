#pragma once
#include <doctest/doctest.h>
#include <signal.h>
#include <sys/wait.h>

#include <algorithm>
#include <chrono>
#include <string>
#include <thread>

#include "agent_board.hpp"

// Sending agents' code to a board and starting its processes again, for the tests of what that code does.
namespace agent_board {

// A call at a snippet's top level.
inline std::string top_level(const std::string& call) { return "dv::code_process::" + call + ";\n"; }

// ... with a name and code, whose body runs with `r` writing the entity's StepRate, and what follows the code.
inline std::string call_with(const std::string& call, const std::string& name, Id e, const std::string& body, const std::string& after = "") {
    return top_level(call + "(\"" + name + "\", [](dv::World& w) { auto r = w.write<dv::StepRate>(" + id_of(e) + "); " + body + " }" + after + ")");
}

// A whole snippet of one such call; a snippet's includes come before any of its code.
inline std::string call_snippet(const std::string& call, const std::string& name, Id e, const std::string& body, const std::string& after = "") {
    return kHeaders + call_with(call, name, e, body, after);
}

inline CompileResult compile_as(AgentBoard& b, uint16_t agent, const std::string& source) {
    const uint64_t id = b.code_process_controller->host().compile(source, agent);
    const auto answer = [&] { return std::find_if(b.compiled.begin(), b.compiled.end(), [&](const CompileResult& r) { return r.id == id; }); };
    REQUIRE(b.step_until([&] { return answer() != b.compiled.end(); }));
    REQUIRE_MESSAGE(answer()->ok, answer()->diagnostics);
    return *answer();
}

// How often a text says something.
inline int times(const std::string& text, const std::string& what) {
    int n = 0;
    for (size_t at = text.find(what); at != std::string::npos; at = text.find(what, at + what.size())) ++n;
    return n;
}

inline Id counter(AgentBoard& b) {
    const Id e = b.world->create(b.root);
    b.world->set(e, StepRate{0});
    return e;
}

inline void steps(AgentBoard& b, int n) {
    for (int i = 0; i < n; ++i) b.step();
}

// The code process ends as if something outside had killed it, and a new one loads the session.
inline void reload(AgentBoard& b) {
    const size_t starts = b.code_process_controller->host().starts();
    kill(b.code_process_controller->host().pid(), SIGKILL);
    REQUIRE(b.step_until([&] { return b.code_process_controller->host().starts() > starts; }));
    REQUIRE(b.attach());
}

// The board's agent code closes and opens again from what the board saved, as when the main node restarts.
inline void reopen(AgentBoard& b) {
    b.code_process_controller.reset();
    b.compiled.clear();
    b.open();
    REQUIRE(b.attach());
}

// Ends the code process as something outside would, and returns once it's dead, however long that takes.
inline void kill_between_steps(const Host& host) {
    kill(host.pid(), SIGKILL);
    siginfo_t ended;
    REQUIRE(waitid(P_PID, id_t(host.pid()), &ended, WEXITED | WNOWAIT) == 0);
}

// Waits while the board stands still.
inline void attach_without_a_step(Host& host) {
    const auto until = std::chrono::steady_clock::now() + kPatience;
    while (!host.attached() && std::chrono::steady_clock::now() < until) {
        host.poll();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE(host.attached());
}

inline World::SystemInfo info_of(World& w, const std::string& name) {
    for (const World::SystemInfo& s : w.systems())
        if (s.name == name) return s;
    const std::string missing = "no system named " + name;
    FAIL(missing);
    return {};
}

} // namespace agent_board

