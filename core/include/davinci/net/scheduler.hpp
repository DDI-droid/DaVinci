#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <vector>

#include "davinci/net/key_index.hpp"
#include "davinci/net/stack.hpp"

namespace dv::net {

inline constexpr std::size_t kDataLane = 0;
inline constexpr std::size_t kEventLane = 1;
inline constexpr std::size_t kLaneCount = 2;
inline constexpr std::size_t kNoSlot = KeyIndex::kNone;

// A shared total: each link is guaranteed half an equal share, the rest is common headroom.
class FairPool {
public:
    FairPool() = default;
    FairPool(std::size_t total, std::size_t links, std::size_t per_link_limit)
        : guarantee_(std::min(per_link_limit, total / (2 * links))), headroom_(total - links * guarantee_) {}

    // Whether a link holding `before` may hold `after`, given that link's own usage.
    bool allows(std::size_t before, std::size_t after) const { return excess_ - excess(before) + excess(after) <= headroom_; }
    void move(std::size_t before, std::size_t after) { excess_ = excess_ - excess(before) + excess(after); }
    // The most a link holding `used` can add right now.
    std::size_t room(std::size_t used) const { return (used < guarantee_ ? guarantee_ - used : 0) + (headroom_ - excess_); }
    // The most one link can ever hold when every other link holds nothing.
    std::size_t largest() const { return guarantee_ + headroom_; }
    std::size_t guarantee() const { return guarantee_; }

private:
    std::size_t excess(std::size_t used) const { return used > guarantee_ ? used - guarantee_ : 0; }

    std::size_t guarantee_ = 0;
    std::size_t headroom_ = 0;
    std::size_t excess_ = 0;
};

// Admission pools shared by every link of one transport, built from limits that passed check_limits.
struct SendPools {
    explicit SendPools(const QueueLimits& limits);

    std::array<FairPool, kLaneCount> records;
    std::array<FairPool, kLaneCount> bytes;
};

// What the transport can take now on one lane, where N1 adds per-channel credit.
struct LaneRoom {
    bool open = false;
    std::size_t bytes = 0;
};

using LaneRooms = std::array<LaneRoom, kLaneCount>;

struct Admission {
    SendCode code = SendCode::Accepted;
    RefusalReason reason = RefusalReason::None;
    bool replaced = false;
    RecordId replaced_id = 0;
    RecordId id = 0;
};

// One unit chosen for the next packet, with the slot and lane to report it back.
struct SendUnit {
    RecordFragment fragment;
    std::size_t slot = kNoSlot;
    std::size_t lane = kDataLane;
};

// Idle means nothing queued, Blocked means no lane has room, SourceFailed means the unit is a reset.
enum class PickKind : std::uint8_t { Unit, Idle, Blocked, SourceFailed };

struct RecordFailure {
    RecordId id = 0;
    TrafficKind traffic = TrafficKind::State;
    ChannelId channel = 0;
    LinkError error = LinkError::None;
};

struct SchedulerStats {
    std::uint64_t latest_replacements = 0;
    std::uint64_t latest_index_probes = 0;
    std::uint64_t channel_index_probes = 0;
    std::uint64_t id_index_probes = 0;
    std::uint64_t source_errors = 0;
    std::uint64_t event_units = 0;
    std::uint64_t data_units = 0;
    std::uint64_t peak_record_bytes = 0;
};

// What the receiving side holds of each record when a connection resumes: bytes handed up, or kFinished when it took the whole record or its reset.
class ResumeQuery {
public:
    static constexpr std::uint64_t kFinished = std::numeric_limits<std::uint64_t>::max();
    virtual ~ResumeQuery() = default;
    virtual std::uint64_t handed_up(RecordId id, bool event, std::uint32_t channel_slot) = 0;
};

// How a transport reads a source; it may let other threads use the sender meanwhile, as the pick checks its record is unchanged afterwards.
class SourceReader {
public:
    virtual ~SourceReader() = default;
    virtual BufferHandle read(const RecordSourceHandle& source, std::uint64_t offset, std::size_t bytes) = 0;
};

// The send side of one link for any transport: admission, events first, deficit round robin, resume after loss.
class LinkSender {
public:
    LinkSender(const QueueLimits& limits, SendPools& pools);
    ~LinkSender();
    LinkSender(const LinkSender&) = delete;
    LinkSender& operator=(const LinkSender&) = delete;

    void set_reader(SourceReader* reader) { reader_ = reader; }
    Admission admit(const Record& record);
    // Picks among lanes with room, events first within their budget, and turns a failed record into a reset.
    PickKind pick(const LaneRooms& rooms, SendUnit& unit) { return pick(rooms, {}, unit); }
    // Also skips a channel whose slot has less room than its next unit; an empty span means every channel has room.
    PickKind pick(const LaneRooms& rooms, std::span<const std::uint32_t> channel_room, SendUnit& unit);
    // The slot of a held record by its id, or kNoSlot, for the progress and resume messages of a transport.
    std::size_t find(RecordId id);
    bool events_waiting() const { return event_head_ != kNone; }
    bool data_waiting() const { return active_head_ != kNone; }
    std::size_t channel_records(std::size_t channel_slot) const { return channels_[channel_slot].records; }
    std::size_t channel_slots() const { return channels_.size(); }
    ChannelWeight channel_weight(std::size_t channel_slot) const { return channels_[channel_slot].weight; }
    // Whether a data unit could go if the data lane were open: some channel with unsent records has room for its next chunk.
    bool data_ready(std::span<const std::uint32_t> channel_room) const;
    // The receiving lower stack handed these bytes to its upper stack in order, which is not a transport ack.
    bool delivered(std::size_t slot, RecordId id, std::uint64_t offset, std::uint64_t bytes, bool last);
    // The receiving lower stack handed up the reset of a failed record.
    bool marker_delivered(std::size_t slot, RecordId id);
    // The receiver handed up more of a record, which is the next bytes after what it handed up before, or its reset by id.
    bool progress(RecordId id, std::uint64_t bytes, bool last, bool marker);
    // A record that was sent but not handed up goes back to the queue from its handed-up offset, as when a transport reports its packet lost.
    bool requeue(RecordId id);
    // The connection dropped: records resume at the offset handed up, or at zero when none was.
    void link_lost(bool keep_progress);
    // A new connection with the receiver's own account: sets every record's handed-up offset, finishes what it took, then resumes the rest.
    void resume(ResumeQuery& query);
    // Frees every record and returns how many were cancelled, failed ones included.
    std::size_t cancel_all();
    bool pop_failure(RecordFailure& failure);

