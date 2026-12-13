#include "davinci/net/loopback.hpp"

#include "davinci/base.hpp"

#include <algorithm>
#include <limits>
#include <utility>

namespace dv::net {

namespace {

constexpr std::size_t kNoIndex = static_cast<std::size_t>(-1);

std::size_t bucket_count(std::size_t entries) {
    DV_CHECK(entries <= (std::numeric_limits<std::size_t>::max() - 1) / 2, "network index size overflow");
    return 2 * entries + 1;
}

std::size_t window_bytes(std::uint64_t size, std::size_t unit) {
    return static_cast<std::size_t>(std::min<std::uint64_t>(size, unit));
}

template <typename Node>
void link_append(std::vector<Node>& nodes, std::size_t& head, std::size_t& tail, std::size_t index) {
    Node& node = nodes[index];
    node.previous = tail;
    node.next = kNoIndex;
    if (tail == kNoIndex) head = index;
    else nodes[tail].next = index;
    tail = index;
}

template <typename Node>
void link_remove(std::vector<Node>& nodes, std::size_t& head, std::size_t& tail, std::size_t index) {
    Node& node = nodes[index];
    if (node.previous == kNoIndex) head = node.next;
    else nodes[node.previous].next = node.next;
    if (node.next == kNoIndex) tail = node.previous;
    else nodes[node.next].previous = node.previous;
    node.previous = kNoIndex;
    node.next = kNoIndex;
}

} // namespace

Loopback::LinkState::LinkState(const std::array<LaneBudget, 2>& budget)
    : slots(budget[kDataLane].records + budget[kEventLane].records), channels(budget[kDataLane].channels),
      channel_buckets(bucket_count(budget[kDataLane].channels), kNoIndex), channel_bucket_counts(channel_buckets.size(), 0),
      latest_buckets(bucket_count(budget[kDataLane].records), kNoIndex), latest_bucket_counts(latest_buckets.size(), 0) {
    const std::size_t data_records = budget[kDataLane].records;
    for (std::size_t i = 0; i < slots.size(); ++i) {
        slots[i].event = i >= data_records;
        slots[i].free_next = i + 1 < slots.size() && i + 1 != data_records ? i + 1 : kNoIndex;
    }
    free_head[kDataLane] = data_records ? 0 : kNoIndex;
    free_head[kEventLane] = budget[kEventLane].records ? data_records : kNoIndex;
    for (std::size_t i = 0; i < channels.size(); ++i) channels[i].bucket_next = i + 1 < channels.size() ? i + 1 : kNoIndex;
    channel_free_head = channels.empty() ? kNoIndex : 0;
    rings[kDataLane].items.resize(budget[kDataLane].chunks);
    rings[kEventLane].items.resize(budget[kEventLane].chunks);
    reconnect_order.reserve(slots.size());
}

Loopback::Loopback(QueueLimits limits, std::span<const std::byte> peer_key)
    : limits_(limits), peer_key_(peer_key.begin(), peer_key.end()) {
    DV_CHECK(limits_.max_send_unit_bytes > 0, "network send unit must be nonzero");
    DV_CHECK(limits_.max_events_per_round > 0, "network event round must allow one event");
    budget_[kDataLane].records = limits_.data.max_records_per_link;
    budget_[kDataLane].record_bytes_per_link = limits_.data.max_record_bytes_per_link;
    budget_[kDataLane].record_bytes_total = limits_.data.max_record_bytes_total;
    budget_[kDataLane].chunks = limits_.data.max_chunks_per_link;
    budget_[kDataLane].chunk_bytes_per_link = limits_.data.max_chunk_bytes_per_link;
    budget_[kDataLane].chunk_bytes_total = limits_.data.max_chunk_bytes_total;
    budget_[kDataLane].record_bytes_per_channel = limits_.data.max_record_bytes_per_channel;
    budget_[kDataLane].channels = limits_.data.max_channels_per_link;
    budget_[kEventLane].records = limits_.events.max_records_per_link;
    budget_[kEventLane].record_bytes_per_link = limits_.events.max_record_bytes_per_link;
    budget_[kEventLane].record_bytes_total = limits_.events.max_record_bytes_total;
    budget_[kEventLane].chunks = limits_.events.max_chunks_per_link;
    budget_[kEventLane].chunk_bytes_per_link = limits_.events.max_chunk_bytes_per_link;
    budget_[kEventLane].chunk_bytes_total = limits_.events.max_chunk_bytes_total;
    statuses_.reserve(limits_.max_status_events);
}

std::size_t Loopback::hash_key(TrafficKind traffic, ChannelId channel, RecordKey key) {
    std::uint64_t value = key ^ (channel + 0x9E3779B97F4A7C15ull + (key << 6) + (key >> 2));
    value ^= std::uint64_t(traffic) * 0xD6E8FEB86659FD93ull;
    value ^= value >> 30;
    value *= 0xBF58476D1CE4E5B9ull;
    value ^= value >> 27;
    value *= 0x94D049BB133111EBull;
    value ^= value >> 31;
    return static_cast<std::size_t>(value);
}

bool Loopback::has_status_room(std::size_t count) const {
    return statuses_.size() <= limits_.max_status_events && count <= limits_.max_status_events - statuses_.size();
}

IntentResult Loopback::report_error(LinkId link, LinkError error) {
    if (!has_status_room(1)) return IntentResult::Backpressured;
    statuses_.push_back({LinkStatusKind::Error, link, {}, error});
    return IntentResult::Rejected;
}

IntentResult Loopback::apply(const LinkIntent& intent) {
    switch (intent.kind) {
    case LinkIntentKind::Open: {
        if (!intent.link || intent.endpoint.empty()) return report_error(intent.link, LinkError::InvalidIntent);
        if (peer_key_.empty()) return report_error(intent.link, LinkError::KeyProofFailed);
        auto found = links_.find(intent.link);
        if (found != links_.end()) {
            const auto& endpoint = found->second.endpoint;
            if (endpoint.size() != intent.endpoint.size() || !std::equal(endpoint.begin(), endpoint.end(), intent.endpoint.begin()))
                return report_error(intent.link, LinkError::EndpointChanged);
            if (found->second.up) return IntentResult::Accepted;
            if (!has_status_room(2)) return IntentResult::Backpressured;
            found->second.up = true;
            statuses_.push_back({LinkStatusKind::Candidate, intent.link, peer_key_, LinkError::None});
            statuses_.push_back({LinkStatusKind::Up, intent.link, {}, LinkError::None});
            return IntentResult::Accepted;
        }
        if (links_.size() >= limits_.max_links || !has_status_room(2)) return IntentResult::Backpressured;
        LinkState state(budget_);
        state.endpoint.assign(intent.endpoint.begin(), intent.endpoint.end());
        state.up = true;
        links_.emplace(intent.link, std::move(state));
        statuses_.push_back({LinkStatusKind::Candidate, intent.link, peer_key_, LinkError::None});
        statuses_.push_back({LinkStatusKind::Up, intent.link, {}, LinkError::None});
        return IntentResult::Accepted;
    }
    case LinkIntentKind::Close: {
        auto found = links_.find(intent.link);
        if (found == links_.end()) return report_error(intent.link, LinkError::UnknownLink);
        const LinkState& state = found->second;
        if (state.records[kDataLane] || state.records[kEventLane] || state.rings[kDataLane].count || state.rings[kEventLane].count)
            return IntentResult::Backpressured;
        if (!state.up) {
            links_.erase(found);
            return IntentResult::Accepted;
        }
        if (!has_status_room(1)) return IntentResult::Backpressured;
        statuses_.push_back({LinkStatusKind::Down, intent.link, {}, LinkError::None});
        links_.erase(found);
        return IntentResult::Accepted;
    }
    }
    return report_error(intent.link, LinkError::InvalidIntent);
}

std::size_t Loopback::poll_status(std::span<LinkStatus> into) {
    const std::size_t count = std::min(into.size(), statuses_.size());
    for (std::size_t i = 0; i < count; ++i) into[i] = std::move(statuses_[i]);
    statuses_.erase(statuses_.begin(), statuses_.begin() + std::ptrdiff_t(count));
    return count;
}

std::size_t Loopback::latest_bucket(const LinkState& state, const Record& record) const {
    return hash_key(record.traffic, record.channel, record.key) % state.latest_buckets.size();
}

std::size_t Loopback::find_latest(LinkState& state, const Record& record) {
    std::size_t slot = state.latest_buckets[latest_bucket(state, record)];
    while (slot != kNone) {
        ++state.stats.latest_index_probes;
        const Record& other = state.slots[slot].record;
        if (other.traffic == record.traffic && other.channel == record.channel && other.key == record.key) return slot;
        slot = state.slots[slot].latest_next;
    }
    return kNone;
}

void Loopback::link_latest(LinkState& state, std::size_t index) {
    Slot& slot = state.slots[index];
    const std::size_t bucket = latest_bucket(state, slot.record);
    slot.latest_previous = kNone;
    slot.latest_next = state.latest_buckets[bucket];
    if (slot.latest_next != kNone) state.slots[slot.latest_next].latest_previous = index;
    state.latest_buckets[bucket] = index;
    ++state.latest_bucket_counts[bucket];
}

void Loopback::unlink_latest(LinkState& state, std::size_t index) {
    Slot& slot = state.slots[index];
    const std::size_t bucket = latest_bucket(state, slot.record);
    if (slot.latest_previous == kNone) state.latest_buckets[bucket] = slot.latest_next;
    else state.slots[slot.latest_previous].latest_next = slot.latest_next;
    if (slot.latest_next != kNone) state.slots[slot.latest_next].latest_previous = slot.latest_previous;
    --state.latest_bucket_counts[bucket];
    slot.latest_previous = kNone;
    slot.latest_next = kNone;
    slot.latest = false;
}

std::size_t Loopback::channel_bucket(const LinkState& state, TrafficKind traffic, ChannelId channel) const {
    return hash_key(traffic, channel, 0) % state.channel_buckets.size();
}

std::size_t Loopback::find_channel(const LinkState& state, TrafficKind traffic, ChannelId channel) const {
    std::size_t index = state.channel_buckets[channel_bucket(state, traffic, channel)];
    while (index != kNone && !(state.channels[index].traffic == traffic && state.channels[index].id == channel))
        index = state.channels[index].bucket_next;
    return index;
}

std::size_t Loopback::create_channel(LinkState& state, TrafficKind traffic, ChannelId channel) {
    const std::size_t index = state.channel_free_head;
    DV_CHECK(index != kNone, "network channel accounting failed");
    Channel& created = state.channels[index];
    state.channel_free_head = created.bucket_next;
    created = Channel{};
    created.traffic = traffic;
    created.id = channel;
    const std::size_t bucket = channel_bucket(state, traffic, channel);
    created.bucket_next = state.channel_buckets[bucket];
    if (created.bucket_next != kNone) state.channels[created.bucket_next].bucket_previous = index;
    state.channel_buckets[bucket] = index;
    ++state.channel_bucket_counts[bucket];
    return index;
}

void Loopback::free_channel(LinkState& state, std::size_t index) {
    Channel& channel = state.channels[index];
    const std::size_t bucket = channel_bucket(state, channel.traffic, channel.id);
    if (channel.bucket_previous == kNone) state.channel_buckets[bucket] = channel.bucket_next;
    else state.channels[channel.bucket_previous].bucket_next = channel.bucket_next;
    if (channel.bucket_next != kNone) state.channels[channel.bucket_next].bucket_previous = channel.bucket_previous;
    --state.channel_bucket_counts[bucket];
    channel.bucket_previous = kNone;
    channel.deficit = 0;
    channel.bucket_next = state.channel_free_head;
    state.channel_free_head = index;
}

std::size_t Loopback::take_slot(LinkState& state, std::size_t lane) {
    const std::size_t index = state.free_head[lane];
    DV_CHECK(index != kNone, "network slot accounting failed");
    state.free_head[lane] = state.slots[index].free_next;
    state.slots[index].free_next = kNone;
    return index;
}

void Loopback::release_slot(LinkState& state, std::size_t index) {
    Slot& slot = state.slots[index];
    const std::size_t lane = slot.event ? kEventLane : kDataLane;
    if (slot.state == SlotState::Pending) remove_fifo(state, index);
    if (slot.latest) unlink_latest(state, index);
    if (!slot.event) {
        Channel& channel = state.channels[slot.channel];
        channel.bytes -= slot.window;
        --channel.records;
        if (channel.records == 0) free_channel(state, slot.channel);
    }
    --state.records[lane];
    state.record_bytes[lane] -= slot.window;
    total_record_bytes_[lane] -= slot.window;
    slot.record = {};
    slot.id = 0;
    slot.attempt = 0;
    slot.size = 0;
    slot.sent = 0;
    slot.window = 0;
    slot.channel = kNone;
    slot.state = SlotState::Free;
    slot.free_next = state.free_head[lane];
    state.free_head[lane] = index;
}

void Loopback::grant(LinkState& state, std::size_t index) {
    state.channels[index].deficit += std::uint64_t(state.channels[index].weight) * limits_.max_send_unit_bytes;
}

void Loopback::activate(LinkState& state, std::size_t index) {
    Channel& channel = state.channels[index];
    if (state.active_head == kNone) {
        state.active_head = index;
        state.serving = index;
        channel.ring_previous = index;
        channel.ring_next = index;
        grant(state, index);
        return;
    }
    const std::size_t head = state.active_head;
    const std::size_t tail = state.channels[head].ring_previous;
    channel.ring_previous = tail;
    channel.ring_next = head;
    state.channels[tail].ring_next = index;
    state.channels[head].ring_previous = index;
}

void Loopback::deactivate(LinkState& state, std::size_t index) {
    Channel& channel = state.channels[index];
    channel.deficit = 0;
    if (channel.ring_next == index) {
        state.active_head = kNone;
        state.serving = kNone;
    } else {
        const std::size_t previous = channel.ring_previous;
        const std::size_t next = channel.ring_next;
        state.channels[previous].ring_next = next;
        state.channels[next].ring_previous = previous;
        if (state.active_head == index) state.active_head = next;
        if (state.serving == index) {
            state.serving = next;
            grant(state, next);
        }
    }
    channel.ring_previous = kNone;
    channel.ring_next = kNone;
}

void Loopback::advance(LinkState& state) {
    state.serving = state.channels[state.serving].ring_next;
    grant(state, state.serving);
}

std::size_t Loopback::data_candidate(LinkState& state) {
    while (true) {
        const Channel& channel = state.channels[state.serving];
        const Slot& head = state.slots[channel.head];
        const std::uint64_t cost = std::min<std::uint64_t>(head.size - head.sent, limits_.max_send_unit_bytes);
        if (channel.deficit >= cost) return state.serving;
        advance(state);
    }
}

void Loopback::append_fifo(LinkState& state, std::size_t index) {
    Slot& slot = state.slots[index];
    if (slot.event) {
        link_append(state.slots, state.event_head, state.event_tail, index);
        return;
    }
    Channel& channel = state.channels[slot.channel];
    const bool was_empty = channel.head == kNone;
    link_append(state.slots, channel.head, channel.tail, index);
    if (was_empty) activate(state, slot.channel);
}

void Loopback::remove_fifo(LinkState& state, std::size_t index) {
    Slot& slot = state.slots[index];
    if (slot.event) {
        link_remove(state.slots, state.event_head, state.event_tail, index);
        return;
    }
    const std::size_t channel_index = slot.channel;
    Channel& channel = state.channels[channel_index];
    link_remove(state.slots, channel.head, channel.tail, index);
    if (channel.head == kNone) deactivate(state, channel_index);
}

SendCode Loopback::admit(LinkState& state, const Record& record, std::size_t& replaced) {
    replaced = 0;
    const bool known_traffic = record.traffic == TrafficKind::State || record.traffic == TrafficKind::Event || record.traffic == TrafficKind::Stream;
    const bool known_delivery = record.delivery == DeliveryRule::Ordered || record.delivery == DeliveryRule::LatestOnly;
    const bool event = record.traffic == TrafficKind::Event;
    const bool latest = record.delivery == DeliveryRule::LatestOnly;
    if (!known_traffic || !known_delivery || !record.source || record.weight == 0 || (event && latest)) return SendCode::InvalidRecord;

    const std::size_t lane = event ? kEventLane : kDataLane;
    const LaneBudget& budget = budget_[lane];
    const std::uint64_t size = record.source->size();
    const std::size_t window = window_bytes(size, limits_.max_send_unit_bytes);
    const std::size_t old = latest ? find_latest(state, record) : kNone;
    const std::size_t old_window = old == kNone ? 0 : state.slots[old].window;
    if (old == kNone) {
        if (state.records[lane] >= budget.records) return SendCode::Backpressured;
        if (latest && state.latest_bucket_counts[latest_bucket(state, record)] >= kChainLimit) return SendCode::Backpressured;
    }
    if (state.record_bytes[lane] - old_window + window > budget.record_bytes_per_link) return SendCode::Backpressured;
    if (total_record_bytes_[lane] - old_window + window > budget.record_bytes_total) return SendCode::Backpressured;
    if (!event) {
        const std::size_t channel = find_channel(state, record.traffic, record.channel);
        if (channel != kNone) {
            if (state.channels[channel].bytes - old_window + window > budget.record_bytes_per_channel) return SendCode::Backpressured;
        } else if (window > budget.record_bytes_per_channel || state.channel_free_head == kNone ||
                   state.channel_bucket_counts[channel_bucket(state, record.traffic, record.channel)] >= kChainLimit) {
            return SendCode::Backpressured;
        }
    }

    if (old != kNone) {
        release_slot(state, old);
        ++replaced;
        ++state.stats.latest_replacements;
    }
    const std::size_t index = take_slot(state, lane);
    Slot& slot = state.slots[index];
    slot.record = record;
    slot.id = state.next_record_id++;
    slot.attempt = 0;
    slot.size = size;
    slot.sent = 0;
    slot.enqueue_order = state.next_enqueue++;
    slot.window = window;
    slot.state = SlotState::Pending;
    slot.latest = latest;
    if (!event) {
        std::size_t channel = find_channel(state, record.traffic, record.channel);
        if (channel == kNone) channel = create_channel(state, record.traffic, record.channel);
        slot.channel = channel;
        Channel& owner = state.channels[channel];
        owner.weight = record.weight;
        ++owner.records;
        owner.bytes += window;
    }
    ++state.records[lane];
    state.record_bytes[lane] += window;
    total_record_bytes_[lane] += window;
    if (latest) link_latest(state, index);
    append_fifo(state, index);
    note_peaks(state);
    return SendCode::Accepted;
}

SendResult Loopback::send(LinkId link, std::span<const Record> records) {
    auto found = links_.find(link);
    if (found == links_.end()) return {SendCode::UnknownLink, 0, 0};
    LinkState& state = found->second;
    if (!state.up) return {SendCode::LinkDown, 0, 0};
    SendResult result{SendCode::Accepted, 0, 0};
    for (const Record& record : records) {
        std::size_t replaced = 0;
        const SendCode code = admit(state, record, replaced);
        if (code != SendCode::Accepted) {
            result.code = code;
            return result;
        }
        ++result.accepted_records;
        result.replaced_records += replaced;
    }
    return result;
}

void Loopback::charge_unit(LinkState& state, std::size_t index, std::size_t bytes) {
    const Slot& slot = state.slots[index];
    if (slot.event) {
        ++state.events_since_data;
        ++state.stats.event_units;
        return;
    }
    state.events_since_data = 0;
    state.channels[slot.channel].deficit -= bytes;
    ++state.stats.data_units;
}

PumpResult Loopback::fail_source(LinkState& state, std::size_t index) {
    ++state.stats.source_errors;
    release_slot(state, index);
    PumpResult result;
    result.source_error = true;
    return result;
}

PumpResult Loopback::pump(LinkId link) {
    auto found = links_.find(link);
    if (found == links_.end() || !found->second.up) return {};
    LinkState& state = found->second;
    const bool events_first = state.event_head != kNone &&
                              (state.events_since_data < limits_.max_events_per_round || state.active_head == kNone);
    if (!events_first && state.active_head == kNone) return {};
    const std::size_t index = events_first ? state.event_head : data_candidate(state);
    Slot& slot = state.slots[index];
    const std::size_t lane = slot.event ? kEventLane : kDataLane;
    const LaneBudget& budget = budget_[lane];
    Ring& ring = state.rings[lane];
    const std::size_t chunk = window_bytes(slot.size - slot.sent, limits_.max_send_unit_bytes);
    if (ring.count == ring.items.size() || ring.bytes + chunk > budget.chunk_bytes_per_link ||
        total_chunk_bytes_[lane] + chunk > budget.chunk_bytes_total)
        return {};

    BufferHandle payload;
    if (chunk) {
        try {
            payload = slot.record.source->read_chunk(slot.sent, chunk);
        } catch (...) {
            return fail_source(state, index);
        }
        if (!payload || !payload->valid() || payload->size() != chunk) return fail_source(state, index);
    }

    const bool first = slot.sent == 0;
    const bool last = slot.sent + chunk == slot.size;
    if (state.drop_next) {
        state.drop_next = false;
        ++state.stats.fragments_dropped;
        state.stats.payload_bytes_dropped += chunk;
        charge_unit(state, index, chunk);
        slot.sent += chunk;
        if (last) release_slot(state, index);
        PumpResult dropped;
        dropped.dropped_fragments = 1;
        dropped.bytes = chunk;
        return dropped;
    }

    Queued& queued = ring.items[(ring.head + ring.count) % ring.items.size()];
    queued.fragment = RecordFragment{slot.id, slot.attempt, slot.record.traffic, slot.record.delivery, slot.record.channel,
                                     slot.record.key, slot.sent, slot.size, std::move(payload), first, last};
    queued.slot = index;
    ++ring.count;
    ring.bytes += chunk;
    total_chunk_bytes_[lane] += chunk;
    ++state.stats.fragments_sent;
    state.stats.payload_bytes_sent += chunk;
    charge_unit(state, index, chunk);
    slot.sent += chunk;
    PumpResult result;
    result.fragments = 1;
    result.bytes = chunk;
    if (last) {
        remove_fifo(state, index);
        slot.state = SlotState::Sent;
        result.records_completed = 1;
    }
    note_peaks(state);
    return result;
}

void Loopback::drain_ring(LinkState& state, std::size_t lane, std::span<RecordFragment> into, ReceiveResult& result) {
    Ring& ring = state.rings[lane];
    while (ring.count && result.fragments < into.size()) {
        Queued& queued = ring.items[ring.head];
        const std::size_t bytes = queued.fragment.payload ? queued.fragment.payload->size() : 0;
        const std::size_t index = queued.slot;
        const bool current = index != kNone && state.slots[index].state != SlotState::Free &&
                             state.slots[index].id == queued.fragment.id && state.slots[index].attempt == queued.fragment.attempt;
        ring.bytes -= bytes;
        total_chunk_bytes_[lane] -= bytes;
        if (current) {
            const bool last = queued.fragment.last;
            into[result.fragments++] = std::move(queued.fragment);
            result.bytes += bytes;
            if (last) {
                release_slot(state, index);
                ++state.stats.records_completed;
            }
        } else {
            ++result.discarded_fragments;
        }
        queued = {};
        ring.head = (ring.head + 1) % ring.items.size();
        --ring.count;
    }
}

ReceiveResult Loopback::receive(LinkId link, std::span<RecordFragment> fragments) {
    auto found = links_.find(link);
    if (found == links_.end()) return {ReceiveCode::UnknownLink, 0, 0};
    LinkState& state = found->second;
    if (!state.rings[kDataLane].count && !state.rings[kEventLane].count)
        return {state.up ? ReceiveCode::Empty : ReceiveCode::LinkDown, 0, 0};
    if (fragments.empty()) return {ReceiveCode::BufferTooSmall, 0, 0};
    ReceiveResult result{ReceiveCode::Data};
    drain_ring(state, kEventLane, fragments, result);
    drain_ring(state, kDataLane, fragments, result);
    if (!result.fragments && !result.discarded_fragments) result.code = ReceiveCode::Empty;
    note_peaks(state);
    return result;
}

bool Loopback::drop_next_fragment(LinkId link) {
    auto found = links_.find(link);
    if (found == links_.end() || !found->second.up) return false;
    found->second.drop_next = true;
    return true;
}

void Loopback::note_peaks(LinkState& state) {
    const std::uint64_t records = state.record_bytes[kDataLane] + state.record_bytes[kEventLane];
    const std::uint64_t chunks = state.rings[kDataLane].bytes + state.rings[kEventLane].bytes;
    state.stats.peak_record_bytes = std::max(state.stats.peak_record_bytes, records);
    state.stats.peak_chunk_bytes = std::max(state.stats.peak_chunk_bytes, chunks);
}

LoopbackStats Loopback::stats(LinkId link) const {
    auto found = links_.find(link);
    if (found == links_.end()) return {};
    LoopbackStats copy = found->second.stats;
    copy.held_record_bytes = found->second.record_bytes[kDataLane] + found->second.record_bytes[kEventLane];
    copy.held_chunk_bytes = found->second.rings[kDataLane].bytes + found->second.rings[kEventLane].bytes;
    return copy;
}

void Loopback::drop_rings(LinkState& state) {
    for (std::size_t lane = 0; lane < state.rings.size(); ++lane) {
        Ring& ring = state.rings[lane];
        for (std::size_t i = 0; i < ring.count; ++i) ring.items[(ring.head + i) % ring.items.size()] = {};
        total_chunk_bytes_[lane] -= ring.bytes;
        ring.bytes = 0;
        ring.head = 0;
        ring.count = 0;
    }
}

void Loopback::restart_records(LinkState& state) {
    state.reconnect_order.clear();
    for (std::size_t i = 0; i < state.slots.size(); ++i) {
        Slot& slot = state.slots[i];
        if (slot.state == SlotState::Free) continue;
        DV_CHECK(slot.attempt != std::numeric_limits<TransferAttempt>::max(), "network transfer attempt overflow");
        ++slot.attempt;
        slot.sent = 0;
        slot.state = SlotState::Pending;
        state.reconnect_order.push_back(i);
    }
    std::sort(state.reconnect_order.begin(), state.reconnect_order.end(),
              [&](std::size_t a, std::size_t b) { return state.slots[a].enqueue_order < state.slots[b].enqueue_order; });
    state.event_head = kNone;
    state.event_tail = kNone;
    state.active_head = kNone;
    state.serving = kNone;
    state.events_since_data = 0;
    for (Channel& channel : state.channels) {
        channel.head = kNone;
        channel.tail = kNone;
        channel.ring_previous = kNone;
        channel.ring_next = kNone;
        channel.deficit = 0;
    }
    for (std::size_t index : state.reconnect_order) append_fifo(state, index);
}

bool Loopback::set_link_up(LinkId link, bool up) {
    auto found = links_.find(link);
    if (found == links_.end()) return false;
    LinkState& state = found->second;
    if (state.up == up) return true;
    if (up) {
        if (peer_key_.empty() || !has_status_room(2)) return false;
        state.up = true;
        statuses_.push_back({LinkStatusKind::Candidate, link, peer_key_, LinkError::None});
        statuses_.push_back({LinkStatusKind::Up, link, {}, LinkError::None});
        return true;
    }
    if (!has_status_room(1)) return false;
    drop_rings(state);
    state.drop_next = false;
    restart_records(state);
    state.up = false;
    statuses_.push_back({LinkStatusKind::Down, link, {}, LinkError::None});
    return true;
}

} // namespace dv::net
