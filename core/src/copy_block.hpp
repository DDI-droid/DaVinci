#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>

#include "davinci/copy.hpp"

// The memory between a board and the asynchronous systems on it.
namespace dv {

// An entry of the list of changes: an entity and a component to look at, or an event, whose head and bytes take up the entries after it.
struct Listed {
    uint64_t id;
    // None for the entity itself, which came, went or moved.
    TypeId type;
    // The asynchronous system that handed it in, or one of the two below.
    uint16_t from;
    uint16_t is_event;
};
static_assert(sizeof(Listed) == 16);

constexpr uint16_t kFromAStep = 0;
// Follows from changes that are listed already, so it wakes nobody.
constexpr uint16_t kFollows = 0xFFFF;

struct EventHead {
    uint64_t step;
    uint64_t size;
};
static_assert(sizeof(EventHead) == sizeof(Listed));
// How many entries follow an event's.
constexpr uint64_t entries_after(uint64_t event_bytes) { return 1 + (event_bytes + sizeof(Listed) - 1) / sizeof(Listed); }

// What each step changed, in the board's memory for every copy to read. The newest entries take the place of the oldest.
struct StepList {
    // 4 MB. A copy that is further behind copies everything, which takes no longer on a board of 100,000 values.
    static constexpr uint64_t kEntries = uint64_t(1) << 18;
    // Odd while a step runs; copies read the board's memory while it's even.
    std::atomic<uint64_t> turn{1};
    std::atomic<uint64_t> steps_done{0};
    // Entries since the list began. `reached` goes ahead first, so a reader sees which entries are being replaced.
    std::atomic<uint64_t> reached{0}, end{0};
    Listed entries[kEntries];

    Listed& at(uint64_t i) { return entries[i % kEntries]; }
    const Listed& at(uint64_t i) const { return entries[i % kEntries]; }
};

enum class Asleep : uint32_t { No, ForPause, ForChange };

// What one system hands in, as frames of commands: a frame's size, its commands, and room up to the next eight bytes.
enum class Handed : uint8_t { Type = 1, Payload, Create, Parent, Set, Remove, Destroy, Event };
constexpr uint64_t kPushBytes = uint64_t(16) << 20;
// In a frame's place: the next frame is at the start of the room again.
constexpr uint32_t kFromTheStart = 0;

struct CopyBlock {
    CopyStart start;

    // Written by the board. The system sleeps on `bell`.
    alignas(64) std::atomic<uint32_t> bell{0};
    std::atomic<uint32_t> stop{0};
    // How much of the pushes the board is done with.
    std::atomic<uint64_t> taken{0};
    // The first of the next block of ids, 0 when the system took it.
    std::atomic<uint64_t> next_ids{0};

    // Written by the system.
    alignas(64) std::atomic<Asleep> asleep{Asleep::No};
    std::atomic<uint32_t> returned{0};
    std::atomic<uint64_t> waits_on{0};
    std::atomic<uint64_t> handed{0};
    std::atomic<uint64_t> last_pull{0}, last_push{0};

    alignas(64) std::byte pushes[kPushBytes];
};

// Ids a system gets at a time; it moves on to the next block once half are used, so that many are free between two pushes.
constexpr uint64_t kIdBlock = uint64_t(1) << 20;

void ring(CopyBlock& b);
// Sleeps unless the bell rang since it was `heard`, at most so many seconds.
void sleep_on(CopyBlock& b, uint32_t heard, double seconds);

} // namespace dv
