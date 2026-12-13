#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "davinci/net/key_index.hpp"
#include "davinci/net/stack.hpp"

namespace dv::net {

struct ReassemblyLimits {
    std::size_t channels = 0; // Channels tracked; the stalest open one is evicted and reported when all are open.
    std::uint64_t bytes_per_channel = 0; // Piece bytes one open record may hold before it streams.
    std::uint64_t bytes_total = 0; // Piece bytes all open records may hold; at least bytes_per_channel.
    std::uint64_t hash_seed = 0; // Zero draws a random seed.
};

enum class ReassemblyProblem : std::uint8_t { None, Channels, Bytes };

ReassemblyProblem check_reassembly_limits(const ReassemblyLimits& limits);

enum class AbortReason : std::uint8_t { Gap, Replaced, Overrun, Evicted, Voided, Orphan, Reset, Epoch };

struct ReassemblyStats {
    std::uint64_t completed = 0;
    std::uint64_t streamed = 0; // Records that outgrew the piece limits and were delivered as chunks only.
    std::uint64_t duplicates = 0; // Fragments of records already delivered.
    std::uint64_t stale = 0; // Fragments of an older record or attempt than the open one.
    std::uint64_t orphans = 0; // Fragments of a record whose start was never seen.
    std::uint64_t aborted = 0;
    std::uint64_t recycled = 0; // Idle channel entries given to a new channel.
    std::uint64_t evicted = 0; // Open records voided to make room for a new channel.
    std::uint64_t voids = 0; // Void markers received.
    std::uint64_t epoch_resets = 0;
    std::uint64_t stale_epoch = 0; // Fragments of an older link epoch.
};

// Chunks come in order, once each; completed means every byte arrived; aborted voids the chunks so far.
class ReassemblySink {
public:
    virtual ~ReassemblySink() = default;
    virtual void chunk(const RecordFragment& fragment) = 0;
    // Pieces hold the payloads in order, or none when the record streamed.
    virtual void completed(const RecordFragment& last, std::span<const BufferHandle> pieces, bool streamed) = 0;
    virtual void aborted(TrafficKind traffic, ChannelId channel, RecordId id, AbortReason reason) = 0;
};

// One per link: delivers each id once per epoch, reports every record it voids, stays within its limits.
class Reassembler {
public:
    explicit Reassembler(ReassemblyLimits limits);

    void accept(const RecordFragment& fragment, ReassemblySink& sink);
    // Reports every open record as aborted and forgets everything, for a link the upper stack closed.
    void reset(ReassemblySink& sink);

    const ReassemblyStats& stats() const { return stats_; }
    std::uint64_t held_bytes() const { return held_bytes_; }
    std::size_t tracked_channels() const { return index_.size(); }
    std::size_t piece_capacity() const;
    LinkEpoch epoch() const { return epoch_; }
    static constexpr std::uint64_t piece_overhead() { return kPieceOverhead; }

private:
    static constexpr std::size_t kNone = KeyIndex::kNone;
    // A piece's Buffer, its control block and two vector slots.
    static constexpr std::uint64_t kPieceOverhead = sizeof(Buffer) + 2 * sizeof(BufferHandle) + 2 * sizeof(void*);

    enum class List : std::uint8_t { Idle, Open, None };

    // One open record per traffic and channel; a channel's records, latest-only keys included, arrive in id order.
    struct Entry {
        TrafficKind traffic = TrafficKind::State;
        ChannelId channel = 0; // The table key.
        ChannelId record_channel = 0; // The open record's own channel, for reports.
        std::uint64_t hash = 0;
        List list = List::None;
        bool open = false;
        bool has_done = false;
        bool has_aborted = false;
        bool streamed = false;
        RecordId done = 0; // Highest id delivered or voided.
        RecordId aborted_id = 0;
        RecordId id = 0;
        TransferAttempt attempt = 0;
        std::uint64_t offset = 0; // Contiguous bytes held or streamed from zero.
        std::uint64_t size = 0;
        std::uint64_t piece_bytes = 0;
        std::vector<BufferHandle> pieces;
        std::size_t previous = kNone; // Idle or open list, least recently touched first.
        std::size_t next = kNone; // Also the free list link.
    };

    void initialize();
    void clear(ReassemblySink& sink, AbortReason reason);
    std::size_t find_entry(TrafficKind traffic, ChannelId channel);
    std::size_t acquire(TrafficKind traffic, ChannelId channel, ReassemblySink& sink);
    void list_append(List which, std::size_t index);
    void list_remove(std::size_t index);
    void process(Entry& entry, const RecordFragment& fragment, ReassemblySink& sink);
    void void_record(Entry& entry, const RecordFragment& fragment, ReassemblySink& sink);
    void open_record(Entry& entry, const RecordFragment& fragment);
    void append(Entry& entry, const RecordFragment& fragment, ReassemblySink& sink);
    void store(Entry& entry, const RecordFragment& fragment, std::uint64_t bytes);
    void release_pieces(Entry& entry);
    void close_record(Entry& entry);
    void abort_record(Entry& entry, AbortReason reason, ReassemblySink& sink);
    void note_abort(Entry& entry, ChannelId channel, RecordId id, AbortReason reason, ReassemblySink& sink);

    ReassemblyLimits limits_;
    KeyHasher hasher_;
    std::vector<Entry> entries_;
    Entry events_;
    KeyIndex index_;
    std::array<std::size_t, 2> head_{kNone, kNone};
    std::array<std::size_t, 2> tail_{kNone, kNone};
    std::size_t free_head_ = kNone;
    std::uint64_t held_bytes_ = 0;
    LinkEpoch epoch_ = 0;
    ReassemblyStats stats_;
};

// Moves what the stack has received on a link through the reassembler; the upper stack calls this each tick.
inline ReceiveResult receive_records(Stack& stack, LinkId link, std::span<RecordFragment> scratch, Reassembler& reassembler,
                                     ReassemblySink& sink) {
    const ReceiveResult result = stack.receive(link, scratch);
    for (std::size_t i = 0; i < result.fragments; ++i) {
        reassembler.accept(scratch[i], sink);
        scratch[i] = RecordFragment{};
    }
    return result;
}

} // namespace dv::net
