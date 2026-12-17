#include "davinci/net/scheduler.hpp"

#include <limits>
#include <utility>

#include "davinci/base.hpp"

namespace dv::net {

namespace {

constexpr std::size_t kNone = KeyIndex::kNone;

template <typename Node>
void link_append(std::vector<Node>& nodes, std::size_t& head, std::size_t& tail, std::size_t index) {
    Node& node = nodes[index];
    node.previous = tail;
    node.next = kNone;
    if (tail == kNone) head = index;
    else nodes[tail].next = index;
    tail = index;
}

template <typename Node>
void link_remove(std::vector<Node>& nodes, std::size_t& head, std::size_t& tail, std::size_t index) {
    Node& node = nodes[index];
    if (node.previous == kNone) head = node.next;
    else nodes[node.previous].next = node.next;
    if (node.next == kNone) tail = node.previous;
    else nodes[node.next].previous = node.previous;
    node.previous = kNone;
    node.next = kNone;
}

bool pool_fits(std::size_t total, std::size_t per_link, std::size_t links, std::size_t minimum) {
    return std::min(per_link, total / (2 * links)) >= minimum;
}

Admission refuse(SendCode code, RefusalReason reason) {
    Admission admission;
    admission.code = code;
    admission.reason = reason;
    return admission;
}

} // namespace

LimitProblem check_limits(const QueueLimits& q) {
    constexpr std::size_t kMaxLinks = std::size_t(1) << 20;
    constexpr std::size_t kMaxTotal = std::numeric_limits<std::size_t>::max() / 4;
    if (q.max_links == 0 || q.max_links > kMaxLinks) return LimitProblem::Links;
    if (q.max_status_events < 2) return LimitProblem::StatusEvents;
    const std::size_t unit = q.max_send_unit_bytes;
    if (unit == 0 || unit > (std::uint64_t(1) << 32)) return LimitProblem::SendUnit;
    if (q.min_unit_cost == 0 || q.min_unit_cost > unit) return LimitProblem::UnitCost;
    if (q.max_events_per_round == 0) return LimitProblem::EventRound;
    const std::size_t links = q.max_links;

    const DataLimits& d = q.data;
    if (d.records_per_link == 0 || d.records_per_channel == 0 || d.records_per_channel > d.records_per_link ||
        d.records_per_link > d.records_total || d.records_total > kMaxTotal || d.channels_per_kind == 0 ||
        d.channels_per_kind > kMaxChannelSlots / 2 || !pool_fits(d.records_total, d.records_per_link, links, 1))
        return LimitProblem::DataRecords;
    if (d.bytes_per_channel < unit || d.bytes_per_channel > d.bytes_per_link || d.bytes_per_link > d.bytes_total ||
        d.bytes_total > kMaxTotal || !pool_fits(d.bytes_total, d.bytes_per_link, links, unit))
        return LimitProblem::DataBytes;
    if (d.chunks_per_link == 0 || d.chunk_bytes_per_link < unit || d.chunk_bytes_per_link > d.chunk_bytes_total ||
        d.chunk_bytes_total > kMaxTotal || !pool_fits(d.chunk_bytes_total, d.chunk_bytes_per_link, links, unit))
        return LimitProblem::DataChunks;

    const EventLimits& e = q.events;
    if (e.records_per_link == 0 || e.records_per_link > e.records_total || e.records_total > kMaxTotal ||
        !pool_fits(e.records_total, e.records_per_link, links, 1))
        return LimitProblem::EventRecords;
    if (e.bytes_per_link < unit || e.bytes_per_link > e.bytes_total || e.bytes_total > kMaxTotal ||
        !pool_fits(e.bytes_total, e.bytes_per_link, links, unit))
        return LimitProblem::EventBytes;
    if (e.chunks_per_link == 0 || e.chunk_bytes_per_link < unit || e.chunk_bytes_per_link > e.chunk_bytes_total ||
        e.chunk_bytes_total > kMaxTotal || !pool_fits(e.chunk_bytes_total, e.chunk_bytes_per_link, links, unit))
        return LimitProblem::EventChunks;
    return LimitProblem::None;
}

const char* limit_problem_name(LimitProblem problem) {
    switch (problem) {
    case LimitProblem::None: return "none";
    case LimitProblem::Links: return "max_links";
    case LimitProblem::StatusEvents: return "max_status_events";
    case LimitProblem::SendUnit: return "max_send_unit_bytes";
    case LimitProblem::UnitCost: return "min_unit_cost";
    case LimitProblem::EventRound: return "max_events_per_round";
    case LimitProblem::DataRecords: return "data record limits";
    case LimitProblem::DataBytes: return "data byte limits";
    case LimitProblem::DataChunks: return "data chunk limits";
    case LimitProblem::EventRecords: return "event record limits";
    case LimitProblem::EventBytes: return "event byte limits";
    case LimitProblem::EventChunks: return "event chunk limits";
    }
    return "unknown";
}

SendPools::SendPools(const QueueLimits& limits) {
    records[kDataLane] = FairPool(limits.data.records_total, limits.max_links, limits.data.records_per_link);
    bytes[kDataLane] = FairPool(limits.data.bytes_total, limits.max_links, limits.data.bytes_per_link);
    records[kEventLane] = FairPool(limits.events.records_total, limits.max_links, limits.events.records_per_link);
    bytes[kEventLane] = FairPool(limits.events.bytes_total, limits.max_links, limits.events.bytes_per_link);
}

LinkSender::LinkSender(const QueueLimits& limits, SendPools& pools)
    : limits_(limits), pools_(pools), hasher_(limits.hash_seed), slots_(limits.data.records_per_link + limits.events.records_per_link),
      channels_(2 * limits.data.channels_per_kind), latest_index_(limits.data.records_per_link), channel_index_(2 * limits.data.channels_per_kind),
      id_index_(limits.data.records_per_link + limits.events.records_per_link) {
    const std::size_t data_records = limits.data.records_per_link;
    lane_records_ = {data_records, limits.events.records_per_link};
    lane_bytes_ = {limits.data.bytes_per_link, limits.events.bytes_per_link};
    for (std::size_t i = 0; i < slots_.size(); ++i) {
        slots_[i].event = i >= data_records;
        slots_[i].free_next = i + 1 < slots_.size() && i + 1 != data_records ? i + 1 : kNone;
    }
    free_head_[kDataLane] = data_records ? 0 : kNone;
    free_head_[kEventLane] = limits.events.records_per_link ? data_records : kNone;
    for (std::size_t i = 0; i < channels_.size(); ++i) channels_[i].free_next = i + 1 < channels_.size() ? i + 1 : kNone;
    channel_free_ = channels_.empty() ? kNone : 0;
}

LinkSender::~LinkSender() {
    for (std::size_t lane = 0; lane < kLaneCount; ++lane) {
        pools_.records[lane].move(records_[lane], 0);
        pools_.bytes[lane].move(bytes_[lane], 0);
    }
}

std::size_t LinkSender::find_latest(const Record& record) {
    const std::uint64_t hash = hasher_(static_cast<std::uint8_t>(record.traffic), record.channel, record.key);
    return latest_index_.find(
        hash,
        [&](std::size_t index) {
            const Record& other = slots_[index].record;
            return other.traffic == record.traffic && other.channel == record.channel && other.key == record.key;
        },
        stats_.latest_index_probes);
}

void LinkSender::link_latest(std::size_t index) {
    Slot& slot = slots_[index];
    slot.latest_hash = hasher_(static_cast<std::uint8_t>(slot.record.traffic), slot.record.channel, slot.record.key);
    latest_index_.insert(slot.latest_hash, index, stats_.latest_index_probes);
    slot.latest = true;
}

void LinkSender::unlink_latest(std::size_t index) {
    Slot& slot = slots_[index];
    latest_index_.erase(slot.latest_hash, index);
    slot.latest = false;
}

std::size_t LinkSender::find_channel(TrafficKind traffic, ChannelId channel) {
    const std::uint64_t hash = hasher_(static_cast<std::uint8_t>(traffic), channel, 0);
    return channel_index_.find(
        hash, [&](std::size_t index) { return channels_[index].traffic == traffic && channels_[index].id == channel; },
        stats_.channel_index_probes);
}

std::size_t LinkSender::create_channel(TrafficKind traffic, ChannelId channel) {
    const std::size_t index = channel_free_;
    DV_CHECK(index != kNone, "network channel accounting failed");
    channel_free_ = channels_[index].free_next;
    Channel& created = channels_[index];
    created = Channel{};
    created.traffic = traffic;
    created.id = channel;
    created.hash = hasher_(static_cast<std::uint8_t>(traffic), channel, 0);
    channel_index_.insert(created.hash, index, stats_.channel_index_probes);
    ++kind_channels_[kind_index(traffic)];
    return index;
}

void LinkSender::free_channel(std::size_t index) {
    Channel& channel = channels_[index];
    channel_index_.erase(channel.hash, index);
    --kind_channels_[kind_index(channel.traffic)];
    channel.deficit = 0;
    channel.free_next = channel_free_;
    channel_free_ = index;
}

std::size_t LinkSender::take_slot(std::size_t lane) {
    const std::size_t index = free_head_[lane];
    DV_CHECK(index != kNone, "network slot accounting failed");
    free_head_[lane] = slots_[index].free_next;
    slots_[index].free_next = kNone;
    return index;
}

void LinkSender::order_append(std::size_t index) {
    Slot& slot = slots_[index];
    slot.order_previous = order_tail_;
    slot.order_next = kNone;
    if (order_tail_ == kNone) order_head_ = index;
    else slots_[order_tail_].order_next = index;
    order_tail_ = index;
}

void LinkSender::order_remove(std::size_t index) {
    Slot& slot = slots_[index];
    if (slot.order_previous == kNone) order_head_ = slot.order_next;
    else slots_[slot.order_previous].order_next = slot.order_next;
    if (slot.order_next == kNone) order_tail_ = slot.order_previous;
    else slots_[slot.order_next].order_previous = slot.order_previous;
    slot.order_previous = kNone;
    slot.order_next = kNone;
}

void LinkSender::uncharge(std::size_t index) {
    Slot& slot = slots_[index];
    const std::size_t lane = slot.event ? kEventLane : kDataLane;
    if (!slot.event) {
        Channel& channel = channels_[slot.channel];
        channel.bytes -= slot.charge;
        --channel.records;
        if (channel.records == 0) free_channel(slot.channel);
    }
    pools_.bytes[lane].move(bytes_[lane], bytes_[lane] - slot.charge);
    bytes_[lane] -= slot.charge;
}

void LinkSender::release_slot(std::size_t index) {
    Slot& slot = slots_[index];
    const std::size_t lane = slot.event ? kEventLane : kDataLane;
    if (slot.state == SlotState::Pending) remove_fifo(index);
    if (slot.latest) unlink_latest(index);
    id_index_.erase(id_hash(slot.id), index);
    if (slot.state != SlotState::Failed) {
        order_remove(index);
        uncharge(index);
    }
    pools_.records[lane].move(records_[lane], records_[lane] - 1);
    --records_[lane];
    slot.record = Record{};
    slot.id = 0;
    slot.size = 0;
    slot.sent = 0;
    slot.delivered = 0;
    slot.charge = 0;
    slot.channel = kNone;
    slot.state = SlotState::Free;
    slot.failure = LinkError::None;
    slot.voiding = false;
    slot.unreported = false;
    slot.free_next = free_head_[lane];
    free_head_[lane] = index;
}

void LinkSender::fail(std::size_t index) {
    Slot& slot = slots_[index];
    ++stats_.source_errors;
    if (slot.latest) unlink_latest(index);
    slot.record.source.reset();
    slot.failure = LinkError::SourceFailed;
    slot.voiding = true;
    slot.unreported = true;
    if (slot.state == SlotState::Sent) {
        slot.state = SlotState::Pending;
        append_fifo(index);
    }
    slot.free_next = kNone;
    if (failed_tail_ == kNone) failed_head_ = index;
    else slots_[failed_tail_].free_next = index;
    failed_tail_ = index;
}

bool LinkSender::pop_failure(RecordFailure& failure) {
    if (failed_head_ == kNone) return false;
    const std::size_t index = failed_head_;
    Slot& slot = slots_[index];
    failure.id = slot.id;
    failure.traffic = slot.record.traffic;
    failure.channel = slot.record.channel;
    failure.error = slot.failure;
    failed_head_ = slot.free_next;
    if (failed_head_ == kNone) failed_tail_ = kNone;
    slot.free_next = kNone;
    slot.unreported = false;
    if (slot.state == SlotState::Failed) release_slot(index);
    return true;
}

void LinkSender::grant(std::size_t index) {
    const std::uint64_t quantum = std::uint64_t(channels_[index].weight) * limits_.max_send_unit_bytes;
    channels_[index].deficit = std::min<std::uint64_t>(channels_[index].deficit + quantum, quantum + limits_.max_send_unit_bytes);
}

std::uint64_t LinkSender::id_hash(RecordId id) const { return hasher_(0xFF, id, 0); }

std::size_t LinkSender::find(RecordId id) {
    return id_index_.find(
        id_hash(id), [&](std::size_t index) { return slots_[index].id == id && slots_[index].state != SlotState::Free; }, stats_.id_index_probes);
}

void LinkSender::activate(std::size_t index) {
    Channel& channel = channels_[index];
    ++active_count_;
    if (active_head_ == kNone) {
        active_head_ = index;
        serving_ = index;
        channel.ring_previous = index;
        channel.ring_next = index;
        grant(index);
        return;
    }
    const std::size_t head = active_head_;
    const std::size_t tail = channels_[head].ring_previous;
    channel.ring_previous = tail;
    channel.ring_next = head;
    channels_[tail].ring_next = index;
    channels_[head].ring_previous = index;
}

void LinkSender::deactivate(std::size_t index) {
    Channel& channel = channels_[index];
    channel.deficit = 0;
    --active_count_;
    if (channel.ring_next == index) {
        active_head_ = kNone;
        serving_ = kNone;
    } else {
        const std::size_t previous = channel.ring_previous;
        const std::size_t next = channel.ring_next;
        channels_[previous].ring_next = next;
        channels_[next].ring_previous = previous;
        if (active_head_ == index) active_head_ = next;
        if (serving_ == index) {
            serving_ = next;
            grant(next);
        }
    }
    channel.ring_previous = kNone;
    channel.ring_next = kNone;
}

void LinkSender::advance() {
    serving_ = channels_[serving_].ring_next;
    grant(serving_);
}

std::size_t LinkSender::chunk_of(std::size_t index) const {
    const Slot& slot = slots_[index];
    if (slot.voiding) return 0;
    return static_cast<std::size_t>(std::min<std::uint64_t>(slot.size - slot.sent, limits_.max_send_unit_bytes));
}

// A record that has not started waits for room even when it is empty or only a reset, so it never rides the stream of the record before it.
bool LinkSender::head_fits(std::span<const std::uint32_t> channel_room, std::size_t channel) const {
    if (channel_room.empty()) return true;
    const std::size_t head = channels_[channel].head;
    const std::uint32_t room = channel_room[channel];
    return room >= chunk_of(head) && (room > 0 || slots_[head].sent > 0);
}

bool LinkSender::data_ready(std::span<const std::uint32_t> channel_room) const {
    std::size_t channel = serving_;
    for (std::size_t seen = 0; seen < active_count_ && channel != kNone; ++seen, channel = channels_[channel].ring_next)
        if (head_fits(channel_room, channel)) return true;
    return false;
}

std::size_t LinkSender::data_candidate(std::span<const std::uint32_t> channel_room) {
    std::size_t blocked_run = 0;
    while (true) {
        const Channel& channel = channels_[serving_];
        const std::size_t chunk = chunk_of(channel.head);
        if (!head_fits(channel_room, serving_)) {
            if (++blocked_run >= active_count_) return kNone;
            advance();
            continue;
        }
        blocked_run = 0;
        const std::uint64_t cost = std::max(chunk, limits_.min_unit_cost);
        if (channel.deficit >= cost) return channel.head;
        advance();
    }
}

void LinkSender::append_fifo(std::size_t index) {
    Slot& slot = slots_[index];
    if (slot.event) {
        link_append(slots_, event_head_, event_tail_, index);
        return;
    }
    Channel& channel = channels_[slot.channel];
    const bool was_empty = channel.head == kNone;
    link_append(slots_, channel.head, channel.tail, index);
    if (was_empty) activate(slot.channel);
}

void LinkSender::remove_fifo(std::size_t index) {
    Slot& slot = slots_[index];
    if (slot.event) {
        link_remove(slots_, event_head_, event_tail_, index);
        return;
    }
    const std::size_t channel_index = slot.channel;
    Channel& channel = channels_[channel_index];
    link_remove(slots_, channel.head, channel.tail, index);
    if (channel.head == kNone) deactivate(channel_index);
}

Admission LinkSender::admit(const Record& record) {
    const bool known_traffic =
        record.traffic == TrafficKind::State || record.traffic == TrafficKind::Event || record.traffic == TrafficKind::Stream;
    const bool known_delivery = record.delivery == DeliveryRule::Ordered || record.delivery == DeliveryRule::LatestOnly;
    if (!known_traffic) return refuse(SendCode::InvalidRecord, RefusalReason::InvalidTraffic);
    if (!known_delivery) return refuse(SendCode::InvalidRecord, RefusalReason::InvalidDelivery);
    if (!record.source) return refuse(SendCode::InvalidRecord, RefusalReason::NoSource);
    if (record.weight == 0) return refuse(SendCode::InvalidRecord, RefusalReason::ZeroWeight);
    const bool event = record.traffic == TrafficKind::Event;
    const bool latest = record.delivery == DeliveryRule::LatestOnly;
    if (event && latest) return refuse(SendCode::InvalidRecord, RefusalReason::EventLatest);

    const std::size_t lane = event ? kEventLane : kDataLane;
    const std::uint64_t size = record.source->size();
    const std::uint64_t window = std::min<std::uint64_t>(size, limits_.max_send_unit_bytes);
    const std::uint64_t wanted = std::max(window, record.source->retained_bytes(limits_.max_send_unit_bytes));
    std::size_t largest = std::min(lane_bytes_[lane], pools_.bytes[lane].largest());
    if (!event) largest = std::min(largest, limits_.data.bytes_per_channel);
    if (wanted > largest) return refuse(SendCode::InvalidRecord, RefusalReason::TooLarge);
    const std::size_t charge = static_cast<std::size_t>(wanted);

    const std::size_t old = latest ? find_latest(record) : kNone;
    const std::size_t old_charge = old == kNone ? 0 : slots_[old].charge;
    const std::size_t old_count = old == kNone ? 0 : 1;
    const std::size_t records_after = records_[lane] - old_count + 1;
    if (records_after > lane_records_[lane]) return refuse(SendCode::Backpressured, RefusalReason::RecordSlots);
    if (!pools_.records[lane].allows(records_[lane], records_after)) return refuse(SendCode::Backpressured, RefusalReason::RecordSlotsTotal);
    const std::size_t bytes_after = bytes_[lane] - old_charge + charge;
    if (bytes_after > lane_bytes_[lane]) return refuse(SendCode::Backpressured, RefusalReason::BytesLink);
    if (!pools_.bytes[lane].allows(bytes_[lane], bytes_after)) return refuse(SendCode::Backpressured, RefusalReason::BytesTotal);
    if (!event) {
        const DataLimits& data = limits_.data;
        const std::size_t channel = find_channel(record.traffic, record.channel);
        if (channel != kNone) {
            const Channel& owner = channels_[channel];
            const std::size_t others = owner.records - old_count;
            if (others > 0 && owner.weight != record.weight) return refuse(SendCode::Backpressured, RefusalReason::ChannelWeight);
            if (others + 1 > data.records_per_channel) return refuse(SendCode::Backpressured, RefusalReason::ChannelSlots);
            if (owner.bytes - old_charge + charge > data.bytes_per_channel) return refuse(SendCode::Backpressured, RefusalReason::BytesChannel);
        } else if (channel_free_ == kNone || kind_channels_[kind_index(record.traffic)] >= data.channels_per_kind) {
            return refuse(SendCode::Backpressured, RefusalReason::ChannelTable);
        }
    }

    Admission admitted;
    if (old != kNone) {
        admitted.replaced_id = slots_[old].id;
        release_slot(old);
        admitted.replaced = true;
        ++stats_.latest_replacements;
    }
    const std::size_t index = take_slot(lane);
    Slot& slot = slots_[index];
    slot.record = record;
    slot.id = next_id_++;
    id_index_.insert(id_hash(slot.id), index, stats_.id_index_probes);
    slot.size = size;
    slot.sent = 0;
    slot.delivered = 0;
    slot.charge = charge;
    slot.state = SlotState::Pending;
    if (!event) {
        std::size_t owner = find_channel(record.traffic, record.channel);
        if (owner == kNone) owner = create_channel(record.traffic, record.channel);
        slot.channel = owner;
        Channel& channel = channels_[owner];
        channel.weight = record.weight;
        ++channel.records;
        channel.bytes += charge;
    }
    pools_.records[lane].move(records_[lane], records_[lane] + 1);
    ++records_[lane];
    pools_.bytes[lane].move(bytes_[lane], bytes_[lane] + charge);
    bytes_[lane] += charge;
    if (latest) link_latest(index);
    order_append(index);
    append_fifo(index);
    stats_.peak_record_bytes = std::max<std::uint64_t>(stats_.peak_record_bytes, record_bytes());
    admitted.id = slot.id;
    return admitted;
}

bool LinkSender::read_payload(const Slot& slot, std::size_t chunk, BufferHandle& payload) const {
    if (!chunk) return true;
    try {
        payload = reader_ != nullptr ? reader_->read(slot.record.source, slot.sent, chunk) : slot.record.source->read_chunk(slot.sent, chunk);
    } catch (...) {
        return false;
    }
    return payload && payload->valid() && payload->size() == chunk;
}

PickKind LinkSender::pick(const LaneRooms& rooms, std::span<const std::uint32_t> channel_room, SendUnit& unit) {
    const bool data_waiting = active_head_ != kNone;
    const bool event_waiting = event_head_ != kNone;
    if (!data_waiting && !event_waiting) return PickKind::Idle;

    std::size_t data_slot = kNone;
    if (data_waiting) {
        data_slot = data_candidate(channel_room);
        if (data_slot != kNone && (!rooms[kDataLane].open || chunk_of(data_slot) > rooms[kDataLane].bytes)) data_slot = kNone;
    }
    std::size_t event_slot = kNone;
    if (event_waiting && rooms[kEventLane].open && chunk_of(event_head_) <= rooms[kEventLane].bytes) event_slot = event_head_;
    const bool event_turn = event_slot != kNone && (events_since_data_ < limits_.max_events_per_round || data_slot == kNone);
    const std::size_t index = event_turn ? event_slot : data_slot;
    if (index == kNone) return PickKind::Blocked;

    Slot& slot = slots_[index];
    std::size_t chunk = chunk_of(index);
    BufferHandle payload;
    bool source_failed = false;
    const RecordId picked = slot.id;
    const std::uint64_t picked_at = slot.sent;
    const bool read = read_payload(slot, chunk, payload);
    if (slot.id != picked || slot.sent != picked_at || slot.state != SlotState::Pending) return PickKind::Blocked; // Changed while a reader let go of the transport's lock.
    if (!read) {
        fail(index);
        source_failed = true;
        chunk = 0;
        payload.reset();
    }
    const bool resetting = slot.voiding;
    const bool last = resetting || slot.sent + chunk == slot.size;
    unit.fragment = RecordFragment{slot.id,
                                   slot.record.traffic,
                                   slot.record.delivery,
                                   slot.record.channel,
                                   slot.record.key,
                                   resetting ? 0 : slot.sent,
                                   slot.size,
                                   std::move(payload),
                                   !resetting && slot.sent == 0,
                                   last};
    unit.fragment.reset = resetting;
    if (!slot.event) unit.fragment.channel_slot = static_cast<std::uint32_t>(slot.channel);
    unit.slot = index;
    unit.lane = slot.event ? kEventLane : kDataLane;
    if (slot.event) {
        if (data_waiting) ++events_since_data_;
        ++stats_.event_units;
    } else {
        events_since_data_ = 0;
        channels_[slot.channel].deficit -= std::max(chunk, limits_.min_unit_cost);
        ++stats_.data_units;
    }
    slot.sent += chunk;
    if (last) {
        remove_fifo(index);
        slot.state = SlotState::Sent;
    }
    return source_failed ? PickKind::SourceFailed : PickKind::Unit;
}

bool LinkSender::delivered(std::size_t index, RecordId id, std::uint64_t offset, std::uint64_t bytes, bool last) {
    Slot& slot = slots_[index];
    if ((slot.state != SlotState::Pending && slot.state != SlotState::Sent) || slot.id != id) return false;
    if (slot.voiding) return true;
    if (offset == slot.delivered) slot.delivered += bytes;
    if (last) release_slot(index);
    return true;
}

bool LinkSender::marker_delivered(std::size_t index, RecordId id) {
    Slot& slot = slots_[index];
    if ((slot.state != SlotState::Pending && slot.state != SlotState::Sent) || slot.id != id || !slot.voiding) return false;
    slot.voiding = false;
    if (!slot.unreported) {
        release_slot(index);
        return true;
    }
    order_remove(index);
    uncharge(index);
    slot.channel = kNone;
    slot.state = SlotState::Failed;
    return true;
}

bool LinkSender::progress(RecordId id, std::uint64_t bytes, bool last, bool marker) {
    const std::size_t index = find(id);
    if (index == kNone) return false;
    if (marker) return marker_delivered(index, id);
    const Slot& slot = slots_[index];
    return delivered(index, id, slot.delivered, std::min(bytes, slot.size - slot.delivered), last);
}

bool LinkSender::requeue(RecordId id) {
    const std::size_t index = find(id);
    if (index == kNone) return false;
    Slot& slot = slots_[index];
    if (slot.state != SlotState::Sent || slot.voiding) return false;
    slot.sent = slot.delivered;
    slot.state = SlotState::Pending;
    append_fifo(index);
    return true;
}

void LinkSender::resume(ResumeQuery& query) {
    std::size_t index = order_head_;
    while (index != kNone) {
        const std::size_t next = slots_[index].order_next;
        Slot& slot = slots_[index];
        const std::uint64_t handed = query.handed_up(slot.id, slot.event, slot.event ? 0 : static_cast<std::uint32_t>(slot.channel));
        if (handed == ResumeQuery::kFinished) {
            if (slot.voiding) marker_delivered(index, slot.id);
            else delivered(index, slot.id, slot.delivered, slot.size - slot.delivered, true);
        } else {
            slot.delivered = std::min(handed, slot.size);
        }
        index = next;
    }
    link_lost(true);
}

void LinkSender::link_lost(bool keep_progress) {
    event_head_ = kNone;
    event_tail_ = kNone;
    active_head_ = kNone;
    active_count_ = 0;
    serving_ = kNone;
    events_since_data_ = 0;
    for (Channel& channel : channels_) {
        channel.head = kNone;
        channel.tail = kNone;
        channel.ring_previous = kNone;
        channel.ring_next = kNone;
        channel.deficit = 0;
    }
    for (std::size_t index = order_head_; index != kNone; index = slots_[index].order_next) {
        Slot& slot = slots_[index];
        slot.sent = keep_progress ? slot.delivered : 0;
        slot.delivered = slot.sent;
        slot.state = SlotState::Pending;
        append_fifo(index);
    }
}

std::size_t LinkSender::cancel_all() {
    const std::size_t count = records();
    RecordFailure ignored;
    while (pop_failure(ignored)) {
    }
    while (order_head_ != kNone) release_slot(order_head_);
    events_since_data_ = 0;
    return count;
}

} // namespace dv::net
