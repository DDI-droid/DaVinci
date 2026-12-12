// The real board process the tests start, plus calls that write the world, crash, sleep or answer big on demand.
#include "test_board_process.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <thread>
#include <unistd.h>

#include "agent/board_process.hpp"
#include "agent/commands.hpp"
#include "davinci/bytes.hpp"

using namespace dv;
using namespace dv::board_process;

namespace {

Answer echo(std::span<const std::byte> call) { return {agent_test::kEcho, {call.begin(), call.end()}}; }

Answer write_counter(BoardProcessRuntime& rt, std::span<const std::byte> call) {
    Reader r(call.data(), call.size());
    Id id = r.id();
    uint64_t value = r.u64();
    rt.world().write<agent_test::Counter>(id)->value = value;
    return {agent_test::kWrite, {}};
}

Answer crash(BoardProcessRuntime& rt, std::span<const std::byte> call) {
    Reader r(call.data(), call.size());
    rt.turns().set_running(r.u64());
    std::abort();
}

Answer sleep_then_answer(BoardProcessRuntime& rt, std::span<const std::byte> call) {
    Reader r(call.data(), call.size());
    rt.turns().set_running(r.u64());
    std::this_thread::sleep_for(std::chrono::milliseconds(r.u32()));
    return {agent_test::kSleep, {}};
}

Answer commands(std::span<const std::byte> call) {
    Reader r(call.data(), call.size());
    uint64_t n = r.u64();
    std::vector<std::byte> pad(r.u32());
    CommandBuffer cb;
    for (uint64_t i = 0; i < n; ++i)
        cb.add(agent_test::kNumbered, [&](Writer& w) {
            w.u64(i);
            w.raw(pad.data(), pad.size());
        });
    return {agent_test::kCommands, cb.take()};
}

Answer descriptors(std::span<const std::byte>) {
    std::string lines;
    for (const auto& e : std::filesystem::directory_iterator("/proc/self/fd")) {
        std::error_code ec;
        lines += e.path().filename().string() + " " + std::filesystem::read_symlink(e.path(), ec).string() + "\n";
    }
    auto* p = reinterpret_cast<const std::byte*>(lines.data());
    return {agent_test::kDescriptors, {p, p + lines.size()}};
}

[[noreturn]] Answer endless_parts(BoardProcessRuntime& rt, std::span<const std::byte> call) {
    Reader r(call.data(), call.size());
    size_t bytes = std::min<size_t>(r.u32(), rt.turns().capacity());
    uint32_t sleep_ms = r.u32();
    for (;;) {
        rt.turns().reply(agent_test::kEndlessParts, bytes, true);
        rt.turns().next();
        std::this_thread::sleep_for(std::chrono::milliseconds(sleep_ms));
    }
}

[[noreturn]] Answer fault_and_hang(BoardProcessRuntime& rt) {
    rt.turns().set_faulted(Faulted::Turn);
    for (;;) pause();
}

Answer big(std::span<const std::byte> call) {
    Reader r(call.data(), call.size());
    Answer a{agent_test::kBig, std::vector<std::byte>(size_t(r.u64()))};
    for (size_t i = 0; i < a.bytes.size(); ++i) a.bytes[i] = std::byte(i % agent_test::kPattern);
    return a;
}

} // namespace

int main(int argc, char** argv) {
    run_board_process(argc, argv, [](BoardProcessRuntime& rt) {
        rt.on(agent_test::kEcho, echo);
        rt.on(agent_test::kWrite, [&rt](auto call) { return write_counter(rt, call); });
        rt.on(agent_test::kCrash, [&rt](auto call) { return crash(rt, call); });
        rt.on(agent_test::kSleep, [&rt](auto call) { return sleep_then_answer(rt, call); });
        rt.on(agent_test::kBig, big);
        rt.on(agent_test::kCommands, commands);
        rt.on(agent_test::kDescriptors, descriptors);
        rt.on(agent_test::kEndlessParts, [&rt](auto call) { return endless_parts(rt, call); });
        rt.on(agent_test::kFaultAndHang, [&rt](auto) { return fault_and_hang(rt); });
    });
}