    std::size_t records() const { return records_[kDataLane] + records_[kEventLane]; }
    std::size_t records(std::size_t lane) const { return records_[lane]; }
    std::size_t record_bytes() const { return bytes_[kDataLane] + bytes_[kEventLane]; }
    std::size_t record_bytes(std::size_t lane) const { return bytes_[lane]; }
    const SchedulerStats& stats() const { return stats_; }

private:
    static constexpr std::size_t kNone = KeyIndex::kNone;

    enum class SlotState : std::uint8_t { Free, Pending, Sent, Failed };

    struct Slot {
        Record record;
        RecordId id = 0;
        std::uint64_t size = 0;
        std::uint64_t sent = 0;
        std::uint64_t delivered = 0;
        std::uint64_t latest_hash = 0;
        std::size_t charge = 0;
        std::size_t channel = kNone;
        std::size_t previous = kNone; // Position in its FIFO: a channel's or the events'.
        std::size_t next = kNone;
        std::size_t order_previous = kNone; // Position among every held record, oldest first.
        std::size_t order_next = kNone;
        std::size_t free_next = kNone; // Also the failure list link.
        SlotState state = SlotState::Free;
        LinkError failure = LinkError::None;
        bool event = false;
        bool latest = false;
        bool voiding = false; // Failed and its reset is not yet handed up.
        bool unreported = false; // Failed and its failure is not yet reported.
    };

    struct Channel {
        TrafficKind traffic = TrafficKind::State;
        ChannelId id = 0;
        std::uint64_t hash = 0;
        std::size_t head = kNone; // Records not yet fully sent, oldest first.
        std::size_t tail = kNone;
        std::size_t ring_previous = kNone; // Channels with unsent records form a round-robin ring.
        std::size_t ring_next = kNone;
        std::size_t free_next = kNone;
        std::size_t records = 0; // Held records, sent or not.
        std::size_t bytes = 0;
        std::uint64_t deficit = 0;
        ChannelWeight weight = 1;
    };

    static std::size_t kind_index(TrafficKind traffic) { return traffic == TrafficKind::State ? 0 : 1; }

    std::uint64_t id_hash(RecordId id) const;
    std::size_t find_latest(const Record& record);
    void link_latest(std::size_t slot);
    void unlink_latest(std::size_t slot);
    std::size_t find_channel(TrafficKind traffic, ChannelId channel);
    std::size_t create_channel(TrafficKind traffic, ChannelId channel);
    void free_channel(std::size_t channel);
    std::size_t take_slot(std::size_t lane);
    void release_slot(std::size_t slot);
    void uncharge(std::size_t slot);
    void fail(std::size_t slot);
    void order_append(std::size_t slot);
    void order_remove(std::size_t slot);
    void append_fifo(std::size_t slot);
    void remove_fifo(std::size_t slot);
    void activate(std::size_t channel);
    void deactivate(std::size_t channel);
    void grant(std::size_t channel);
    void advance();
    std::size_t data_candidate(std::span<const std::uint32_t> channel_room);
    std::size_t chunk_of(std::size_t slot) const;
    bool head_fits(std::span<const std::uint32_t> channel_room, std::size_t channel) const;
    bool read_payload(const Slot& slot, std::size_t chunk, BufferHandle& payload) const;

    QueueLimits limits_;
    SendPools& pools_;
    SourceReader* reader_ = nullptr;
    KeyHasher hasher_;
    std::vector<Slot> slots_;
    std::vector<Channel> channels_;
    KeyIndex latest_index_;
    KeyIndex channel_index_;
    KeyIndex id_index_;
    std::array<std::size_t, kLaneCount> lane_records_{};
    std::array<std::size_t, kLaneCount> lane_bytes_{};
    std::array<std::size_t, kLaneCount> free_head_{};
    std::array<std::size_t, kLaneCount> records_{};
    std::array<std::size_t, kLaneCount> bytes_{};
    std::array<std::size_t, 2> kind_channels_{};
    std::size_t channel_free_ = kNone;
    std::size_t active_count_ = 0;
    std::size_t active_head_ = kNone;
    std::size_t serving_ = kNone;
    std::size_t event_head_ = kNone;
    std::size_t event_tail_ = kNone;
    std::size_t order_head_ = kNone;
    std::size_t order_tail_ = kNone;
    std::size_t failed_head_ = kNone;
    std::size_t failed_tail_ = kNone;
    std::size_t events_since_data_ = 0;
    RecordId next_id_ = 1;
    SchedulerStats stats_;
};

} // namespace dv::net
