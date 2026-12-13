#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "davinci/base.hpp"
#include "davinci/net/stack.hpp"

namespace dv::net {

struct ReassemblyLimits {
    std::size_t channels = 0; // One entry per sender channel slot, so at least sender_channel_slots.
    std::uint64_t bytes_per_channel = 0; // Piece bytes one open record may hold before it streams.
    std::uint64_t bytes_total = 0; // Piece bytes all open records may hold, at least bytes_per_channel.
};

enum class ReassemblyProblem : std::uint8_t { None, Channels, Bytes };

ReassemblyProblem check_reassembly_limits(const ReassemblyLimits& limits);
const char* reassembly_problem_name(ReassemblyProblem problem);

// Limits whose table has an entry for every channel slot the sender can use, so no record is ever refused.
inline ReassemblyLimits reassembly_limits_for(const QueueLimits& queue, std::uint64_t bytes_per_channel, std::uint64_t bytes_total) {
    ReassemblyLimits limits;
    limits.channels = sender_channel_slots(queue);
    limits.bytes_per_channel = bytes_per_channel;
    limits.bytes_total = bytes_total;
    return limits;
}

inline bool reassembly_covers(const ReassemblyLimits& limits, const QueueLimits& queue) {
    return limits.channels >= sender_channel_slots(queue);
}

enum class AbortReason : std::uint8_t { Gap, Replaced, Overrun, Voided, Orphan, Reset, Epoch, StaleEpoch, NoRoom, StaleInstance };

struct ReassemblyStats {
    std::uint64_t completed = 0;
    std::uint64_t streamed = 0; // Records that outgrew the piece limits and were delivered as chunks only.
    std::uint64_t duplicates = 0; // Fragments of records already delivered.
    std::uint64_t stale = 0; // Fragments of an older record, attempt or channel instance than the one held.
    std::uint64_t orphans = 0; // Fragments of a record whose start was never seen.
    std::uint64_t aborted = 0; // Reports given to the sink.
    std::uint64_t repeats = 0; // Reports suppressed because the record was already reported.
    std::uint64_t voids = 0; // Void markers received.
    std::uint64_t refused = 0; // Fragments of a channel slot beyond the table.
    std::uint64_t epoch_resets = 0;
    std::uint64_t stale_epoch = 0; // Fragments of an older link epoch or with none.
};

// A sink sees chunks in order and once each, tentative until the record completes or aborts.
class ReassemblySink {
public:
    virtual ~ReassemblySink() = default;
    virtual void chunk(const RecordFragment& fragment) = 0;
    // Pieces hold the payloads in order, or none when the record streamed.
    virtual void completed(const RecordFragment& last, std::span<const BufferHandle> pieces, bool streamed) = 0;
    // Fires once per lost record, again if the record reopens and is lost again, within the report window.
    virtual void aborted(TrafficKind traffic, ChannelId channel, RecordId id, AbortReason reason) = 0;
};

// One per link, one entry per sender channel slot: each id delivered once per lifetime, each loss reported once.
class Reassembler {
public:
    // Reports kept at least, and twice the table size when that is more.
    static constexpr std::size_t kMinReports = 64;

    explicit Reassembler(ReassemblyLimits limits);

    void accept(const RecordFragment& fragment, ReassemblySink& sink);
    // At a connection start with the sender's announced epoch: a different one replaces ours whatever its order.
    void begin_link(LinkEpoch epoch, ReassemblySink& sink);
    // Reports every open record as aborted and forgets everything, for a link the upper stack closed.
    void reset(ReassemblySink& sink);

    const ReassemblyStats& stats() const { return stats_; }
    std::uint64_t held_bytes() const { return held_bytes_; }
    std::size_t tracked_channels() const { return used_; }
    std::size_t piece_capacity() const;
    std::size_t report_window() const { return window_; }
    LinkEpoch epoch() const { return epoch_; }
    static constexpr std::uint64_t piece_overhead() { return kPieceOverhead; }

private:
    // A piece's Buffer, its control block and two vector slots.
    static constexpr std::uint64_t kPieceOverhead = sizeof(Buffer) + 2 * sizeof(BufferHandle) + 2 * sizeof(void*);

    // One open record per slot, with a slot's records arriving in id order within an instance.
    struct Entry {
        TrafficKind traffic = TrafficKind::State;
        ChannelId record_channel = 0; // The open record's own channel, for reports.
        ChannelInstance instance = 0;
        bool open = false;
        bool has_done = false;
        bool streamed = false;
        RecordId done = 0; // Highest id delivered or voided.
        RecordId high = 0; // Highest id opened or voided, so an older id never opens.
        RecordId id = 0;
        std::uint64_t opening = 0; // Serial of the latest opening of id, so a report made before it no longer counts.
        TransferAttempt attempt = 0;
        std::uint64_t offset = 0; // Contiguous bytes held or streamed from zero.
        std::uint64_t size = 0;
        std::uint64_t piece_bytes = 0;
        std::vector<BufferHandle> pieces;
    };

    struct Reported {
        LinkEpoch epoch = 0;
        RecordId id = 0;
        std::uint64_t at = 0; // Openings counted when the report was made.
    };

    void initialize();
    void clear(ReassemblySink& sink, AbortReason reason);
    void start_epoch(LinkEpoch epoch, ReassemblySink& sink);
    Reported* find_report(LinkEpoch epoch, RecordId id);
    void report(ReassemblySink& sink, TrafficKind traffic, ChannelId channel, RecordId id, AbortReason reason, LinkEpoch epoch,
                std::uint64_t opening);
    void begin_instance(Entry& entry, const RecordFragment& fragment, ReassemblySink& sink);
    void process(Entry& entry, const RecordFragment& fragment, ReassemblySink& sink);
    void void_record(Entry& entry, const RecordFragment& fragment, ReassemblySink& sink);
    void open_record(Entry& entry, const RecordFragment& fragment);
    void append(Entry& entry, const RecordFragment& fragment, ReassemblySink& sink);
    void store(Entry& entry, const RecordFragment& fragment, std::uint64_t bytes);
    void release_pieces(Entry& entry);
    void close_record(Entry& entry);
    void abort_record(Entry& entry, AbortReason reason, ReassemblySink& sink);

    ReassemblyLimits limits_;
    std::size_t window_;
    std::vector<Entry> entries_;
    Entry events_;
    std::vector<Reported> reports_;
    std::size_t reports_next_ = 0;
    std::uint64_t openings_ = 0;
    std::size_t used_ = 0;
    std::uint64_t held_bytes_ = 0;
    LinkEpoch epoch_ = 0;
    ReassemblyStats stats_;
};

// Moves what the stack has received on a link through the reassembler, once per tick.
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
