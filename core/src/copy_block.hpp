#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>

#include "davinci/copy.hpp"

// The memory between a board and the asynchronous systems on it.
namespace dv {

constexpr uint64_t kPushBytes = uint64_t(16) << 20;

// Something changed: an entity and a component to look at.
struct Listed {
    uint64_t id;
    // None for the entity itself, which came, went or moved.
    TypeId type;
    // The asynchronous system that handed it in, or one of the two below.
    uint16_t from;
    // The agent whose own hand made it; zero for changes not made by an agent's own hand.
    uint16_t hand;
};
static_assert(sizeof(Listed) == 16);

constexpr uint16_t kFromAStep = 0;
// Follows from changes that are listed already, so it wakes nobody.
constexpr uint16_t kFollows = 0xFFFF;

// An event, whose bytes take up the entries after this one.
struct ListedEvent {
    uint64_t id;
    uint64_t step;
    uint64_t size;
    TypeId type;
    uint16_t from;
};
static_assert(sizeof(ListedEvent) == 32);
constexpr uint64_t entries_of(uint64_t event_bytes) { return 1 + (event_bytes + sizeof(ListedEvent) - 1) / sizeof(ListedEvent); }

// The newest entries take the place of the oldest.
template <class T, uint64_t N> struct Ring {
    static constexpr uint64_t kEntries = N;
    // Entries since it began. `reached` goes ahead first, so a reader sees which entries are being replaced.
    std::atomic<uint64_t> reached{0}, end{0};
    T entries[N];

    T& at(uint64_t i) { return entries[i % N]; }
    const T& at(uint64_t i) const { return entries[i % N]; }
};

// What each step changed and the events it heard, in the board's memory for every copy to read.
struct StepList {
    // Odd while a step runs; copies read the board's memory while it's even.
    std::atomic<uint64_t> turn{1};
    std::atomic<uint64_t> steps_done{0};
    // 4 MB. A copy that is further behind copies everything, which takes no longer on a board of 100,000 values.
    Ring<Listed, uint64_t(1) << 18> changes;
    // As large as what one push can hand in; a copy that is further behind has missed some.
    Ring<ListedEvent, kPushBytes / sizeof(ListedEvent)> events;
};

// A step that comes late waits for those asleep for its pause.
enum class Asleep : uint32_t { No, ForPause, ForChange, ForRoom };
enum class Stop : uint32_t { No, Asked, NobodyTakes };

// What one system hands in, as frames of commands: a frame's size, its commands, and room up to the next eight bytes.
enum class Handed : uint8_t { Type = 1, Payload, Create, Parent, Set, Remove, Destroy, Ask, Event, Line, Fetch };
// In a frame's place: the next frame is at the start of the room again.
constexpr uint32_t kFromTheStart = 0;

struct CopyBlock {
    CopyStart start;

    // Written by the board. The system sleeps on `bell`.
    alignas(64) std::atomic<uint32_t> bell{0};
    std::atomic<Stop> stop{Stop::No};
    // How much of the pushes the board took out of the room, and how much of them it is done with.
    std::atomic<uint64_t> taken{0}, written{0};
    // The first of the next block of ids, 0 when the system took it.
    std::atomic<uint64_t> next_ids{0};
    // Whether what a system waits for came.
    std::atomic<bool> news{false};

    // Written by the system.
    alignas(64) std::atomic<Asleep> asleep{Asleep::No};
    std::atomic<uint32_t> returned{0};
    std::atomic<uint64_t> waits_on{0};
    // How much it handed in, and up to where all of its pushes are complete.
    std::atomic<uint64_t> handed{0}, complete{0};
    std::atomic<uint64_t> last_pull{0}, last_push{0};

    alignas(64) std::byte pushes[kPushBytes];
};

// Ids a system gets at a time; it moves on to the next block once half are used, so that many are free between two pushes.
constexpr uint64_t kIdBlock = uint64_t(1) << 18;

void ring(CopyBlock& b);
// Sleeps unless the bell rang since it was `heard`, at most so many seconds. False when a signal handler ran.
bool sleep_on(CopyBlock& b, uint32_t heard, double seconds);

} // namespace dv
