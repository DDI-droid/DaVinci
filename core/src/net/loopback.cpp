#include "davinci/net/loopback.hpp"

#include <algorithm>
#include <chrono>
#include <utility>

#include "davinci/base.hpp"

namespace dv::net {

namespace {

const QueueLimits& checked(const QueueLimits& limits) {
    const LimitProblem problem = check_limits(limits);
    DV_CHECK(problem == LimitProblem::None, "invalid network queue limits: %s", limit_problem_name(problem));
    return limits;
}

std::uint64_t system_nanoseconds() {
    const auto since_epoch = std::chrono::system_clock::now().time_since_epoch();
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(since_epoch).count());
}

} // namespace

Loopback::LinkState::LinkState(const QueueLimits& limits, SendPools& pools, std::span<const std::byte> endpoint_bytes)
    : endpoint(endpoint_bytes.begin(), endpoint_bytes.end()), sender(limits, pools) {
    rings[kDataLane].items.resize(limits.data.chunks_per_link);
    rings[kEventLane].items.resize(limits.events.chunks_per_link);
}

Loopback::Loopback(QueueLimits limits, std::span<const std::byte> peer_key, EpochClock clock)
    : limits_(checked(limits)), pools_(limits_), peer_key_(peer_key.begin(), peer_key.end()), clock_(clock) {
    chunk_bytes_[kDataLane] = FairPool(limits_.data.chunk_bytes_total, limits_.max_links, limits_.data.chunk_bytes_per_link);
    chunk_bytes_[kEventLane] = FairPool(limits_.events.chunk_bytes_total, limits_.max_links, limits_.events.chunk_bytes_per_link);
    statuses_.reserve(limits_.max_status_events);
}

bool Loopback::has_status_room(std::size_t count) const {
    return statuses_.size() <= limits_.max_status_events && count <= limits_.max_status_events - statuses_.size();
}

LinkEpoch Loopback::allocate_epoch() {
    last_epoch_ = std::max<LinkEpoch>(last_epoch_ + 1, clock_ ? clock_() : system_nanoseconds());
    return last_epoch_;
}

LinkEpoch Loopback::link_epoch(LinkId link) const {
    const auto found = links_.find(link);
    return found == links_.end() ? 0 : found->second.epoch;
}

IntentResult Loopback::report_error(LinkId link, LinkError error) {
    if (!has_status_room(1)) return IntentResult::Backpressured;
    statuses_.push_back({LinkStatusKind::Error, link, {}, error});
    return IntentResult::Rejected;
}

LinkStatus Loopback::failure_status(LinkId link, const RecordFailure& failure) {
    LinkStatus status;
    status.kind = LinkStatusKind::RecordFailed;
    status.link = link;
    status.error = failure.error;
    status.record = failure.id;
    status.traffic = failure.traffic;
    status.channel = failure.channel;
    return status;
}

void Loopback::report_failures(LinkId link, LinkState& state) {
    RecordFailure failure;
    while (has_status_room(1) && state.sender.pop_failure(failure)) statuses_.push_back(failure_status(link, failure));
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
        links_.try_emplace(intent.link, limits_, pools_, intent.endpoint).first->second.epoch = allocate_epoch();
        statuses_.push_back({LinkStatusKind::Candidate, intent.link, peer_key_, LinkError::None});
        statuses_.push_back({LinkStatusKind::Up, intent.link, {}, LinkError::None});
        return IntentResult::Accepted;
    }
    case LinkIntentKind::Close: {
        auto found = links_.find(intent.link);
        if (found == links_.end()) return report_error(intent.link, LinkError::UnknownLink);
        const LinkState& state = found->second;
        if (state.sender.records() || state.rings[kDataLane].count || state.rings[kEventLane].count) return IntentResult::Backpressured;
        if (state.up) {
            if (!has_status_room(1)) return IntentResult::Backpressured;
            statuses_.push_back({LinkStatusKind::Down, intent.link, {}, LinkError::None});
        }
        links_.erase(found);
        return IntentResult::Accepted;
    }
    case LinkIntentKind::Abandon: {
        auto found = links_.find(intent.link);
        if (found == links_.end()) return report_error(intent.link, LinkError::UnknownLink);
        LinkState& state = found->second;
        if (!has_status_room(2)) return IntentResult::Backpressured;
        const std::size_t cancelled = state.sender.cancel_all();
        drop_rings(state);
        if (state.up) statuses_.push_back({LinkStatusKind::Down, intent.link, {}, LinkError::None});
        LinkStatus status;
        status.kind = LinkStatusKind::Abandoned;
        status.link = intent.link;
        status.cancelled_records = cancelled;
        statuses_.push_back(std::move(status));
        links_.erase(found);
        return IntentResult::Accepted;
    }
    }
    return report_error(intent.link, LinkError::InvalidIntent);
}

