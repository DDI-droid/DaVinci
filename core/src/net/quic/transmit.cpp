#include <algorithm>
#include <cstring>

#include "credit.h"
#include "probe.h"
#include "quic_impl.hpp"

namespace dv::net {

namespace {

constexpr std::uint64_t kSlowSourceUs = 1000; // A source read slower than this is counted, because it holds up the network thread.
constexpr std::uint64_t kUnlockAfterUs = 200; // A source that once read slower than this is read with the lock let go from then on.
constexpr std::size_t kSlowSourcesKept = 1024;

} // namespace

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
    planning.clear();
    for (auto& entry : links) planning.push_back(entry.second.get());
    for (Link* link : planning) plan(*link, now_us);
}

BufferHandle QuicStack::Impl::UnlockedReader::read(const RecordSourceHandle& source, std::uint64_t offset, std::size_t bytes) {
    const std::uint64_t begun = picoquic_current_time();
    const bool known_slow = slow.contains(source.get());
    BufferHandle payload = known_slow ? read_unlocked(source, offset, bytes) : source->read_chunk(offset, bytes);
    took_us = picoquic_current_time() - begun;
    if (!known_slow && took_us > kUnlockAfterUs) {
        if (slow.size() >= kSlowSourcesKept) slow.clear();
        slow.insert(source.get());
    }
    return payload;
}

BufferHandle QuicStack::Impl::UnlockedReader::read_unlocked(const RecordSourceHandle& source, std::uint64_t offset, std::size_t bytes) {
    const RecordSourceHandle held = source;
    lock.unlock();
    struct Relock {
        SpinningMutex& mutex;
        ~Relock() { mutex.lock(); }
    } relock{lock};
    return held->read_chunk(offset, bytes);
}

void QuicStack::Impl::plan(Link& link, std::uint64_t now_us) {
    if (link.cnx == nullptr || !link.connection_ready || !link.gate_open || link.control_stream == kNoStream) return;
    picoquic_path_quality_t quality;
    std::memset(&quality, 0, sizeof(quality));
    picoquic_get_default_path_quality(link.cnx, &quality);
    link.stats.rtt_us = quality.rtt;
    link.stats.rtt_min_us = quality.rtt_min;
    link.stats.cwin_bytes = quality.cwin;
    link.stats.pacing_rate = quality.pacing_rate;
    link.stats.lost_packets = quality.lost;
    link.stats.spurious_losses = quality.spurious_losses;
    link.stats.in_flight_bytes = quality.bytes_in_transit;
    sweep_datagram_watch(link, now_us);
    set_aside_blocked(link);
    if (config.probe) probe_link(link, now_us, quality);
    stage_until(link, link.packet_capacity + link.packet_capacity / 2);
    activate(link);
}

namespace {

enum ProbeHeld : std::uint8_t { kHeldIdle, kHeldCwin, kHeldCredit, kHeldConnectionCredit, kHeldOpen };

void copy_settings(QuicProbe& probe, const dv_probe_connection_t& connection) {
    probe.congestion = connection.congestion;
    probe.congestion_options = connection.congestion_options;
    probe.max_ack_delay_us = connection.local_max_ack_delay_us;
    probe.peer_max_ack_delay_us = connection.peer_max_ack_delay_us;
    probe.max_streams_uni = connection.local_max_streams_uni;
    probe.reset_stream_at = connection.reset_stream_at != 0;
    probe.pmtud_required = connection.pmtud_required != 0;
    probe.packet_train_mode = connection.packet_train_mode != 0;
    probe.datagram_priority = connection.datagram_priority;
}

} // namespace

// The settings the connection runs with, read once when it comes up, so a result can name them without the probe.
void QuicStack::Impl::read_settings(Link& link) {
    dv_probe_connection_t connection;
    dv_probe_connection(link.cnx, &connection);
    copy_settings(link.probe, connection);
    const picoquic_tp_t* announced = picoquic_get_transport_parameters(link.cnx, 1);
    link.progress_floor_us = announced != nullptr && announced->min_ack_delay != 0 ? announced->min_ack_delay : kAckDelayMinUs;
}

