#pragma once
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <memory>
#include <string>
#include <vector>

#include "agent/host.hpp"
#include "agent/shared_world.hpp"
#include "scratch_dir.hpp"
#include "test_world.hpp"

// A smaller reserve than the node's keeps tests light.
inline constexpr size_t kTestReserve = size_t(1) << 32;
// Loading Clang takes a while on a busy runner; a test fails only past this.
inline constexpr auto kPatience = std::chrono::seconds(120);

// Sanitizers reserve terabytes of address space up front, which a cap on the code process's memory would refuse.
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
inline constexpr bool kSanitized = true;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
inline constexpr bool kSanitized = true;
#else
inline constexpr bool kSanitized = false;
#endif
#else
inline constexpr bool kSanitized = false;
#endif

// Hard caps on every code process a test starts: a compile never runs long, memory never runs away.
inline constexpr auto kTestCompileDeadline = std::chrono::seconds(10);
inline constexpr uint64_t kTestMemoryLimit = kSanitized ? 0 : uint64_t(2) << 30;

// The test code process and the real agent process, under those caps.
inline dv::code_process::HostSettings test_settings() {
    dv::code_process::HostSettings s;
    s.program = DV_TEST_CODE_PROCESS;
    s.agent_program = DV_AGENT_PROCESS_BIN;
    s.turn_bytes = size_t(1) << 20;
    s.compile_deadline = kTestCompileDeadline;
    s.memory_limit = kTestMemoryLimit;
    return s;
}

// A session with these snippets, which no build has compiled yet.
inline dv::code_process::SessionState session_of(const std::vector<std::string>& sources, std::vector<uint64_t> disabled = {}) {
    dv::code_process::SessionState s;
    for (const std::string& source : sources) s.snippets.push_back({source, 0, {}});
    s.disabled = std::move(disabled);
    return s;
}

inline std::vector<std::string> sources_of(const dv::code_process::SessionState& s) {
    std::vector<std::string> sources;
    for (const dv::code_process::KeptSnippet& k : s.snippets) sources.push_back(k.source);
    return sources;
}

// The node's own address, or DV_TEST_WORLD_ADDRESS (hex) where a sanitizer keeps its shadow there.
inline dv::code_process::WorldPlace test_place() {
    const char* at = std::getenv("DV_TEST_WORLD_ADDRESS");
    uintptr_t address = at ? uintptr_t(std::strtoull(at, nullptr, 16)) : dv::code_process::WorldPlace::kDefaultAddress;
    return dv::code_process::WorldPlace{address, kTestReserve};
}

// The board's world in shared memory, with recycled slots when DV_TEST_SLOTS=recycled, as the core suite runs both ways.
inline std::unique_ptr<dv::World> board_world(dv::code_process::SharedWorld& shared) {
    std::unique_ptr<dv::World> w = shared.make_world();
    if (test_slots() == Slots::Recycled) recycle(w->store());
    return w;
}
