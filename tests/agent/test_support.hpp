#pragma once
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <memory>

#include "agent/shared_world.hpp"
#include "scratch_dir.hpp"
#include "test_world.hpp"

// A smaller reserve than the node's keeps tests light.
inline constexpr size_t kTestReserve = size_t(1) << 32;
// Loading Clang takes a while on a busy runner; a test fails only past this.
inline constexpr auto kPatience = std::chrono::seconds(120);

// Sanitizers reserve terabytes of address space up front, which a cap on the agent process's memory would refuse.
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

// The node's own address, or DV_TEST_WORLD_ADDRESS (hex) where a sanitizer keeps its shadow there.
inline dv::agent::WorldPlace test_place() {
    const char* at = std::getenv("DV_TEST_WORLD_ADDRESS");
    uintptr_t address = at ? uintptr_t(std::strtoull(at, nullptr, 16)) : dv::agent::WorldPlace::kDefaultAddress;
    return dv::agent::WorldPlace{address, kTestReserve};
}

// The board's world in shared memory, with recycled slots when DV_TEST_SLOTS=recycled, as the core suite runs both ways.
inline std::unique_ptr<dv::World> board_world(dv::agent::SharedWorld& shared) {
    std::unique_ptr<dv::World> w = shared.make_world();
    if (test_slots() == Slots::Recycled) recycle(w->store());
    return w;
}