// Bench only: what held sending since the last plan, charged to the state the last plan saw, and the receiver's credit as it stands.
void QuicStack::Impl::probe_link(Link& link, std::uint64_t now_us, const picoquic_path_quality_t& quality) {
    QuicProbe& probe = link.probe;
    if (link.probe_at_us != 0 && now_us > link.probe_at_us) {
        const std::uint64_t elapsed = now_us - link.probe_at_us;
        switch (link.probe_held) {
        case kHeldIdle: probe.idle_us += elapsed; break;
        case kHeldCwin: probe.cwin_us += elapsed; break;
        case kHeldCredit: probe.credit_us += elapsed; break;
        case kHeldConnectionCredit: probe.connection_credit_us += elapsed; break;
        default: probe.open_us += elapsed; break;
        }
        if (link.probe_stalled) probe.stalled_us += elapsed;
    }
    link.probe_at_us = now_us;
    probe.at_us = now_us;
    probe.in_transit = quality.bytes_in_transit;
    probe.cwin = quality.cwin;
    probe.pacing_rate = quality.pacing_rate;
    probe.rtt_us = quality.rtt;
    dv_probe_connection_t connection;
    dv_probe_connection(link.cnx, &connection);
    probe.cc_state = connection.cc_state;
    probe.cc_bw = connection.cc_bw;
    probe.connection_sent = connection.data_sent;
    probe.connection_limit = connection.maxdata_remote;
    probe.packets_sent = connection.packets_sent;
    probe.packets_received = connection.packets_received;
    probe.trains = connection.trains;
    probe.trains_short = connection.trains_short;
    probe.trains_cwin = connection.trains_cwin;
    probe.trains_pacing = connection.trains_pacing;
    probe.trains_other = connection.trains_other;
    probe.ack_gap = connection.ack_gap;
    probe.ack_delay_us = connection.ack_delay_us;
    probe.ack_frequency = connection.ack_frequency != 0;
    copy_settings(probe, connection);
    const dv_probe_acks_t acks = dv_probe_acks(link.cnx);
    probe.acks = acks.acks;
    probe.acks_app_limited = acks.acks_app_limited;
    probe.acked_bytes = acks.acked_bytes;

    bool found = false;
    bool stalled = false;
    for (const auto& entry : link.channel_streams) {
        std::uint64_t sent = 0;
        std::uint64_t limit = 0;
        stalled = stalled || entry.second->stalled;
        if (!dv_probe_stream(link.cnx, entry.second->id, &sent, &limit) || (found && sent <= probe.stream_sent)) continue;
        found = true;
        probe.stream_sent = sent;
        probe.stream_limit = limit;
    }
    const std::uint64_t headroom = probe.stream_limit > probe.stream_sent ? probe.stream_limit - probe.stream_sent : 0;
    if (found) {
        probe.stream_headroom_min = link.probe_min_fresh ? headroom : std::min(probe.stream_headroom_min, headroom);
        link.probe_min_fresh = false;
    }
    const std::uint64_t connection_headroom = connection.maxdata_remote > connection.data_sent ? connection.maxdata_remote - connection.data_sent : 0;
    const bool waiting = link.sender->data_waiting() || link.pending_data_bytes > 0;
    const bool window_room = quality.cwin > quality.bytes_in_transit + kPacketBytes;
    link.probe_stalled = stalled;
    link.probe_held = !waiting ? kHeldIdle : !window_room ? kHeldCwin : (found && headroom < kPacketBytes) ? kHeldCredit
                                                                                       : connection_headroom < kPacketBytes ? kHeldConnectionCredit : kHeldOpen;

    const RxStream* most = nullptr;
    for (const auto& entry : link.rx_streams)
        if (entry.second->counted && (most == nullptr || entry.second->received > most->received)) most = entry.second.get();
    if (most != nullptr) {
        probe.rx_received = most->received;
        probe.rx_consumed = most->consumed;
        probe.rx_granted = most->granted;
        probe.rx_window = most->window;
        probe.rx_sharing = most->sharing;
    }
}

