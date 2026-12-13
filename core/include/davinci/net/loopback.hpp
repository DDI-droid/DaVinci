#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <span>
#include <vector>

#include "davinci/net/stack.hpp"

namespace dv::net {

struct PumpResult {
    std::size_t fragments = 0; // Units queued toward the receiver.
    std::size_t dropped_fragments = 0; // Units lost by the injected drop.
    std::size_t bytes = 0;
    std::size_t records_completed = 0; // Records whose last unit was queued.
    bool source_error = false;
};

struct LoopbackStats {
    std::uint64_t payload_bytes_sent = 0;
    std::uint64_t payload_bytes_dropped = 0;
    std::uint64_t fragments_sent = 0;
    std::uint64_t fragments_dropped = 0;
    std::uint64_t records_completed = 0;
    std::uint64_t latest_replacements = 0;
    std::uint64_t latest_index_probes = 0;
    std::uint64_t source_errors = 0;
    std::uint64_t event_units = 0;
    std::uint64_t data_units = 0;
    std::uint64_t held_record_bytes = 0; // Windows of accepted records, now.
    std::uint64_t peak_record_bytes = 0;
    std::uint64_t held_chunk_bytes = 0; // Chunks queued toward the receiver, now.
    std::uint64_t peak_chunk_bytes = 0;
};

class Loopback final : public Stack {
public:
    Loopback(QueueLimits limits, std::span<const std::byte> peer_key);

    IntentResult apply(const LinkIntent& intent) override;
    std::size_t poll_status(std::span<LinkStatus> into) override;
    SendResult send(LinkId link, std::span<const Record> records) override;
    ReceiveResult receive(LinkId link, std::span<RecordFragment> fragments) override;

    // Queues one send unit: the next event unit, or else the next data unit in weighted rounds.
    PumpResult pump(LinkId link);
    bool drop_next_fragment(LinkId link);
    LoopbackStats stats(LinkId link) const;
    // Link loss keeps accepted records and restarts each from offset zero under a newer attempt.
    bool set_link_up(LinkId link, bool up);

private:
    static constexpr std::size_t kNone = static_cast<std::size_t>(-1);
    static constexpr std::size_t kChainLimit = 8; // Longest hash chain; a longer one is refused as backpressure.
    static constexpr std::size_t kDataLane = 0;
    static constexpr std::size_t kEventLane = 1;

    enum class SlotState : std::uint8_t { Free, Pending, Sent };

    struct LaneBudget {
        std::size_t records = 0;
        std::size_t record_bytes_per_link = 0;
        std::size_t record_bytes_total = 0;
        std::size_t chunks = 0;
        std::size_t chunk_bytes_per_link = 0;
        std::size_t chunk_bytes_total = 0;
        std::size_t record_bytes_per_channel = 0;
        std::size_t channels = 0;
    };

    struct Slot {
        Record record;
        RecordId id = 0;
        TransferAttempt attempt = 0;
        std::uint64_t size = 0;
        std::uint64_t sent = 0;
        std::uint64_t enqueue_order = 0;
        std::size_t window = 0;
        std::size_t channel = kNone;
        std::size_t previous = kNone; // Position in its FIFO: channel or event.
        std::size_t next = kNone;
        std::size_t latest_previous = kNone;
        std::size_t latest_next = kNone;
        std::size_t free_next = kNone;
        SlotState state = SlotState::Free;
        bool event = false;
        bool latest = false;
    };

    struct Channel {
        TrafficKind traffic = TrafficKind::State;
        ChannelId id = 0;
        std::size_t head = kNone; // Pending records, oldest first.
        std::size_t tail = kNone;
        std::size_t ring_previous = kNone; // Active channels form a round-robin ring.
        std::size_t ring_next = kNone;
        std::size_t bucket_previous = kNone;
        std::size_t bucket_next = kNone; // Also the free-list link while unused.
        std::size_t records = 0; // Accepted records, pending or sent.
        std::size_t bytes = 0;
        std::uint64_t deficit = 0;
        ChannelWeight weight = 1;
    };

    struct Queued {
        RecordFragment fragment;
        std::size_t slot = kNone;
    };

    struct Ring {
        std::vector<Queued> items;
        std::size_t head = 0;
        std::size_t count = 0;
        std::size_t bytes = 0;
    };

    struct LinkState {
        explicit LinkState(const std::array<LaneBudget, 2>& budget);

        std::vector<std::byte> endpoint;
        bool up = false;
        bool drop_next = false;
        std::vector<Slot> slots;
        std::array<std::size_t, 2> free_head{};
        std::array<std::size_t, 2> records{};
        std::array<std::size_t, 2> record_bytes{};
        std::vector<Channel> channels;
        std::size_t channel_free_head = kNone;
        std::vector<std::size_t> channel_buckets;
        std::vector<std::size_t> channel_bucket_counts;
        std::vector<std::size_t> latest_buckets;
        std::vector<std::size_t> latest_bucket_counts;
        std::size_t active_head = kNone;
        std::size_t serving = kNone;
        std::size_t event_head = kNone;
        std::size_t event_tail = kNone;
        std::size_t events_since_data = 0;
        std::array<Ring, 2> rings;
        std::vector<std::size_t> reconnect_order;
        RecordId next_record_id = 1;
        std::uint64_t next_enqueue = 1;
        LoopbackStats stats;
    };

    static std::size_t hash_key(TrafficKind traffic, ChannelId channel, RecordKey key);
    bool has_status_room(std::size_t count) const;
    IntentResult report_error(LinkId link, LinkError error);

    SendCode admit(LinkState& state, const Record& record, std::size_t& replaced);
    std::size_t find_latest(LinkState& state, const Record& record);
    std::size_t latest_bucket(const LinkState& state, const Record& record) const;
    void link_latest(LinkState& state, std::size_t slot);
    void unlink_latest(LinkState& state, std::size_t slot);
    std::size_t channel_bucket(const LinkState& state, TrafficKind traffic, ChannelId channel) const;
    std::size_t find_channel(const LinkState& state, TrafficKind traffic, ChannelId channel) const;
    std::size_t create_channel(LinkState& state, TrafficKind traffic, ChannelId channel);
    void free_channel(LinkState& state, std::size_t channel);
    std::size_t take_slot(LinkState& state, std::size_t lane);
    void release_slot(LinkState& state, std::size_t slot);

    void append_fifo(LinkState& state, std::size_t slot);
    void remove_fifo(LinkState& state, std::size_t slot);
    void activate(LinkState& state, std::size_t channel);
    void deactivate(LinkState& state, std::size_t channel);
    void grant(LinkState& state, std::size_t channel);
    void advance(LinkState& state);
    std::size_t data_candidate(LinkState& state);
    void charge_unit(LinkState& state, std::size_t slot, std::size_t bytes);
    PumpResult fail_source(LinkState& state, std::size_t slot);
    void drain_ring(LinkState& state, std::size_t lane, std::span<RecordFragment> into, ReceiveResult& result);
    void drop_rings(LinkState& state);
    void restart_records(LinkState& state);
    void note_peaks(LinkState& state);

    QueueLimits limits_;
    std::array<LaneBudget, 2> budget_{};
    std::vector<std::byte> peer_key_;
    std::map<LinkId, LinkState> links_;
    std::vector<LinkStatus> statuses_;
    std::array<std::size_t, 2> total_record_bytes_{};
    std::array<std::size_t, 2> total_chunk_bytes_{};
};

} // namespace dv::net
