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

// Limits whose table has an entry for every channel slot the sender can use, the stream limit the receiver grants.
inline ReassemblyLimits reassembly_limits_for(const QueueLimits& queue, std::uint64_t bytes_per_channel, std::uint64_t bytes_total) {
    ReassemblyLimits limits;
    limits.channels = sender_channel_slots(queue);
    limits.bytes_per_channel = bytes_per_channel;
    limits.bytes_total = bytes_total;
    return limits;
}

// Why an open record was reported: Reset is the sender's, Replaced is a new first fragment on its slot, Closed is the upper stack's.
enum class AbortReason : std::uint8_t { Gap, Replaced, Overrun, Reset, Closed, Epoch };

struct ReassemblyStats {
    std::uint64_t completed = 0;
    std::uint64_t streamed = 0; // Records delivered as chunks only: too large for the piece limits from their first chunk, or outgrowing them on the way.
    std::uint64_t aborted = 0; // Reports given to the sink.
    std::uint64_t resets = 0; // Resets received, whether or not a record of theirs was open.
    std::uint64_t refused = 0; // Fragments of a channel slot beyond the table, which a granted stream limit rules out.
    std::uint64_t rejected = 0; // Fragments that do not continue the open record, which an ordered stream rules out.
    std::uint64_t epoch_resets = 0;
};

// A sink sees chunks in order and once each, tentative until the record completes or aborts.
class ReassemblySink {
public:
    virtual ~ReassemblySink() = default;
    virtual void chunk(const RecordFragment& fragment) = 0;
    // Pieces hold the payloads in order, or none when the record streamed.
    virtual void completed(const RecordFragment& last, std::span<const BufferHandle> pieces, bool streamed) = 0;
    // Fires once for each open record that is cancelled, replaced, broken or dropped with its session.
    virtual void aborted(TrafficKind traffic, ChannelId channel, RecordId id, AbortReason reason) = 0;
};

// One per link: it turns ordered fragments into records, one open record per sender channel slot and one for events.
class Reassembler {
public:
    explicit Reassembler(ReassemblyLimits limits);

    void accept(const RecordFragment& fragment, ReassemblySink& sink);
    // At a connection start with the sender's epoch: the same one resumes, a different one starts a new session.
    void begin_link(LinkEpoch epoch, ReassemblySink& sink);
    // Reports every open record as aborted and forgets everything, for a link the upper stack closed.
    void reset(ReassemblySink& sink);

    const ReassemblyStats& stats() const { return stats_; }
    std::uint64_t held_bytes() const { return held_bytes_; }
    std::size_t open_records() const { return open_; }
    std::size_t piece_capacity() const;
    LinkEpoch epoch() const { return epoch_; }
    static constexpr std::uint64_t piece_overhead() { return kPieceOverhead; }

private:
    // A piece's Buffer, its control block and two vector slots.
    static constexpr std::uint64_t kPieceOverhead = sizeof(Buffer) + 2 * sizeof(BufferHandle) + 2 * sizeof(void*);

    struct Entry {
        TrafficKind traffic = TrafficKind::State;
        ChannelId channel = 0; // The open record's own channel, for reports.
        bool open = false;
        bool streamed = false;
        RecordId id = 0;
        std::uint64_t offset = 0; // Contiguous bytes held or streamed from zero.
        std::uint64_t size = 0;
        std::uint64_t piece_bytes = 0;
        std::vector<BufferHandle> pieces;
    };

    void accept_standalone(const RecordFragment& fragment, ReassemblySink& sink);
    void clear(ReassemblySink& sink, AbortReason reason);
    void open_record(Entry& entry, const RecordFragment& fragment);
    void append(Entry& entry, const RecordFragment& fragment, ReassemblySink& sink);
    void store(Entry& entry, const RecordFragment& fragment, std::uint64_t bytes);
    void release_pieces(Entry& entry);
    void close_record(Entry& entry);
    void abort_record(Entry& entry, AbortReason reason, ReassemblySink& sink);

    ReassemblyLimits limits_;
    std::vector<Entry> entries_;
    Entry events_;
    std::size_t open_ = 0;
    std::uint64_t held_bytes_ = 0;
    LinkEpoch epoch_ = 0;
    ReassemblyStats stats_;
};

// Moves what the stack has received on a link through the reassembler, once per tick.
inline ReceiveResult receive_records(Stack& stack, LinkId link, std::span<RecordFragment> scratch, Reassembler& reassembler,
                                     ReassemblySink& sink) {
    const ReceiveResult result = stack.receive(link, scratch);
    if (result.fragments) reassembler.begin_link(result.epoch, sink);
    for (std::size_t i = 0; i < result.fragments; ++i) {
        reassembler.accept(scratch[i], sink);
        scratch[i] = RecordFragment{};
    }
    return result;
}

} // namespace dv::net