std::size_t Loopback::poll_status(std::span<LinkStatus> into) {
    std::size_t count = std::min(into.size(), statuses_.size());
    for (std::size_t i = 0; i < count; ++i) into[i] = std::move(statuses_[i]);
    statuses_.erase(statuses_.begin(), statuses_.begin() + std::ptrdiff_t(count));
    RecordFailure failure;
    for (auto& entry : links_) {
        while (count < into.size() && entry.second.sender.pop_failure(failure)) into[count++] = failure_status(entry.first, failure);
        if (count == into.size()) break;
    }
    return count;
}

SendResult Loopback::send(LinkId link, std::span<const Record> records) {
    SendResult result;
    auto found = links_.find(link);
    if (found == links_.end()) {
        result.code = SendCode::UnknownLink;
        return result;
    }
    LinkState& state = found->second;
    if (!state.up) {
        result.code = SendCode::LinkDown;
        return result;
    }
    const bool first_is_event = !records.empty() && records.front().traffic == TrafficKind::Event;
    for (const Record& record : records) {
        if ((record.traffic == TrafficKind::Event) != first_is_event) {
            result.code = SendCode::InvalidRecord;
            result.reason = RefusalReason::MixedBatch;
            return result;
        }
    }
    for (const Record& record : records) {
        const Admission admission = state.sender.admit(record);
        if (admission.code != SendCode::Accepted) {
            result.code = admission.code;
            result.reason = admission.reason;
            return result;
        }
        if (result.accepted_records == 0) result.first_id = admission.id;
        ++result.accepted_records;
        if (admission.replaced) ++result.replaced_records;
    }
    return result;
}

LaneRoom Loopback::lane_room(const LinkState& state, std::size_t lane) const {
    const Ring& ring = state.rings[lane];
    const std::size_t link_limit = lane == kDataLane ? limits_.data.chunk_bytes_per_link : limits_.events.chunk_bytes_per_link;
    LaneRoom room;
    room.open = ring.count < ring.items.size();
    room.bytes = std::min(link_limit - ring.bytes, chunk_bytes_[lane].room(ring.bytes));
    return room;
}

PumpResult Loopback::pump(LinkId link) {
    PumpResult result;
    auto found = links_.find(link);
    if (found == links_.end() || !found->second.up) return result;
    LinkState& state = found->second;
    LaneRooms rooms;
    for (std::size_t lane = 0; lane < kLaneCount; ++lane) rooms[lane] = lane_room(state, lane);

    SendUnit unit;
    const PickKind picked = state.sender.pick(rooms, unit);
    if (picked == PickKind::Idle) return result;
    if (picked == PickKind::Blocked) {
        result.blocked = true;
        ++state.stats.blocked_pumps;
        return result;
    }
    result.source_error = picked == PickKind::SourceFailed;

    const std::size_t bytes = unit.fragment.payload ? unit.fragment.payload->size() : 0;
    result.bytes = bytes;
    if (state.drop_next && !unit.fragment.voided) {
        state.drop_next = false;
        ++state.stats.fragments_dropped;
        state.stats.payload_bytes_dropped += bytes;
        state.sender.lost(unit.slot, unit.fragment.id, unit.fragment.last);
        result.dropped_fragments = 1;
        report_failures(link, state);
        return result;
    }
    unit.fragment.epoch = state.epoch;
    Ring& ring = state.rings[unit.lane];
    Queued& queued = ring.items[(ring.head + ring.count) % ring.items.size()];
    queued.fragment = std::move(unit.fragment);
    queued.slot = unit.slot;
    ++ring.count;
    chunk_bytes_[unit.lane].move(ring.bytes, ring.bytes + bytes);
    ring.bytes += bytes;
    ++state.stats.fragments_sent;
    state.stats.payload_bytes_sent += bytes;
    if (queued.fragment.voided) ++state.stats.voids_sent;
    result.fragments = 1;
    result.records_completed = queued.fragment.last && !queued.fragment.voided ? 1 : 0;
    note_peaks(state);
    if (result.source_error) report_failures(link, state);
    return result;
}