// Events are staged first, up to the scheduler's budget while data can go, and apart from the data target, so data never holds them back.
void QuicStack::Impl::stage_until(Link& link, std::uint64_t wanted) {
    for (const RecordId id : link.cancels) cancel_record(link, id);
    link.cancels.clear();
    constexpr std::size_t kUnbounded = std::numeric_limits<std::size_t>::max();
    const auto data_open = [&] { return link.sender->data_waiting(); };
    LaneRooms rooms;
    rooms[kEventLane] = LaneRoom{true, kUnbounded};
    const std::uint64_t event_target = std::max<std::uint64_t>(wanted, 2 * link.packet_capacity);
    const auto data_could_go = [&] { return link.pending_data_bytes > link.blocked_bytes; }; // Staged and not stalled.
    const auto events_open = [&] { return link.events_since_data_taken < config.limits.max_events_per_round || !data_could_go(); };
    for (int guard = 0; guard < 4096 && link.sender->events_waiting() && events_open() && (link.event_stream == nullptr || link.event_stream->pending < event_target); ++guard) {
        rooms[kDataLane] = LaneRoom{link.pending_data_bytes <= link.blocked_bytes && data_open(), kUnbounded}; // Data already staged is the data's turn.
        SendUnit unit;
        const PickKind kind = timed_pick(link, rooms, unit);
        if (kind == PickKind::Idle || kind == PickKind::Blocked) break;
        const bool data_turn = unit.lane == kDataLane;
        stage(link, unit);
        if (data_turn) break;
        if (data_could_go()) ++link.events_since_data_taken; // Only events that went while data could go count against the budget.
        else link.events_since_data_taken = 0;
    }
    rooms[kEventLane].open = false;
    for (int guard = 0; guard < 4096 && link.pending_data_bytes - link.blocked_bytes < wanted; ++guard) {
        rooms[kDataLane] = LaneRoom{data_open(), kUnbounded};
        if (!rooms[kDataLane].open) break;
        SendUnit unit;
        const PickKind kind = timed_pick(link, rooms, unit);
        if (kind == PickKind::Idle || kind == PickKind::Blocked) break;
        stage(link, unit);
    }
    link.stats.pending_peak_bytes = std::max(link.stats.pending_peak_bytes, link.pending_bytes);
}

// The pick's own work is short; what can be slow is the source read inside it, which the reader times.
PickKind QuicStack::Impl::timed_pick(Link& link, const LaneRooms& rooms, SendUnit& unit) {
    reader.took_us = 0;
    const PickKind kind = link.sender->pick(rooms, link.channel_room, unit);
    const std::uint64_t took = reader.took_us;
    if (took > kSlowSourceUs) {
        ++link.stats.slow_source_reads;
        link.stats.slow_source_max_us = std::max(link.stats.slow_source_max_us, took);
        add_warning("a record source took over a millisecond to read, which holds up the sending of every link; sources must not block");
    }
    return kind;
}

// A staged channel stream the peer gives no more credit is set aside, from the transport's own flow-control state.
void QuicStack::Impl::set_aside_blocked(Link& link) {
    for (std::size_t i = 0; i < link.staged.size();) {
        TxStream& stream = *link.staged[i];
        if (dv_quic_stream_has_credit(link.cnx, stream.id)) {
            ++i;
            continue;
        }
        stream.stalled = true;
        stream.listed = false;
        link.staged[i] = link.staged.back();
        link.staged.pop_back();
        refresh_room(link, stream);
    }
}

void QuicStack::Impl::list_staged(Link& link, TxStream& stream) {
    if (stream.event || stream.listed || stream.stalled || stream.pending == 0) return;
    stream.listed = true;
    link.staged.push_back(&stream);
}

void QuicStack::Impl::unlist_staged(Link& link, TxStream& stream) {
    if (!stream.listed) return;
    stream.listed = false;
    link.staged.erase(std::find(link.staged.begin(), link.staged.end(), &stream));
}

// Counts the data the transport takes while an event waits, which the per-packet pick keeps to at most the packet being built.
void QuicStack::Impl::note_data_taken(Link& link, std::size_t bytes) {
    link.events_since_data_taken = 0;
    const bool event_waits = link.sender->events_waiting() || (link.event_stream != nullptr && link.event_stream->pending > 0);
    if (!event_waits) {
        link.data_taken_while_event_waits = 0;
        return;
    }
    link.data_taken_while_event_waits += bytes;
    link.stats.data_ahead_of_event_max_bytes = std::max(link.stats.data_ahead_of_event_max_bytes, link.data_taken_while_event_waits);
}

