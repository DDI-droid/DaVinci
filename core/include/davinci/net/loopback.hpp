#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <span>
#include <vector>

#include "davinci/net/scheduler.hpp"
#include "davinci/net/stack.hpp"

namespace dv::net {

struct PumpResult {
    std::size_t fragments = 0; // Units queued toward the receiver.
    std::size_t dropped_fragments = 0; // Units lost by the injected drop.
    std::size_t bytes = 0;
    std::size_t records_completed = 0; // Records whose last unit was queued.
    bool source_error = false;
    bool blocked = false; // True when records wait but the receiver's queues have no room.
};

struct LoopbackStats {
    std::uint64_t payload_bytes_sent = 0;
    std::uint64_t payload_bytes_dropped = 0;
    std::uint64_t fragments_sent = 0;
    std::uint64_t fragments_dropped = 0;
    std::uint64_t discarded_fragments = 0;
    std::uint64_t records_completed = 0;
    std::uint64_t blocked_pumps = 0;
    std::uint64_t latest_replacements = 0;
    std::uint64_t latest_index_probes = 0;
    std::uint64_t source_errors = 0;
    std::uint64_t transport_failures = 0;
    std::uint64_t voids_sent = 0;
    std::uint64_t event_units = 0;
    std::uint64_t data_units = 0;
    std::uint64_t held_record_bytes = 0; // Admission charges of accepted records, now.
    std::uint64_t peak_record_bytes = 0;
    std::uint64_t held_chunk_bytes = 0; // Chunks queued toward the receiver, now.
    std::uint64_t peak_chunk_bytes = 0;
    std::array<std::uint64_t, kLaneCount> held_records{}; // Slots held per lane, failed records included.
    std::array<std::uint64_t, kLaneCount> held_lane_record_bytes{};
    std::array<std::uint64_t, kLaneCount> held_lane_chunk_bytes{};
};

// Reads nanoseconds since some fixed time, standing in for the wall clock a real sender uses for epochs.
using EpochClock = std::uint64_t (*)();

// An in-memory transport: each link's LinkSender picks units and the receiver's queues are two bounded rings.
class Loopback final : public Stack {
public:
    // A null clock means the system clock.
    Loopback(QueueLimits limits, std::span<const std::byte> peer_key, EpochClock clock = nullptr);
    Loopback(const Loopback&) = delete;
    Loopback& operator=(const Loopback&) = delete;

    IntentResult apply(const LinkIntent& intent) override;
    std::size_t poll_status(std::span<LinkStatus> into) override;
    SendResult send(LinkId link, std::span<const Record> records) override;
    ReceiveResult receive(LinkId link, std::span<RecordFragment> fragments) override;

    // Queues one send unit from a lane that has room: events first, then data in weighted rounds.
    PumpResult pump(LinkId link);
    bool drop_next_fragment(LinkId link);
    // The receiver reports nothing at the next link loss, so every unfinished record restarts at zero.
    bool forget_progress(LinkId link);
    LoopbackStats stats(LinkId link) const;
    // Link loss drops queued units and records resume where receive() left off (false if statuses are full).
    bool set_link_up(LinkId link, bool up);
    // The epoch a connection start announces to the receiver, or zero for an unknown link.
    LinkEpoch link_epoch(LinkId link) const;

private:
    struct Queued {
        RecordFragment fragment;
        std::size_t slot = kNoSlot;
    };

    struct Ring {
        std::vector<Queued> items;
        std::size_t head = 0;
        std::size_t count = 0;
        std::size_t bytes = 0;
    };

    struct LinkState {
        LinkState(const QueueLimits& limits, SendPools& pools, std::span<const std::byte> endpoint_bytes);

        std::vector<std::byte> endpoint;
        bool up = true;
        bool drop_next = false;
        bool forget = false;
        LinkEpoch epoch = 0;
        LinkSender sender;
        std::array<Ring, kLaneCount> rings;
        std::size_t events_received = 0;
        LoopbackStats stats;
    };

    bool has_status_room(std::size_t count) const;
    // The clock's reading forced above every epoch handed out, so epochs never repeat, fall or reach zero in one run.
    LinkEpoch allocate_epoch();
    IntentResult report_error(LinkId link, LinkError error);
    LaneRoom lane_room(const LinkState& state, std::size_t lane) const;
    void report_failures(LinkId link, LinkState& state);
    static LinkStatus failure_status(LinkId link, const RecordFailure& failure);
    void take_one(LinkState& state, std::size_t lane, std::span<RecordFragment> into, ReceiveResult& result);
    void drop_rings(LinkState& state);
    static void note_peaks(LinkState& state);

    QueueLimits limits_;
    SendPools pools_;
    std::array<FairPool, kLaneCount> chunk_bytes_;
    std::vector<std::byte> peer_key_;
    std::map<LinkId, LinkState> links_;
    std::vector<LinkStatus> statuses_;
    EpochClock clock_;
    LinkEpoch last_epoch_ = 0;
};

} // namespace dv::net