void Loopback::take_one(LinkState& state, std::size_t lane, std::span<RecordFragment> into, ReceiveResult& result) {
    Ring& ring = state.rings[lane];
    Queued& queued = ring.items[ring.head];
    const std::size_t bytes = queued.fragment.payload ? queued.fragment.payload->size() : 0;
    chunk_bytes_[lane].move(ring.bytes, ring.bytes - bytes);
    ring.bytes -= bytes;
    const RecordFragment& fragment = queued.fragment;
    const bool current = fragment.voided ? state.sender.marker_delivered(queued.slot, fragment.id)
                                         : state.sender.delivered(queued.slot, fragment.id, fragment.record_offset, bytes, fragment.last);
    if (current) {
        if (fragment.last && !fragment.voided) ++state.stats.records_completed;
        into[result.fragments++] = std::move(queued.fragment);
        result.bytes += bytes;
    } else {
        ++result.discarded_fragments;
        ++state.stats.discarded_fragments;
    }
    queued = Queued{};
    ring.head = (ring.head + 1) % ring.items.size();
    --ring.count;
}

ReceiveResult Loopback::receive(LinkId link, std::span<RecordFragment> fragments) {
    auto found = links_.find(link);
    if (found == links_.end()) return {ReceiveCode::UnknownLink, 0, 0};
    LinkState& state = found->second;
    Ring& events = state.rings[kEventLane];
    Ring& data = state.rings[kDataLane];
    if (!events.count && !data.count) return {state.up ? ReceiveCode::Empty : ReceiveCode::LinkDown, 0, 0};
    if (fragments.empty()) return {ReceiveCode::BufferTooSmall, 0, 0};
    ReceiveResult result;
    while (result.fragments < fragments.size() && (events.count || data.count)) {
        const bool events_turn = events.count && (state.events_received < limits_.max_events_per_round || !data.count);
        take_one(state, events_turn ? kEventLane : kDataLane, fragments, result);
        if (!events_turn) state.events_received = 0;
        else if (data.count) ++state.events_received;
    }
    result.code = result.fragments ? ReceiveCode::Data : ReceiveCode::Empty;
    note_peaks(state);
    return result;
}

bool Loopback::drop_next_fragment(LinkId link) {
    auto found = links_.find(link);
    if (found == links_.end() || !found->second.up) return false;
    found->second.drop_next = true;
    return true;
}

bool Loopback::forget_progress(LinkId link) {
    auto found = links_.find(link);
    if (found == links_.end()) return false;
    found->second.forget = true;
    return true;
}

void Loopback::note_peaks(LinkState& state) {
    const std::uint64_t chunks = state.rings[kDataLane].bytes + state.rings[kEventLane].bytes;
    state.stats.peak_chunk_bytes = std::max(state.stats.peak_chunk_bytes, chunks);
}

LoopbackStats Loopback::stats(LinkId link) const {
    auto found = links_.find(link);
    if (found == links_.end()) return {};
    const LinkState& state = found->second;
    LoopbackStats copy = state.stats;
    const SchedulerStats& scheduled = state.sender.stats();
    copy.latest_replacements = scheduled.latest_replacements;
    copy.latest_index_probes = scheduled.latest_index_probes;
    copy.source_errors = scheduled.source_errors;
    copy.transport_failures = scheduled.transport_failures;
    copy.event_units = scheduled.event_units;
    copy.data_units = scheduled.data_units;
    copy.peak_record_bytes = scheduled.peak_record_bytes;
    copy.held_record_bytes = state.sender.record_bytes();
    copy.held_chunk_bytes = state.rings[kDataLane].bytes + state.rings[kEventLane].bytes;
    for (std::size_t lane = 0; lane < kLaneCount; ++lane) {
        copy.held_records[lane] = state.sender.records(lane);
        copy.held_lane_record_bytes[lane] = state.sender.record_bytes(lane);
        copy.held_lane_chunk_bytes[lane] = state.rings[lane].bytes;
    }
    return copy;
}

void Loopback::drop_rings(LinkState& state) {
    for (std::size_t lane = 0; lane < kLaneCount; ++lane) {
        Ring& ring = state.rings[lane];
        for (std::size_t i = 0; i < ring.count; ++i) ring.items[(ring.head + i) % ring.items.size()] = Queued{};
        chunk_bytes_[lane].move(ring.bytes, 0);
        ring.bytes = 0;
        ring.head = 0;
        ring.count = 0;
    }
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
    state.sender.link_lost(!state.forget);
    state.forget = false;
    state.up = false;
    statuses_.push_back({LinkStatusKind::Down, link, {}, LinkError::None});
    return true;
}

} // namespace dv::net