// A latest-only record sent as a datagram stays held until the receiver reports it handed up; one it has not reported in time is sent again.
void QuicStack::Impl::sweep_datagram_watch(Link& link, std::uint64_t now_us) {
    if (link.datagram_watch.empty() || now_us < link.watch_swept_us + 50000) return;
    link.watch_swept_us = now_us;
    for (auto it = link.datagram_watch.begin(); it != link.datagram_watch.end();) {
        if (link.sender->find(it->first) == kNoSlot) {
            it = link.datagram_watch.erase(it);
            continue;
        }
        if (now_us >= it->second.deadline_us) {
            if (link.sender->requeue(it->first)) ++link.stats.datagrams_requeued;
            it->second.deadline_us = std::numeric_limits<std::uint64_t>::max();
        }
        ++it;
    }
}

// Events have one stream for the connection; every other record opens a stream of its own.
QuicStack::Impl::TxStream& QuicStack::Impl::open_tx_stream(Link& link, bool event, const RecordFragment& fragment) {
    const std::uint64_t id = picoquic_get_next_local_stream_id(link.cnx, 1);
    const std::uint32_t slot = event ? 0 : fragment.channel_slot;
    auto stream = std::make_unique<TxStream>();
    TxStream& ref = *stream;
    ref.id = id;
    ref.event = event;
    ref.slot = slot;
    ref.record = fragment.id;
    link.tx_streams[id] = std::move(stream);
    if (event) link.event_stream = &ref;
    else link.channel_streams[slot] = &ref;
    if (picoquic_mark_active_stream(link.cnx, id, 1, nullptr) != 0) violation(link, "a stream could not be opened");
    ref.active = true;
    picoquic_set_stream_priority(link.cnx, id, event ? kEventPriority : kChannelPriority);
    TxUnit unit;
    wire::Preface preface;
    preface.kind = event ? wire::StreamKind::Events : wire::StreamKind::Channel;
    preface.epoch = link.epoch;
    preface.slot = slot;
    if (!event) preface.seq = link.tx_seq[slot]++;
    unit.head_size = static_cast<std::uint8_t>(wire::put_preface(unit.head.data(), preface));
    ref.preface_size = unit.head_size;
    if (!event && fragment.delivery == DeliveryRule::LatestOnly) link.latest_streams[fragment.id] = LatestStream{id, unit.head_size};
    ref.pending += unit.head_size;
    link.pending_bytes += unit.head_size;
    if (!event) link.pending_data_bytes += unit.head_size;
    ref.units.push_back(std::move(unit));
    list_staged(link, ref);
    ++link.stats.streams_opened;
    return ref;
}

// A channel whose record is fully staged has no room until its stream ends, so it has one record in progress.
void QuicStack::Impl::refresh_room(Link& link, TxStream& stream) {
    if (stream.event) return;
    const std::uint32_t ceiling = room_cap;
    const bool blocked = stream.stalled || stream.fin || stream.pending >= ceiling;
    link.channel_room[stream.slot] = blocked ? 0 : static_cast<std::uint32_t>(ceiling - stream.pending);
    link.blocked_bytes -= stream.blocked_bytes;
    stream.blocked_bytes = blocked ? stream.pending : 0;
    link.blocked_bytes += stream.blocked_bytes;
}

void QuicStack::Impl::stage_datagram(Link& link, const RecordFragment& fragment) {
    DatagramUnit unit;
    unit.id = fragment.id;
    wire::DatagramHeader header;
    header.traffic = fragment.traffic;
    header.id = fragment.id;
    header.channel = fragment.channel;
    header.key = fragment.key;
    unit.head_size = static_cast<std::uint8_t>(wire::put_datagram_header(unit.head.data(), header));
    unit.payload = fragment.payload;
    unit.channel_bytes_at_staging = link.stats.record_stream_bytes;
    const std::size_t size = unit.size();
    link.datagrams.push_back(std::move(unit));
    link.pending_bytes += size;
    link.pending_data_bytes += size;
}

void QuicStack::Impl::drop_tx_stream(Link& link, TxStream& stream) {
    link.pending_bytes -= stream.pending;
    link.pending_data_bytes -= stream.pending;
    link.blocked_bytes -= stream.blocked_bytes;
    unlist_staged(link, stream);
    if (stream.queued) link.activation.erase(std::remove(link.activation.begin(), link.activation.end(), &stream), link.activation.end());
    const auto slot = link.channel_streams.find(stream.slot);
    if (slot != link.channel_streams.end() && slot->second == &stream) {
        link.channel_streams.erase(slot);
        link.channel_room[stream.slot] = room_cap;
    }
    link.tx_streams.erase(stream.id);
}

