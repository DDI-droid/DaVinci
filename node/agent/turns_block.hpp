#pragma once
#include <atomic>
#include <cstdint>

#include "agent/turns.hpp"
#include "davinci/base.hpp"

namespace dv::agent {

// One direction's signal: a counter the waiter watches, and how many sleep on it.
struct alignas(64) TurnSignal {
    std::atomic<uint32_t> seq{0};
    std::atomic<uint32_t> sleepers{0};
};

// The memory both processes map. The main process writes the settings once; afterwards it reads only the answer
// fields, the markers and the signals, and checks them.
struct Turns::Block {
    static constexpr uint64_t kMagic = 0x32534E5255545644ull;
    static constexpr size_t kLine = 64;
    uint64_t magic = kMagic;
    uint64_t capacity = 0;
    WaitSettings wait;
    TurnSignal to_agent, to_main;
    std::atomic<uint64_t> running{0}, compiling{0};
    std::atomic<uint32_t> faulted{0};
    std::atomic<uint64_t> resident{0};
    uint32_t kind = 0;
    uint32_t continues = 0;
    uint64_t bytes = 0;

    static size_t header() { return align_up(sizeof(Block), kLine); }
    std::byte* data() { return reinterpret_cast<std::byte*>(this) + header(); }
};

} // namespace dv::agent
