#include <algorithm>
#include <cstring>

#include "quic_impl.hpp"

namespace dv::net {

std::size_t QuicStack::Impl::TxUnit::copy_into(std::uint8_t* out, std::size_t room) {
    std::size_t copied = 0;
    if (head_sent < head_size) {
        const std::size_t amount = std::min<std::size_t>(room, head_size - head_sent);
        std::memcpy(out, head.data() + head_sent, amount);
        head_sent = static_cast<std::uint8_t>(head_sent + amount);
        copied += amount;
    }
    if (copied < room && payload_sent < payload_size) {
        const std::size_t amount = std::min<std::size_t>(room - copied, payload_size - payload_sent);
        std::memcpy(out + copied, payload->bytes().data() + payload_sent, amount);
        payload_sent += static_cast<std::uint32_t>(amount);
        copied += amount;
    }
    return copied;
}

void QuicStack::Impl::plan_all(std::uint64_t now_us) {
    for (auto& entry : links) plan(*entry.second, now_us);
}

void QuicStack::Impl::plan(Link& link, std::uint64_t now_us) {
    if (link.cnx == nullptr || !link.connection_ready || !link.gate_open || link.control_stream == kNoStream) return;
    picoquic_path_quality_t quality;
    std::memset(&quality, 0, sizeof(quality));
    picoquic_get_default_path_quality(link.cnx, &quality);
    const std::uint64_t base_rtt = quality.rtt_min == 0 || quality.rtt_min > 5000000 ? 100000 : quality.rtt_min;
    if (config.inflight_cap) {
        const std::uint64_t delivered = quality.bytes_sent > quality.bytes_in_transit ? quality.bytes_sent - quality.bytes_in_transit : 0;
        link.cap.update(now_us, delivered, base_rtt, link.sender->records(kDataLane) > 0, quality.rtt, quality.bytes_in_transit);
    }
    link.stats.rtt_us = quality.rtt;
    link.stats.rtt_min_us = quality.rtt_min;
    link.stats.cwin_bytes = quality.cwin;
    link.stats.pacing_rate = quality.pacing_rate;
    link.stats.lost_packets = quality.lost;
    link.stats.spurious_losses = quality.spurious_losses;
    link.stats.in_flight_bytes = quality.bytes_in_transit;
    link.stats.cap_bytes = link.cap.cap_bytes();
    link.stats.cap_active = link.cap.active() ? 1 : 0;
    link.stats.bandwidth_estimate = link.cap.bandwidth();
    stage_until(link, link.packet_capacity + link.packet_capacity / 2);
    activate(link);
}

void QuicStack::Impl::stage_until(Link& link, std::uint64_t wanted) {
    if (link.pending_bytes - link.blocked_bytes >= wanted) return;
    picoquic_path_quality_t quality;
    std::memset(&quality, 0, sizeof(quality));
    picoquic_get_default_path_quality(link.cnx, &quality);
    auto data_open = [&] { return !config.inflight_cap || link.cap.allows(quality.bytes_in_transit + link.pending_data_bytes); };
    LaneRooms rooms;
    rooms[kEventLane] = LaneRoom{true, std::numeric_limits<std::size_t>::max()};
    rooms[kDataLane] = LaneRoom{data_open(), std::numeric_limits<std::size_t>::max()};
    for (int guard = 0; guard < 4096 && link.pending_bytes - link.blocked_bytes < wanted; ++guard) {
        SendUnit unit;
        const PickKind kind = link.sender->pick(rooms, link.channel_room, unit);
        if (kind == PickKind::Idle || kind == PickKind::Blocked) break;
        stage(link, unit);
        rooms[kDataLane].open = data_open();
    }
    link.stats.pending_peak_bytes = std::max(link.stats.pending_peak_bytes, link.pending_bytes);
}

QuicStack::Impl::TxStream& QuicStack::Impl::open_tx_stream(Link& link, bool event, std::uint32_t slot) {
    const std::uint64_t id = picoquic_get_next_local_stream_id(link.cnx, 1);
    auto stream = std::make_unique<TxStream>();
    TxStream& ref = *stream;
    ref.id = id;
    ref.event = event;
    ref.slot = slot;
    link.tx_streams[id] = std::move(stream);
    if (event) link.event_stream = &ref;
    else link.channel_streams[slot] = &ref;
    if (picoquic_mark_active_stream(link.cnx, id, 1, nullptr) != 0) violation(link, "a stream could not be opened");
    ref.active = true;
    picoquic_set_stream_priority(link.cnx, id, event ? kEventPriority : PICOQUIC_DEFAULT_STREAM_PRIORITY);
    TxUnit unit;
    wire::Preface preface;
    preface.kind = event ? wire::StreamKind::Events : wire::StreamKind::Channel;
    preface.epoch = link.epoch;
    preface.slot = slot;
    unit.head_size = static_cast<std::uint8_t>(wire::put_preface(unit.head.data(), preface));
    ref.pending += unit.head_size;
    link.pending_bytes += unit.head_size;
    if (!event) link.pending_data_bytes += unit.head_size;
    ref.units.push_back(std::move(unit));
    ++link.stats.streams_opened;
    return ref;
}

void QuicStack::Impl::refresh_room(Link& link, TxStream& stream) {
    if (stream.event) return;
    const std::uint32_t ceiling = room_cap;
    const bool blocked = stream.pending >= ceiling;
    link.channel_room[stream.slot] = blocked ? 0 : static_cast<std::uint32_t>(ceiling - stream.pending);
    link.blocked_bytes -= stream.blocked_bytes;
    stream.blocked_bytes = blocked ? stream.pending : 0;
    link.blocked_bytes += stream.blocked_bytes;
}

void QuicStack::Impl::stage_datagram(Link& link, const RecordFragment& fragment) {
    DatagramUnit unit;
    wire::DatagramHeader header;
    header.traffic = fragment.traffic;
    header.id = fragment.id;
    header.channel = fragment.channel;
    header.key = fragment.key;
    unit.head_size = static_cast<std::uint8_t>(wire::put_datagram_header(unit.head.data(), header));
    unit.payload = fragment.payload;
    const std::size_t size = unit.size();
    link.datagrams.push_back(std::move(unit));
    link.pending_bytes += size;
    link.pending_data_bytes += size;
}

bool QuicStack::Impl::reset_by_stream(Link& link, const RecordFragment& fragment) {
    if (fragment.traffic == TrafficKind::Event || fragment.id >= (std::uint64_t(1) << 38)) return false;
    const auto found = link.channel_streams.find(fragment.channel_slot);
    if (found == link.channel_streams.end() || link.sender->channel_records(fragment.channel_slot) != 1) return false;
    TxStream* stream = found->second;
    link.pending_bytes -= stream->pending;
    link.pending_data_bytes -= stream->pending;
    link.blocked_bytes -= stream->blocked_bytes;
    picoquic_reset_stream(link.cnx, stream->id, (std::uint64_t(fragment.channel_slot) << 38) | fragment.id);
    link.activation.erase(std::remove(link.activation.begin(), link.activation.end(), stream), link.activation.end());
    link.channel_streams.erase(found);
    link.tx_streams.erase(stream->id);
    link.channel_room[fragment.channel_slot] = room_cap;
    ++link.stats.resets_by_stream;
    return true;
}

void QuicStack::Impl::stage(Link& link, SendUnit& unit) {
    RecordFragment& fragment = unit.fragment;
    const bool event = unit.lane == kEventLane;
    const std::size_t payload = fragment.payload ? fragment.payload->size() : 0;
    if (event) ++link.stats.event_units;
    else ++link.stats.data_units;
    if (!event && !fragment.reset && fragment.delivery == DeliveryRule::LatestOnly && fragment.first && fragment.last && link.datagram_ok &&
        payload + wire::kMaxDatagramHeader <= kDatagramBudget) {
        stage_datagram(link, fragment);
        return;
    }
    if (fragment.reset) {
        if (reset_by_stream(link, fragment)) return;
        ++link.stats.resets_in_band;
    }
    TxStream* stream = event ? link.event_stream : nullptr;
    if (!event) {
        const auto found = link.channel_streams.find(fragment.channel_slot);
        if (found != link.channel_streams.end()) stream = found->second;
    }
    if (stream == nullptr) stream = &open_tx_stream(link, event, event ? 0 : fragment.channel_slot);

    wire::FrameHeader header;
    header.continued = stream->open_record && !fragment.first && !fragment.reset && fragment.id == stream->last_id && fragment.record_offset == stream->next_offset;
    header.last = fragment.last;
    header.reset = fragment.reset;
    header.traffic = fragment.traffic;
    header.delivery = fragment.delivery;
    header.id = fragment.id;
    header.channel = fragment.channel;
    header.key = fragment.key;
    header.record_size = fragment.record_size;
    header.record_offset = fragment.record_offset;
    header.length = payload;
    TxUnit staged;
    staged.head_size = static_cast<std::uint8_t>(wire::put_frame_header(staged.head.data(), header));
    staged.payload = fragment.payload;
    staged.payload_size = static_cast<std::uint32_t>(payload);
    const std::size_t bytes = staged.remaining();
    stream->units.push_back(std::move(staged));
    stream->pending += bytes;
    link.pending_bytes += bytes;
    if (!event) link.pending_data_bytes += bytes;
    stream->open_record = !fragment.last && !fragment.reset;
    stream->last_id = fragment.id;
    stream->next_offset = fragment.record_offset + payload;
    if (event) link.has_event_staged = true;
    if (!stream->active && !stream->queued) {
        stream->queued = true;
        link.activation.push_back(stream);
    }
    refresh_room(link, *stream);
}

void QuicStack::Impl::activate(Link& link) {
    for (TxStream* stream : link.activation) {
        stream->queued = false;
        if (stream->active || stream->units.empty()) continue;
        if (picoquic_mark_active_stream(link.cnx, stream->id, 1, nullptr) == 0) stream->active = true;
    }
    link.activation.clear();
    if (!link.datagrams.empty()) picoquic_mark_datagram_ready(link.cnx, 1);
}

int QuicStack::Impl::on_prepare(Link& link, std::uint64_t stream_id, void* context, std::size_t length) {
    link.packet_capacity = std::max<std::size_t>(link.packet_capacity, length);
    if (link.gate_open) {
        stage_until(link, length + link.packet_capacity / 2);
        activate(link);
    }
    const auto found = link.tx_streams.find(stream_id);
    if (found == link.tx_streams.end()) return 0;
    TxStream& stream = *found->second;
    const std::size_t take = std::min<std::uint64_t>(length, stream.pending);
    if (take == 0) {
        stream.active = false;
        return 0;
    }
    const bool more = take < stream.pending;
    std::uint8_t* out = picoquic_provide_stream_data_buffer(context, take, 0, more ? 1 : 0);
    if (out == nullptr) return -1;
    std::size_t written = 0;
    while (written < take) {
        TxUnit& unit = stream.units.front();
        written += unit.copy_into(out + written, take - written);
        if (unit.done()) stream.units.pop_front();
    }
    stream.pending -= take;
    link.pending_bytes -= take;
    if (!stream.event) link.pending_data_bytes -= take;
    stream.active = more;
    refresh_room(link, stream);
    return 0;
}

int QuicStack::Impl::on_prepare_datagram(Link& link, void* context, std::size_t length) {
    if (link.datagrams.empty()) {
        picoquic_provide_datagram_buffer_ex(context, 0, picoquic_datagram_not_active);
        return 0;
    }
    DatagramUnit& unit = link.datagrams.front();
    const std::size_t size = unit.size();
    if (size > length) {
        picoquic_provide_datagram_buffer_ex(context, 0, picoquic_datagram_active_any_path);
        return 0;
    }
    std::uint8_t* out = picoquic_provide_datagram_buffer_ex(context, size, link.datagrams.size() > 1 ? picoquic_datagram_active_any_path : picoquic_datagram_not_active);
    if (out == nullptr) return -1;
    std::memcpy(out, unit.head.data(), unit.head_size);
    if (unit.payload) std::memcpy(out + unit.head_size, unit.payload->bytes().data(), unit.payload->size());
    link.pending_bytes -= size;
    link.pending_data_bytes -= size;
    ++link.stats.datagrams_sent;
    link.datagrams.pop_front();
    return 0;
}

void QuicStack::Impl::on_datagram_done(Link& link, const std::uint8_t* bytes, std::size_t length, bool acked) {
    wire::DatagramHeader header;
    const std::size_t used = wire::get_datagram_header(reinterpret_cast<const std::byte*>(bytes), length, header);
    if (used == wire::kIncomplete || used == wire::kInvalid) return;
    link.sender->progress(header.id, std::numeric_limits<std::uint64_t>::max(), true, false);
    if (acked) ++link.stats.datagrams_acked;
    else ++link.stats.datagrams_lost;
}

void QuicStack::Impl::reset_transmit_state(Link& link) {
    link.tx_streams.clear();
    link.channel_streams.clear();
    link.event_stream = nullptr;
    link.control_stream = kNoStream;
    link.datagrams.clear();
    link.activation.clear();
    link.pending_bytes = 0;
    link.pending_data_bytes = 0;
    link.blocked_bytes = 0;
    link.has_event_staged = false;
    std::fill(link.channel_room.begin(), link.channel_room.end(), room_cap);
}

} // namespace dv::net