// The record's stream is reset with its preface kept, so the receiver hands up the reset in the channel's order.
void QuicStack::Impl::reset_record_stream(Link& link, TxStream& stream, RecordId id) {
    if (picoquic_reset_stream_at(link.cnx, stream.id, id, stream.preface_size) != 0) violation(link, "a record's stream could not be reset");
    link.latest_streams.erase(id);
    drop_tx_stream(link, stream);
    ++link.stats.resets_by_stream;
}

// Drops what is staged of a record whose stream has given the transport nothing past its preface.
void QuicStack::Impl::keep_preface_only(Link& link, TxStream& stream) {
    std::uint64_t dropped = 0;
    while (stream.units.size() > 1) {
        dropped += stream.units.back().remaining();
        stream.units.pop_back();
    }
    stream.pending -= dropped;
    link.pending_bytes -= dropped;
    link.pending_data_bytes -= dropped;
    stream.open_record = false;
    stream.headed = false;
    stream.fin = false;
}

// A latest-only record a newer value replaced: its stream is reset, or ends after its preface when nothing else of it went out.
void QuicStack::Impl::cancel_record(Link& link, RecordId id) {
    const auto found = link.latest_streams.find(id);
    if (found == link.latest_streams.end() || link.cnx == nullptr) return;
    const LatestStream latest = found->second;
    link.latest_streams.erase(found);
    const auto open = link.tx_streams.find(latest.stream);
    if (open == link.tx_streams.end()) {
        if (picoquic_reset_stream_at(link.cnx, latest.stream, id, latest.preface_size) == 0) ++link.stats.resets_by_stream;
        return;
    }
    TxStream& stream = *open->second;
    if (stream.provided >= stream.preface_size) {
        reset_record_stream(link, stream, id);
        return;
    }
    keep_preface_only(link, stream);
    stream.fin = true;
    refresh_room(link, stream);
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
    TxStream* stream = event ? link.event_stream : nullptr;
    if (!event) {
        const auto found = link.channel_streams.find(fragment.channel_slot);
        if (found != link.channel_streams.end() && found->second->record == fragment.id) stream = found->second; // Every record on a stream of its own.
    }
    if (fragment.reset) {
        if (!event && stream != nullptr) {
            if (stream->provided >= stream->preface_size) {
                reset_record_stream(link, *stream, fragment.id);
                return;
            }
            keep_preface_only(link, *stream);
        }
        ++link.stats.resets_in_band; // Nothing of the record went out past its preface, so a reset header ends its stream.
    }
    if (stream == nullptr) stream = &open_tx_stream(link, event, fragment);

    wire::FrameHeader header;
    header.continued = stream->open_record && !fragment.first && !fragment.reset && fragment.id == stream->last_id && fragment.record_offset == stream->next_offset;
    header.last = fragment.last;
    header.reset = fragment.reset;
    header.traffic = fragment.traffic;
    header.delivery = fragment.delivery;
    header.id = fragment.id;
    header.channel = fragment.channel;
    header.key = fragment.key;
    if (!event) header.weight = link.sender->channel_weight(fragment.channel_slot);
    header.record_size = fragment.record_size;
    header.record_offset = fragment.record_offset;
    header.length = payload;
    TxUnit staged;
    if (event) {
        staged.head_size = static_cast<std::uint8_t>(wire::put_frame_header(staged.head.data(), header));
    } else if (!stream->headed) {
        staged.head_size = static_cast<std::uint8_t>(wire::put_record_header(staged.head.data(), header));
        stream->headed = true;
    }
    staged.payload = fragment.payload;
    staged.payload_size = static_cast<std::uint32_t>(payload);
    const std::size_t bytes = staged.remaining();
    stream->units.push_back(std::move(staged));
    stream->pending += bytes;
    link.pending_bytes += bytes;
    if (!event) link.pending_data_bytes += bytes;
    list_staged(link, *stream);
    stream->open_record = !fragment.last && !fragment.reset;
    stream->last_id = fragment.id;
    stream->next_offset = fragment.record_offset + payload;
    if (!event && fragment.last) stream->fin = true;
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
    const bool more = take < stream.pending;
    const bool fin = stream.fin && !more;
    if (take == 0 && !fin) {
        // A packet can have room for the frame's header alone; a stream with bytes staged keeps its turn.
        stream.active = stream.pending > 0;
        picoquic_provide_stream_data_buffer(context, 0, 0, stream.active);
        return 0;
    }
    std::uint8_t* out = picoquic_provide_stream_data_buffer(context, take, fin ? 1 : 0, more ? 1 : 0);
    if (out == nullptr) return -1;
    std::size_t written = 0;
    while (written < take) {
        TxUnit& unit = stream.units.front();
        written += unit.copy_into(out + written, take - written);
        if (unit.done()) stream.units.pop_front();
    }
    stream.pending -= take;
    stream.provided += take;
    link.pending_bytes -= take;
    const bool event = stream.event;
    if (event) {
        link.data_taken_while_event_waits = 0;
    } else {
        link.pending_data_bytes -= take;
        link.stats.record_stream_bytes += take;
        note_data_taken(link, take);
        stream.stalled = false;
        if (stream.pending == 0) unlist_staged(link, stream);
        else list_staged(link, stream);
    }
    stream.active = more;
    if (fin) drop_tx_stream(link, stream); // The transport has all of the record; it resends what is lost.
    else refresh_room(link, stream);
    if (!event && link.gate_open && link.sender->events_waiting()) {
        stage_until(link, 0); // The event budget reopened with this data, so the next packet carries the waiting events.
        activate(link);
    }
    return 0;
}

