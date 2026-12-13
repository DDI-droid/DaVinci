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
    std::size_t fragments = 0;
    std::size_t bytes = 0;
    std::size_t records_completed = 0;
};

struct LoopbackStats {
    std::uint64_t payload_bytes_sent = 0;
    std::uint64_t fragments_sent = 0;
    std::uint64_t records_completed = 0;
    std::uint64_t latest_replacements = 0;
};

class Loopback final : public Stack {
public:
    Loopback(QueueLimits limits, std::span<const std::byte> peer_key);

    IntentResult apply(const LinkIntent& intent) override;
    std::size_t poll_status(std::span<LinkStatus> into) override;
    SendResult send(LinkId link, std::span<const Record> records) override;
    ReceiveResult receive(LinkId link, std::span<RecordFragment> fragments) override;

    // Advances a bounded number of shared-buffer fragments without copying payload bytes.
    PumpResult pump(LinkId link, std::size_t max_fragments = 1);
    LoopbackStats stats(LinkId link) const;

    // Simulates transport loss or recovery without discarding accepted records.
    bool set_link_up(LinkId link, bool up);

private:
    static constexpr std::size_t kNone = static_cast<std::size_t>(-1);

    enum class SlotState : std::uint8_t { Free, Pending, Ready };

    struct Queue {
        std::size_t head = kNone;
        std::size_t tail = kNone;
    };

    struct Slot {
        Record record;
        RecordId record_id = 0;
        std::size_t sent_bytes = 0;
        std::size_t enqueue_order = 0;
        std::size_t queue_previous = kNone;
        std::size_t queue_next = kNone;
        std::size_t latest_previous = kNone;
        std::size_t latest_next = kNone;
        std::size_t free_next = kNone;
        SlotState state = SlotState::Free;
        bool latest_indexed = false;
    };

    struct LinkState {
        explicit LinkState(const QueueLimits& limits);
        std::vector<std::byte> endpoint;
        struct QueuedFragment {
            RecordFragment fragment;
            std::size_t slot = static_cast<std::size_t>(-1);
        };

        std::vector<Slot> slots;
        std::array<Queue, 3> pending;
        std::vector<QueuedFragment> fragments;
        std::size_t fragment_head = 0;
        std::size_t fragment_count = 0;
        std::size_t fragment_bytes = 0;
        std::vector<std::size_t> latest_buckets;
        std::size_t free_head = kNone;
        std::size_t free_count = 0;
        RecordId next_record_id = 1;
        std::size_t next_enqueue_order = 1;
        bool up = false;
        LoopbackStats stats;
    };

    struct PlanEntry {
        const Record* source = nullptr;
        std::size_t replace_slot = kNone;
        bool keep = true;
    };

    struct BatchEntry {
        std::uint64_t epoch = 0;
        TrafficKind traffic = TrafficKind::State;
        ChannelId channel = 0;
        RecordKey key = 0;
        std::size_t plan_index = kNone;
    };

    static std::size_t traffic_index(TrafficKind traffic);
    static std::size_t hash_key(TrafficKind traffic, ChannelId channel, RecordKey key);
    bool has_status_room(std::size_t count) const;
    IntentResult report_error(LinkId link, LinkError error);
    std::size_t find_latest(const LinkState& state, const Record& record) const;
    void add_latest(LinkState& state, std::size_t slot);
    void remove_latest(LinkState& state, std::size_t slot);
    static void append(Queue& queue, LinkState& state, std::size_t slot);
    static void remove(Queue& queue, LinkState& state, std::size_t slot);
    static std::size_t pop_free(LinkState& state);
    static void free_slot(LinkState& state, std::size_t slot);
    std::size_t next_pending(const LinkState& state) const;
    std::size_t batch_find(TrafficKind traffic, ChannelId channel, RecordKey key) const;
    void batch_insert(TrafficKind traffic, ChannelId channel, RecordKey key, std::size_t plan_index);
    void begin_batch();

    QueueLimits limits_;
    std::vector<std::byte> peer_key_;
    std::map<LinkId, LinkState> links_;
    std::vector<LinkStatus> statuses_;
    std::vector<PlanEntry> plan_;
    std::vector<BatchEntry> batch_table_;
    std::uint64_t batch_epoch_ = 0;
};

} // namespace dv::net
