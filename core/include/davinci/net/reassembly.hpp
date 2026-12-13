#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "davinci/net/key_index.hpp"
#include "davinci/net/stack.hpp"

namespace dv::net {

struct ReassemblyLimits {
    std::size_t channels = 0; // State and stream channels tracked, at least the sender's; idle ones are recycled oldest first.
    std::uint64_t bytes_per_channel = 0; // Piece bytes one open record may hold; a larger record streams and keeps none.
    std::uint64_t bytes_total = 0; // Piece bytes all open records may hold together; the record that would pass it streams.
    std::uint64_t hash_seed = 0; // Zero draws a random seed.
};

enum class AbortReason : std::uint8_t { Gap, Replaced, Overrun, NoRoom };

struct ReassemblyStats {
    std::uint64_t completed = 0;
    std::uint64_t streamed = 0; // Records that outgrew the piece limits and were delivered as chunks only.
    std::uint64_t duplicates = 0; // Fragments or records already delivered.
    std::uint64_t stale = 0; // Fragments of an older record or attempt than the open one.
    std::uint64_t orphans = 0; // Fragments of a record whose start was never seen.
    std::uint64_t aborted = 0;
    std::uint64_t refused = 0; // Fragments of a channel with no table entry free.
    std::uint64_t recycled = 0;
};

// Chunks of the open record arrive in order and once each; completed means every byte arrived; aborted voids the chunks so far.
class ReassemblySink {
public:
    virtual ~ReassemblySink() = default;
    virtual void chunk(const RecordFragment& fragment) = 0;
    // Pieces hold the payloads in order, or none when the record streamed and the chunks were its only delivery.
    virtual void completed(const RecordFragment& last, std::span<const BufferHandle> pieces, bool streamed) = 0;
    virtual void aborted(TrafficKind traffic, ChannelId channel, RecordId id, AbortReason reason) = 0;
};

// One per link epoch, on the receive side of a Stack: delivers each record id once, drops older attempts, never grows past its limits.
class Reassembler {
public:
    explicit Reassembler(ReassemblyLimits limits);

    void accept(const RecordFragment& fragment, ReassemblySink& sink);
    // Forgets every record and channel, for a link that was closed and opened again.
    void reset();

    const ReassemblyStats& stats() const { return stats_; }
    std::uint64_t held_bytes() const { return held_bytes_; }
    std::size_t tracked_channels() const { return index_.size(); }

private:
    static constexpr std::size_t kNone = KeyIndex::kNone;
    static constexpr std::uint64_t kPieceOverhead = 32;

    struct Entry {
        TrafficKind traffic = TrafficKind::State;
        ChannelId channel = 0; // The table key; every event shares channel zero, as events share one FIFO.
        ChannelId record_channel = 0; // The open record's own channel, for reports.
        std::uint64_t hash = 0;
        bool open = false;
        bool listed = false;
        bool has_done = false;
        bool streamed = false;
        RecordId done = 0;
        RecordId id = 0;
        TransferAttempt attempt = 0;
        std::uint64_t offset = 0; // Contiguous bytes held or streamed from zero.
        std::uint64_t size = 0;
        std::uint64_t piece_bytes = 0;
        std::vector<BufferHandle> pieces;
        std::size_t previous = kNone; // Idle list, oldest first.
        std::size_t next = kNone; // Also the free list link.
    };

    void initialize();
    std::size_t acquire(TrafficKind traffic, ChannelId channel);
    void idle_append(std::size_t index);
    void idle_remove(std::size_t index);
    void process(Entry& entry, const RecordFragment& fragment, ReassemblySink& sink);
    void open_record(Entry& entry, const RecordFragment& fragment);
    void append(Entry& entry, const RecordFragment& fragment, ReassemblySink& sink);
    void store(Entry& entry, const RecordFragment& fragment, std::uint64_t bytes);
    void release_pieces(Entry& entry);
    void close_record(Entry& entry);
    void abort_record(Entry& entry, AbortReason reason, ReassemblySink& sink);

    ReassemblyLimits limits_;
    KeyHasher hasher_;
    std::vector<Entry> entries_;
    KeyIndex index_;
    std::size_t free_head_ = kNone;
    std::size_t idle_head_ = kNone;
    std::size_t idle_tail_ = kNone;
    std::uint64_t held_bytes_ = 0;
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