// A value the sender no longer holds was replaced by a newer one or already handed up, so it is not sent.
void QuicStack::Impl::drop_released_datagrams(Link& link) {
    while (!link.datagrams.empty() && link.sender->find(link.datagrams.front().id) == kNoSlot) {
        const std::size_t size = link.datagrams.front().size();
        link.pending_bytes -= size;
        link.pending_data_bytes -= size;
        ++link.stats.datagrams_dropped;
        link.datagrams.pop_front();
    }
}

int QuicStack::Impl::on_prepare_datagram(Link& link, void* context, std::size_t length) {
    drop_released_datagrams(link);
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
    note_data_taken(link, size);
    ++link.stats.datagrams_sent;
    link.stats.data_ahead_of_datagram_max_bytes = std::max(link.stats.data_ahead_of_datagram_max_bytes, link.stats.record_stream_bytes - unit.channel_bytes_at_staging);
    DatagramWatch& watch = link.datagram_watch[unit.id];
    const std::uint64_t wait_us = std::max<std::uint64_t>(250000, 4 * link.stats.rtt_us);
    watch.deadline_us = picoquic_current_time() + (wait_us << std::min<std::uint32_t>(watch.attempts, 4));
    ++watch.attempts;
    link.datagrams.pop_front();
    return 0;
}

void QuicStack::Impl::on_datagram_done(Link& link, const std::uint8_t* bytes, std::size_t length, bool acked) {
    wire::DatagramHeader header;
    const std::size_t used = wire::get_datagram_header(reinterpret_cast<const std::byte*>(bytes), length, header);
    if (used == wire::kIncomplete || used == wire::kInvalid) return;
    if (acked) {
        ++link.stats.datagrams_acked;
        return;
    }
    ++link.stats.datagrams_lost;
    if (link.sender->requeue(header.id)) ++link.stats.datagrams_requeued;
}

void QuicStack::Impl::reset_transmit_state(Link& link) {
    link.tx_streams.clear();
    link.channel_streams.clear();
    link.latest_streams.clear();
    link.cancels.clear();
    std::fill(link.tx_seq.begin(), link.tx_seq.end(), 0);
    link.event_stream = nullptr;
    link.control_stream = kNoStream;
    link.datagrams.clear();
    link.datagram_watch.clear();
    link.activation.clear();
    link.staged.clear();
    link.data_taken_while_event_waits = 0;
    link.events_since_data_taken = 0;
    link.pending_bytes = 0;
    link.pending_data_bytes = 0;
    link.blocked_bytes = 0;
    link.has_event_staged = false;
    std::fill(link.channel_room.begin(), link.channel_room.end(), room_cap);
}

} // namespace dv::net
