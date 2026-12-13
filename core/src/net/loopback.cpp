#include "davinci/net/loopback.hpp"

#include <algorithm>
#include <limits>
#include <utility>

namespace dv::net {

namespace {

constexpr std::size_t kNone = static_cast<std::size_t>(-1);

std::size_t index_capacity(std::size_t count) {
    return count ? count * 2 + 1 : 1;
}

bool same_key(const Record& a, const Record& b) {
    return a.traffic == b.traffic && a.channel == b.channel && a.key == b.key;
}

} // namespace

Loopback::LinkState::LinkState(const QueueLimits& limits)
    : slots(limits.max_records), fragments(limits.max_records), latest_buckets(index_capacity(limits.max_records), kNone) {
    free_count = slots.size();
    if (slots.empty()) return;
    free_head = 0;
    for (std::size_t i = 0; i < slots.size(); ++i) slots[i].free_next = i + 1 < slots.size() ? i + 1 : kNone;
}

Loopback::Loopback(QueueLimits limits, std::span<const std::byte> peer_key)
    : limits_(limits), peer_key_(peer_key.begin(), peer_key.end()), plan_(limits.max_batch_records),
      batch_table_(index_capacity(limits.max_batch_records)) {
    statuses_.reserve(limits_.max_status_events);
}

std::size_t Loopback::traffic_index(TrafficKind traffic) {
    return static_cast<std::size_t>(traffic);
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
    return count <= limits_.max_status_events - statuses_.size();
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
        LinkState state(limits_);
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
        if (found->second.free_count != found->second.slots.size()) return IntentResult::Backpressured;
        if (!found->second.up) {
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

std::size_t Loopback::find_latest(const LinkState& state, const Record& record) const {
    const std::size_t bucket = hash_key(record.traffic, record.channel, record.key) % state.latest_buckets.size();
    for (std::size_t slot = state.latest_buckets[bucket]; slot != kNone; slot = state.slots[slot].latest_next) {
        if (same_key(state.slots[slot].record, record)) return slot;
    }
    return kNone;
}

void Loopback::add_latest(LinkState& state, std::size_t index) {
    Slot& slot = state.slots[index];
    const std::size_t bucket = hash_key(slot.record.traffic, slot.record.channel, slot.record.key) % state.latest_buckets.size();
    slot.latest_previous = kNone;
    slot.latest_next = state.latest_buckets[bucket];
    if (slot.latest_next != kNone) state.slots[slot.latest_next].latest_previous = index;
    state.latest_buckets[bucket] = index;
    slot.latest_indexed = true;
}

void Loopback::remove_latest(LinkState& state, std::size_t index) {
    Slot& slot = state.slots[index];
    if (!slot.latest_indexed) return;
    const std::size_t bucket = hash_key(slot.record.traffic, slot.record.channel, slot.record.key) % state.latest_buckets.size();
    if (slot.latest_previous == kNone) state.latest_buckets[bucket] = slot.latest_next;
    else state.slots[slot.latest_previous].latest_next = slot.latest_next;
    if (slot.latest_next != kNone) state.slots[slot.latest_next].latest_previous = slot.latest_previous;
    slot.latest_previous = kNone;
    slot.latest_next = kNone;
    slot.latest_indexed = false;
}

void Loopback::append(Queue& queue, LinkState& state, std::size_t index) {
    Slot& slot = state.slots[index];
    slot.queue_previous = queue.tail;
    slot.queue_next = kNone;
    if (queue.tail == kNone) queue.head = index;
    else state.slots[queue.tail].queue_next = index;
    queue.tail = index;
}

void Loopback::remove(Queue& queue, LinkState& state, std::size_t index) {
    Slot& slot = state.slots[index];
    if (slot.queue_previous == kNone) queue.head = slot.queue_next;
    else state.slots[slot.queue_previous].queue_next = slot.queue_next;
    if (slot.queue_next == kNone) queue.tail = slot.queue_previous;
    else state.slots[slot.queue_next].queue_previous = slot.queue_previous;
    slot.queue_previous = kNone;
    slot.queue_next = kNone;
}

std::size_t Loopback::pop_free(LinkState& state) {
    const std::size_t index = state.free_head;
    if (index == kNone) return kNone;
    state.free_head = state.slots[index].free_next;
    state.slots[index].free_next = kNone;
    --state.free_count;
    return index;
}

void Loopback::free_slot(LinkState& state, std::size_t index) {
    Slot& slot = state.slots[index];
    slot.record = {};
    slot.record_id = 0;
    slot.sent_bytes = 0;
    slot.enqueue_order = 0;
    slot.queue_previous = kNone;
    slot.queue_next = kNone;
    slot.latest_previous = kNone;
    slot.latest_next = kNone;
    slot.latest_indexed = false;
    slot.state = SlotState::Free;
    slot.free_next = state.free_head;
    state.free_head = index;
    ++state.free_count;
}

void Loopback::begin_batch() {
    ++batch_epoch_;
    if (batch_epoch_) return;
    for (BatchEntry& entry : batch_table_) entry.epoch = 0;
    batch_epoch_ = 1;
}

std::size_t Loopback::batch_find(TrafficKind traffic, ChannelId channel, RecordKey key) const {
    const std::size_t start = hash_key(traffic, channel, key) % batch_table_.size();
    for (std::size_t step = 0; step < batch_table_.size(); ++step) {
        const BatchEntry& entry = batch_table_[(start + step) % batch_table_.size()];
        if (entry.epoch != batch_epoch_) return kNone;
        if (entry.traffic == traffic && entry.channel == channel && entry.key == key) return entry.plan_index;
    }
    return kNone;
}

void Loopback::batch_insert(TrafficKind traffic, ChannelId channel, RecordKey key, std::size_t plan_index) {
    const std::size_t start = hash_key(traffic, channel, key) % batch_table_.size();
    for (std::size_t step = 0; step < batch_table_.size(); ++step) {
        BatchEntry& entry = batch_table_[(start + step) % batch_table_.size()];
        if (entry.epoch != batch_epoch_ || (entry.traffic == traffic && entry.channel == channel && entry.key == key)) {
            entry.epoch = batch_epoch_;
            entry.traffic = traffic;
            entry.channel = channel;
            entry.key = key;
            entry.plan_index = plan_index;
            return;
        }
    }
}

SendResult Loopback::send(LinkId link, std::span<const Record> records) {
    auto found = links_.find(link);
    if (found == links_.end()) return {SendCode::UnknownLink, 0, 0};
    LinkState& state = found->second;
    if (!state.up) return {SendCode::LinkDown, 0, 0};
    if (records.empty()) return {SendCode::Accepted, 0, 0};
    if (records.size() > limits_.max_batch_records) return {SendCode::Backpressured, 0, 0};
    for (const Record& record : records) {
        const bool valid_traffic = record.traffic == TrafficKind::State || record.traffic == TrafficKind::Event || record.traffic == TrafficKind::Stream;
        const bool valid_delivery = record.delivery == DeliveryRule::Ordered || record.delivery == DeliveryRule::LatestOnly;
        if (!valid_traffic || !valid_delivery || (record.traffic == TrafficKind::Event && record.delivery != DeliveryRule::Ordered) ||
            !record.payload.valid())
            return {SendCode::InvalidRecord, 0, 0};
        if (record.payload.size && !limits_.max_in_flight_bytes) return {SendCode::Backpressured, 0, 0};
    }

    begin_batch();
    std::size_t batch_replaced = 0;
    for (std::size_t i = 0; i < records.size(); ++i) {
        plan_[i] = {&records[i], kNone, true};
        const Record& record = records[i];
        if (record.delivery != DeliveryRule::LatestOnly) continue;
        const std::size_t previous = batch_find(record.traffic, record.channel, record.key);
        if (previous != kNone) {
            plan_[previous].keep = false;
            ++batch_replaced;
        }
        batch_insert(record.traffic, record.channel, record.key, i);
    }

    std::size_t added_records = 0;
    std::size_t replaced_pending = 0;
    for (std::size_t i = 0; i < records.size(); ++i) {
        PlanEntry& plan = plan_[i];
        if (!plan.keep) continue;
        ++added_records;
        if (plan.source->delivery == DeliveryRule::LatestOnly) {
            plan.replace_slot = find_latest(state, *plan.source);
            if (plan.replace_slot != kNone) ++replaced_pending;
        }
    }
    if (added_records > state.free_count + replaced_pending) return {SendCode::Backpressured, 0, 0};

    for (std::size_t i = 0; i < records.size(); ++i) {
        PlanEntry& plan = plan_[i];
        if (!plan.keep || plan.replace_slot == kNone) continue;
        const std::size_t old = plan.replace_slot;
        remove_latest(state, old);
        remove(state.pending[traffic_index(state.slots[old].record.traffic)], state, old);
        free_slot(state, old);
    }
    const std::size_t replaced = batch_replaced + replaced_pending;
    for (std::size_t i = 0; i < records.size(); ++i) {
        PlanEntry& plan = plan_[i];
        if (!plan.keep) continue;
        const std::size_t index = pop_free(state);
        Slot& slot = state.slots[index];
        slot.record = *plan.source;
        slot.record_id = state.next_record_id++;
        slot.sent_bytes = 0;
        slot.enqueue_order = state.next_enqueue_order++;
        slot.state = SlotState::Pending;
        append(state.pending[traffic_index(slot.record.traffic)], state, index);
        if (slot.record.delivery == DeliveryRule::LatestOnly) add_latest(state, index);
    }
    state.stats.latest_replacements += replaced;
    return {SendCode::Accepted, records.size(), replaced};
}

std::size_t Loopback::next_pending(const LinkState& state) const {
    if (state.pending[traffic_index(TrafficKind::Event)].head != kNone)
        return state.pending[traffic_index(TrafficKind::Event)].head;
    const std::size_t state_head = state.pending[traffic_index(TrafficKind::State)].head;
    const std::size_t stream_head = state.pending[traffic_index(TrafficKind::Stream)].head;
    if (state_head == kNone) return stream_head;
    if (stream_head == kNone) return state_head;
    return state.slots[state_head].enqueue_order < state.slots[stream_head].enqueue_order ? state_head : stream_head;
}

PumpResult Loopback::pump(LinkId link, std::size_t max_fragments) {
    auto found = links_.find(link);
    if (found == links_.end() || !found->second.up) return {};
    LinkState& state = found->second;
    PumpResult result;
    for (std::size_t i = 0; i < max_fragments; ++i) {
        if (state.fragment_count == state.fragments.size()) break;
        const std::size_t available = limits_.max_in_flight_bytes - state.fragment_bytes;
        const std::size_t index = next_pending(state);
        if (index == kNone) break;
        Slot& slot = state.slots[index];
        const std::size_t size = slot.record.payload.size;
        const std::size_t remaining = size - slot.sent_bytes;
        const std::size_t fragment = std::min(remaining, available);
        if (remaining && !fragment) break;
        if (slot.sent_bytes == 0 && slot.record.delivery == DeliveryRule::LatestOnly) remove_latest(state, index);
        RecordFragment piece{slot.record_id, slot.record.traffic, slot.record.delivery, slot.record.channel, slot.record.key,
                             slot.sent_bytes, size,
                             BufferSlice{slot.record.payload.buffer, slot.record.payload.offset + slot.sent_bytes, fragment},
                             slot.sent_bytes == 0, slot.sent_bytes + fragment == size};
        const std::size_t tail = (state.fragment_head + state.fragment_count) % state.fragments.size();
        state.fragments[tail] = {std::move(piece), index};
        ++state.fragment_count;
        state.fragment_bytes += fragment;
        slot.sent_bytes += fragment;
        ++result.fragments;
        result.bytes += fragment;
        ++state.stats.fragments_sent;
        state.stats.payload_bytes_sent += fragment;
        if (slot.sent_bytes == size) {
            remove(state.pending[traffic_index(slot.record.traffic)], state, index);
            slot.state = SlotState::Ready;
            ++result.records_completed;
            ++state.stats.records_completed;
        }
    }
    return result;
}

ReceiveResult Loopback::receive(LinkId link, std::span<RecordFragment> into) {
    auto found = links_.find(link);
    if (found == links_.end()) return {ReceiveCode::UnknownLink, 0, 0};
    LinkState& state = found->second;
    if (!state.fragment_count) return {state.up ? ReceiveCode::Empty : ReceiveCode::LinkDown, 0, 0};
    if (into.empty()) return {ReceiveCode::BufferTooSmall, 0, 0};

    ReceiveResult result{ReceiveCode::Data};
    while (state.fragment_count && result.fragments < into.size()) {
        auto& queued = state.fragments[state.fragment_head];
        into[result.fragments++] = queued.fragment;
        result.bytes += queued.fragment.payload.size;
        state.fragment_bytes -= queued.fragment.payload.size;
        if (queued.fragment.last) free_slot(state, queued.slot);
        queued = {};
        state.fragment_head = (state.fragment_head + 1) % state.fragments.size();
        --state.fragment_count;
    }
    return result;
}

LoopbackStats Loopback::stats(LinkId link) const {
    auto found = links_.find(link);
    return found == links_.end() ? LoopbackStats{} : found->second.stats;
}

bool Loopback::set_link_up(LinkId link, bool up) {
    auto found = links_.find(link);
    if (found == links_.end()) return false;
    if (found->second.up == up) return true;
    if (up) {
        if (peer_key_.empty() || !has_status_room(2)) return false;
        found->second.up = true;
        statuses_.push_back({LinkStatusKind::Candidate, link, peer_key_, LinkError::None});
        statuses_.push_back({LinkStatusKind::Up, link, {}, LinkError::None});
        return true;
    }
    if (!has_status_room(1)) return false;
    found->second.up = false;
    statuses_.push_back({LinkStatusKind::Down, link, {}, LinkError::None});
    return true;
}

} // namespace dv::net
