#include "davinci/net/loopback.hpp"

#include <algorithm>
#include <cstring>
#include <limits>
#include <utility>

namespace dv::net {

using std::ptrdiff_t;
using std::size_t;
using std::uint8_t;

Loopback::Loopback(QueueLimits limits, std::span<const std::byte> peer_key) : limits_(limits), peer_key_(peer_key.begin(), peer_key.end()) {
    statuses_.reserve(limits_.max_status_events);
}

bool Loopback::has_status_room(size_t count) const {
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
        if (!has_status_room(2)) return IntentResult::Backpressured;
        LinkState state;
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
        if (!found->second.records.empty()) return IntentResult::Backpressured;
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

size_t Loopback::poll_status(std::span<LinkStatus> into) {
    size_t count = std::min(into.size(), statuses_.size());
    for (size_t i = 0; i < count; ++i) into[i] = std::move(statuses_[i]);
    statuses_.erase(statuses_.begin(), statuses_.begin() + ptrdiff_t(count));
    return count;
}

bool Loopback::same_key(const PendingRecord& pending, const Record& record) {
    return pending.active && pending.delivery == DeliveryRule::LatestOnly && record.delivery == DeliveryRule::LatestOnly &&
           pending.traffic == record.traffic && pending.channel == record.channel && pending.key == record.key;
}

void Loopback::compact(LinkState& state) {
    size_t record_out = 0;
    size_t byte_out = 0;
    for (size_t record_in = 0; record_in < state.records.size(); ++record_in) {
        PendingRecord record = state.records[record_in];
        if (!record.active) continue;
        if (record.size && record.offset != byte_out)
            std::memmove(state.payload.data() + byte_out, state.payload.data() + record.offset, record.size);
        record.offset = byte_out;
        state.records[record_out++] = record;
        byte_out += record.size;
    }
    state.records.resize(record_out);
    state.payload.resize(byte_out);
}

SendResult Loopback::send(LinkId link, std::span<const Record> records) {
    auto found = links_.find(link);
    if (found == links_.end()) return {SendCode::UnknownLink, 0, 0};
    LinkState& state = found->second;
    if (!state.up) return {SendCode::LinkDown, 0, 0};
    if (records.empty()) return {SendCode::Accepted, 0, 0};
    if (records.size() > limits_.max_batch_records) return {SendCode::Backpressured, 0, 0};
    for (const Record& record : records) {
        bool valid_traffic = record.traffic == TrafficKind::State || record.traffic == TrafficKind::Event || record.traffic == TrafficKind::Stream;
        bool valid_delivery = record.delivery == DeliveryRule::Ordered || record.delivery == DeliveryRule::LatestOnly;
        if (!valid_traffic || !valid_delivery || (record.traffic == TrafficKind::Event && record.delivery != DeliveryRule::Ordered) ||
            (record.payload.size() && !record.payload.data()))
            return {SendCode::InvalidRecord, 0, 0};
    }

    compact(state);
    std::vector<uint8_t> keep(records.size(), 1);
    std::vector<uint8_t> remove(state.records.size(), 0);
    size_t replaced_records = 0;
    size_t removed_bytes = 0;
    for (size_t i = 0; i < records.size(); ++i) {
        if (records[i].delivery != DeliveryRule::LatestOnly) continue;
        for (size_t j = 0; j < state.records.size(); ++j) {
            if (!remove[j] && same_key(state.records[j], records[i])) {
                remove[j] = 1;
                ++replaced_records;
                removed_bytes += state.records[j].size;
            }
        }
        for (size_t j = 0; j < i; ++j) {
            if (!keep[j] || records[j].delivery != DeliveryRule::LatestOnly) continue;
            if (records[j].traffic == records[i].traffic && records[j].channel == records[i].channel && records[j].key == records[i].key) {
                keep[j] = 0;
                ++replaced_records;
            }
        }
    }

    size_t added_records = 0;
    size_t added_bytes = 0;
    for (size_t i = 0; i < records.size(); ++i) {
        if (!keep[i]) continue;
        ++added_records;
        if (records[i].payload.size() > std::numeric_limits<size_t>::max() - added_bytes)
            return {SendCode::Backpressured, 0, 0};
        added_bytes += records[i].payload.size();
    }
    size_t prior_replaced = 0;
    for (uint8_t value : remove) prior_replaced += value != 0;
    size_t current_records = state.records.size() - prior_replaced;
    size_t current_bytes = state.payload.size() - removed_bytes;
    if (added_records > limits_.max_records - current_records || added_bytes > limits_.max_bytes - current_bytes)
        return {SendCode::Backpressured, 0, 0};
    state.records.reserve(current_records + added_records);
    state.payload.reserve(current_bytes + added_bytes);

    for (size_t i = 0; i < remove.size(); ++i) if (remove[i]) state.records[i].active = false;
    compact(state);
    for (size_t i = 0; i < records.size(); ++i) {
        if (!keep[i]) continue;
        const Record& record = records[i];
        size_t offset = state.payload.size();
        if (!record.payload.empty()) state.payload.insert(state.payload.end(), record.payload.begin(), record.payload.end());
        state.records.push_back({record.traffic, record.delivery, record.channel, record.key, offset, record.payload.size(), true});
    }
    return {SendCode::Accepted, records.size(), replaced_records};
}

size_t Loopback::next_record(const LinkState& state) const {
    size_t best = state.records.size();
    TrafficPriority best_priority = TrafficPriority::StateAndStreams;
    for (size_t i = 0; i < state.records.size(); ++i) {
        const PendingRecord& candidate = state.records[i];
        if (!candidate.active) continue;
        bool blocked = false;
        if (candidate.delivery == DeliveryRule::Ordered) {
            for (size_t j = 0; j < i; ++j) {
                const PendingRecord& earlier = state.records[j];
                if (earlier.active && earlier.delivery == DeliveryRule::Ordered && earlier.traffic == candidate.traffic &&
                    earlier.channel == candidate.channel) {
                    blocked = true;
                    break;
                }
            }
        }
        if (blocked) continue;
        TrafficPriority candidate_priority = priority(candidate.traffic);
        if (best == state.records.size() || candidate_priority < best_priority) {
            best = i;
            best_priority = candidate_priority;
        }
    }
    return best;
}

ReceiveResult Loopback::receive(LinkId link, std::span<Record> into, std::span<std::byte> payload) {
    auto found = links_.find(link);
    if (found == links_.end()) return {ReceiveCode::UnknownLink, 0, 0, 0};
    LinkState& state = found->second;
    if (!state.up) return {ReceiveCode::LinkDown, 0, 0, 0};

    ReceiveResult result;
    while (true) {
        size_t index = next_record(state);
        if (index == state.records.size()) break;
        const PendingRecord& pending = state.records[index];
        size_t available_records = into.size() - result.records;
        size_t available_bytes = payload.size() - result.bytes;
        if (!available_records || pending.size > available_bytes) {
            if (!result.records) return {ReceiveCode::BufferTooSmall, 0, 0, pending.size};
            break;
        }
        if (pending.size) std::memcpy(payload.data() + result.bytes, state.payload.data() + pending.offset, pending.size);
        into[result.records] = {pending.traffic, pending.delivery, pending.channel, pending.key,
                                std::span<const std::byte>(payload.subspan(result.bytes, pending.size))};
        result.bytes += pending.size;
        ++result.records;
        state.records[index].active = false;
    }
    if (!result.records) return {ReceiveCode::Empty, 0, 0, result.required_bytes};
    result.code = ReceiveCode::Data;
    compact(state);
    return result;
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
