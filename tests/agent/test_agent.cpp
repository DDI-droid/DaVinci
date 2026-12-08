// The agent process the tests start: a real one, plus calls that write the world, crash or sleep on demand.
#include "test_agent.hpp"

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <thread>

#include "agent/agent_process.hpp"
#include "davinci/bytes.hpp"

using namespace dv;
using namespace dv::agent;

namespace {

std::pair<uint32_t, size_t> echo(std::span<const std::byte> call, std::span<std::byte> answer) {
    std::memcpy(answer.data(), call.data(), call.size());
    return {agent_test::kEcho, call.size()};
}

std::pair<uint32_t, size_t> write_counter(AgentRuntime& rt, std::span<const std::byte> call) {
    Reader r(call.data(), call.size());
    Id id = r.id();
    uint64_t value = r.u64();
    rt.world().write<agent_test::Counter>(id)->value = value;
    return {agent_test::kWrite, 0};
}

std::pair<uint32_t, size_t> crash(AgentRuntime& rt, std::span<const std::byte> call) {
    Reader r(call.data(), call.size());
    rt.turns().set_running(r.u64());
    std::abort();
}

std::pair<uint32_t, size_t> sleep_then_answer(std::span<const std::byte> call) {
    Reader r(call.data(), call.size());
    std::this_thread::sleep_for(std::chrono::milliseconds(r.u32()));
    return {agent_test::kSleep, 0};
}

} // namespace

int main(int argc, char** argv) {
    run_agent_process(argc, argv, [](AgentRuntime& rt) {
        rt.on(agent_test::kEcho, echo);
        rt.on(agent_test::kWrite, [&rt](auto call, auto) { return write_counter(rt, call); });
        rt.on(agent_test::kCrash, [&rt](auto call, auto) { return crash(rt, call); });
        rt.on(agent_test::kSleep, [](auto call, auto) { return sleep_then_answer(call); });
    });
}
