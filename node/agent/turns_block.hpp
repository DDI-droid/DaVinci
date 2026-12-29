#pragma once
#include <atomic>
#include <cstdint>

#include "agent/turns.hpp"
#include "davinci/base.hpp"

namespace dv::code_process {

// A counter that whoever waits watches, and how many sleep on it.
struct alignas(64) TurnSignal {
    std::atomic<uint32_t> seq{0};
    std::atomic<uint32_t> sleepers{0};
};

// The memory both processes map; after setup the board process only reads answers, markers and signals.
struct Turns::Block {
    static constexpr uint64_t kMagic = 0x32534E5255545644ull;
    static constexpr size_t kLine = 64;
    uint64_t magic = kMagic;
    uint64_t capacity = 0;
    WaitSettings wait;
    // How many blocks lie behind each other, one for each thread that takes turns.
    uint32_t threads = 1;
    // The number of the last call, and of the last that was answered.
    TurnSignal to_code_process;
    alignas(kLine) std::atomic<uint32_t> answered{0};
    // In the first block, for them all: goes up when an answer comes while the board process sleeps.
    TurnSignal to_board_process;
    std::atomic<uint64_t> running{0}, loading{0};
    std::atomic<uint32_t> faulted{0}, begun{0};
    std::atomic<uint64_t> resident{0};
    // In the first block, for them all: how many were answered, so that every turn sees what those before it wrote, whichever thread had them. The board process, which watches answered, doesn't read this line meanwhile.
    std::atomic<uint32_t> all_answered{0};
    uint32_t kind = 0;
    uint32_t continues = 0;
    uint64_t bytes = 0;

    static size_t header() { return align_up(sizeof(Block), kLine); }
    static size_t whole(size_t capacity) { return header() + align_up(capacity, kLine); }
    std::byte* data() { return reinterpret_cast<std::byte*>(this) + header(); }
};

} // namespace dv::code_process
