#include <algorithm>
#include <cstring>
#include <unordered_map>

#include "davinci/net/links.hpp"
#include "quic_impl.hpp"

namespace dv::net {

namespace {

constexpr std::uint64_t kDatagramEntryCharge = 128;
constexpr std::size_t kProgressPerMessage = 4096;
constexpr std::uint64_t kMinimumWindow = std::uint64_t(1) << 20;

// The receiver's account of a resume, as the sender asks for it record by record.
class ResumeView final : public ResumeQuery {
public:
    explicit ResumeView(const wire::Resume& resume) : events_last_(resume.events_last) {
        for (const wire::OpenRecord& open : resume.open) offsets_[open.id] = open.offset;
        for (const wire::DoneSlot& done : resume.done) last_done_[done.slot] = done.last;
    }

    std::uint64_t handed_up(RecordId id, bool event, std::uint32_t channel_slot) override {
        if (event) {
            if (id <= events_last_) return kFinished;
        } else {
            const auto done = last_done_.find(channel_slot);
            if (done != last_done_.end() && id <= done->second) return kFinished;
        }
        const auto open = offsets_.find(id);
        return open == offsets_.end() ? 0 : open->second;
    }

private:
    RecordId events_last_;
    std::unordered_map<RecordId, std::uint64_t> offsets_;
    std::unordered_map<std::uint32_t, RecordId> last_done_;
};

std::size_t control_limit(const QueueLimits& limits) {
    const std::size_t records = limits.data.records_per_link + limits.events.records_per_link;
    return std::max<std::size_t>(wire::ControlReader::kDefaultLimit, 32 * records + 16 * sender_channel_slots(limits) + 4096);
}

} // namespace

void QuicStack::Impl::ControlSink::hello(const wire::Hello& value) { stack.on_hello(link, value); }

void QuicStack::Impl::ControlSink::progress(const wire::ProgressEntry& entry) {
    if (entry.last || entry.marker) link.latest_streams.erase(entry.id);
    link.sender->progress(entry.id, entry.bytes, entry.last, entry.marker);
}

void QuicStack::Impl::ControlSink::resume(const wire::Resume& value) { stack.apply_resume(link, value); }

void QuicStack::Impl::copy_front(const RxStream& stream, std::byte* out, std::size_t bytes) {
    for (const RxChunk& chunk : stream.queue) {
        if (bytes == 0) break;
        const std::size_t take = std::min(bytes, chunk.length);
        std::memcpy(out, chunk.slab.get() + chunk.offset, take);
        out += take;
        bytes -= take;
    }
}

std::uint64_t QuicStack::Impl::initial_window() const {
    if (config.first_window_bytes != 0) return config.first_window_bytes;
    const std::uint64_t budget = config.limits.data.chunk_bytes_per_link / 2;
    const std::uint64_t slots = std::max<std::uint64_t>(sender_channel_slots(config.limits), 1);
    const std::uint64_t ceiling = std::min<std::uint64_t>(std::min<std::uint64_t>(config.stream_window_bytes, kMinimumWindow), config.limits.events.chunk_bytes_per_link / 2);
    const std::uint64_t share = std::max<std::uint64_t>(std::min(budget / (4 * slots), ceiling), 2 * kPacketBytes);
    return std::min(share, budget / config.limits.data.records_per_link); // Every record the peer may hold can fill its first window within the budget.
}

std::uint64_t QuicStack::Impl::held_bytes(const Link& link) const {
    std::uint64_t total = link.datagram_bytes;
    for (const auto& entry : link.rx_streams) total += entry.second->queued;
    return total;
}

bool QuicStack::Impl::has_unread(const Link& link) const {
    if (!link.datagram_ring.empty() || !link.ready_streams.empty()) return true;
    if (link.event_rx == kNoStream) return false;
    const auto found = link.rx_streams.find(link.event_rx);
    return found != link.rx_streams.end() && (found->second->queued > 0 || found->second->reset_pending);
}

void QuicStack::Impl::violation(Link& link, const char* what) {
    link.stats.last_violation = what;
    push_error(link, LinkError::ProtocolViolation);
    if (link.cnx != nullptr) picoquic_close(link.cnx, 0x0A);
}

void QuicStack::Impl::request_violation(Link& link, const char* what) {
    link.violation_pending = true;
    link.violation_text = what;
    wake();
}

void QuicStack::Impl::reset_receive_state(Link& link) {
    link.rx_streams.clear();
    link.ready_streams.clear();
    link.arrived.clear();
    link.parked.clear();
    std::fill(link.next_seq.begin(), link.next_seq.end(), 0);
    std::fill(link.slot_window.begin(), link.slot_window.end(), 0);
    link.event_rx = kNoStream;
    link.progress_out.clear();
    link.events_received = 0;
    link.credit_changed.clear();
    link.sharing_streams.clear();
    link.channel_held = 0;
    link.sharing_held = 0;
    link.rx_channel_streams = 0;
    link.credit_level_stale = true;
}

bool QuicStack::Impl::adopt_epoch(Link& link, LinkEpoch epoch) {
    if (epoch == 0) return false;
    if (link.epoch_adopted) return epoch == link.peer_epoch;
    link.epoch_adopted = true;
    if (epoch != link.peer_epoch) {
        std::fill(link.rx_slots.begin(), link.rx_slots.end(), RxSlot{});
        link.rx_events = RxSlot{};
        link.guard.clear();
        link.datagram_ring.clear();
        link.datagram_bytes = 0;
        link.peer_epoch = epoch;
    }
    link.resume_to_send = true;
    return true;
}

void QuicStack::Impl::on_hello(Link& link, const wire::Hello& hello) {
    if (hello.channel_slots > link.rx_slots.size() || !adopt_epoch(link, hello.epoch)) {
        violation(link, "the peer's hello does not fit this link");
        return;
    }
    confirm_session(link);
}

void QuicStack::Impl::apply_resume(Link& link, const wire::Resume& resume) {
    if (resume.epoch != link.epoch) {
        ++link.stats.resumes_stale;
        return;
    }
    if (link.gate_open) return;
    ResumeView view(resume);
    link.sender->resume(view);
    link.gate_open = true;
    ++link.stats.resumes_applied;
}

void QuicStack::Impl::make_ready(Link& link, RxStream& stream) {
    if (stream.ready || stream.stage != RxStage::Frames || stream.preface.kind == wire::StreamKind::Events || !stream.current) return;
    stream.ready = true;
    if (carrier != nullptr && (!stream.sorted || stream.carried)) link.arrived.push_back(stream.id);
    else link.ready_streams.push_back(stream.id);
}

// Takes what there is of a record's stream, within the room given, and ends the stream after its record.
QuicStack::Impl::RxRead QuicStack::Impl::read_stream(Link& link, RxStream& stream, std::span<RecordFragment> into, std::size_t& produced) {
    stream.ready = false;
    unaccount(link, stream);
    const bool parsed = pull(link, stream, into, produced, 16);
    account(link, stream);
    note_credit(link, stream);
    if (!parsed) {
        request_violation(link, "the peer's channel stream held bytes that are not records");
        return RxRead::Broken;
    }
    if (stream.queued == 0) {
        const std::uint64_t emptied = picoquic_current_time(); // How often the reader empties the stream, which the window must also cover.
        if (stream.read_us != 0) stream.read_gap_us = stream.read_gap_us == 0 ? emptied - stream.read_us : (7 * stream.read_gap_us + (emptied - stream.read_us)) / 8;
        stream.read_us = emptied;
    }
    const bool ended = stream.fin && stream.queued == 0 && !stream.reset_pending;
    if (ended && (stream.in_payload || !stream.carry.empty())) {
        request_violation(link, "a record's stream ended before its record did");
        return RxRead::Broken;
    }
    if (stream.dead || ended) {
        finish_rx_stream(link, stream.id);
        return RxRead::Ended;
    }
    return stream.queued > 0 || stream.reset_pending ? RxRead::More : RxRead::Dry;
}

// A channel's oldest stream is read, sharing the link's credit, from the window its channel's last stream grew to.
void QuicStack::Impl::make_current(Link& link, RxStream& stream) {
    unaccount(link, stream);
    stream.current = true;
    stream.window = std::max(stream.window, link.slot_window[stream.preface.slot]);
    account(link, stream);
    note_credit(link, stream);
    if (stream.queued > 0 || stream.reset_pending || stream.fin) make_ready(link, stream);
}

// A record's stream read to its end, or to its reset, hands its channel to the stream of the next record.
void QuicStack::Impl::finish_rx_stream(Link& link, std::uint64_t stream_id) {
    const auto found = link.rx_streams.find(stream_id);
    if (found == link.rx_streams.end()) return;
    RxStream& stream = *found->second;
    const std::uint32_t slot = stream.preface.slot;
    unaccount(link, stream);
    stream.counted = false;
    account(link, stream);
    if (stream.window > link.slot_window[slot]) link.slot_window[slot] = stream.window;
    link.rx_streams.erase(found);
    const auto next = link.parked.find((std::uint64_t(slot) << 40) | ++link.next_seq[slot]);
    if (next == link.parked.end()) return;
    const std::uint64_t next_id = next->second;
    link.parked.erase(next);
    make_current(link, *link.rx_streams.at(next_id));
}

bool QuicStack::Impl::read_preface(Link& link, RxStream& stream, const std::uint8_t*& data, std::size_t& length) {
    const std::size_t take = std::min(length, wire::kMaxPreface - stream.carry.size());
    const auto* begin = reinterpret_cast<const std::byte*>(data);
    stream.carry.insert(stream.carry.end(), begin, begin + take);
    const std::size_t used = wire::get_preface(stream.carry.data(), stream.carry.size(), stream.preface);
    if (used == wire::kInvalid || (used == wire::kIncomplete && stream.carry.size() >= wire::kMaxPreface)) {
        violation(link, "the peer's stream does not begin with a preface");
        return false;
    }
    if (used == wire::kIncomplete) {
        data += take;
        length -= take;
        return true;
    }
    const std::size_t extra = stream.carry.size() - used;
    data += take - extra;
    length -= take - extra;
    stream.consumed += used;
    stream.carry.clear();
    if (stream.preface.kind == wire::StreamKind::Control) {
        stream.stage = RxStage::Control;
        return true;
    }
    if (!adopt_epoch(link, stream.preface.epoch)) {
        violation(link, "the peer's epoch is not the one it announced");
        return false;
    }
    if (stream.preface.kind == wire::StreamKind::Channel && stream.preface.slot >= link.rx_slots.size()) {
        violation(link, "the peer's stream names a channel slot beyond its table");
        return false;
    }
    if (stream.preface.kind == wire::StreamKind::Events) {
        if (link.event_rx != kNoStream && link.event_rx != stream.id) {
            violation(link, "the peer opened a second events stream");
            return false;
        }
        link.event_rx = stream.id;
        stream.stage = RxStage::Frames;
        return true;
    }
    const std::uint32_t slot = stream.preface.slot;
    if (stream.preface.seq < link.next_seq[slot] || (stream.preface.seq > link.next_seq[slot] && !link.parked.emplace((std::uint64_t(slot) << 40) | stream.preface.seq, stream.id).second)) {
        violation(link, "the peer opened a record's stream at a place its channel already has");
        return false;
    }
    stream.stage = RxStage::Frames;
    stream.counted = true;
    account(link, stream);
    if (stream.preface.seq == link.next_seq[slot]) make_current(link, stream);
    return true;
}

void QuicStack::Impl::on_stream_data(Link& link, picoquic_cnx_t* cnx, std::uint64_t stream_id, const std::uint8_t* bytes, std::size_t length, bool fin) {
    if ((stream_id & 3) != (link.inbound ? 2u : 3u)) {
        violation(link, "the peer opened a stream it may not");
        return;
    }
    auto found = link.rx_streams.find(stream_id);
    if (found == link.rx_streams.end()) {
        auto stream = std::make_unique<RxStream>(control_limit(config.limits));
        stream->id = stream_id;
        stream->granted = initial_window();
        stream->window = stream->granted;
        picoquic_set_app_flow_control(cnx, stream_id, 1);
        found = link.rx_streams.emplace(stream_id, std::move(stream)).first;
    }
    RxStream& stream = *found->second;
    unaccount(link, stream);
    stream.received += length;
    stream.fin = stream.fin || fin;
    if (stream.received >= stream.granted && !stream.fin) {
        stream.hit_limit = true;
        stream.held_at = stream.granted;
    }
    account(link, stream);
    if (fin) make_ready(link, stream);
    if (length == 0) return;
    const std::uint8_t* data = bytes;
    std::size_t remaining = length;
    if (stream.stage == RxStage::Preface && !read_preface(link, stream, data, remaining)) return;
    note_credit(link, stream);
    if (stream.stage == RxStage::Control) {
        if (remaining > 0 && !stream.control.feed(reinterpret_cast<const std::byte*>(data), remaining)) {
            violation(link, "the control stream grew past its limit");
            return;
        }
        ControlSink sink(*this, link);
        if (!stream.control.parse(sink)) {
            violation(link, "the control stream held bytes that are not a message");
            return;
        }
        stream.consumed = stream.received;
        return;
    }
    if (stream.stage != RxStage::Frames || remaining == 0) return;
    RxChunk chunk;
    chunk.slab = std::make_shared_for_overwrite<std::byte[]>(remaining);
    std::memcpy(chunk.slab.get(), data, remaining);
    chunk.length = remaining;
    if (config.stamp_events && stream.preface.kind == wire::StreamKind::Events) chunk.taken_ns = steady_ns();
    unaccount(link, stream);
    stream.queue.push_back(std::move(chunk));
    stream.queued += remaining;
    account(link, stream);
    make_ready(link, stream);
}

bool QuicStack::Impl::handle_header(Link&, RxStream& stream) {
    wire::FrameHeader& frame = stream.frame;
    if (frame.continued) {
        if (!stream.context_open) return false;
        const bool last = frame.last;
        const std::uint64_t length = frame.length;
        frame = stream.context;
        frame.continued = true;
        frame.last = last;
        frame.length = length;
        frame.record_offset = stream.next_offset;
    } else {
        stream.context = frame;
        stream.next_offset = frame.record_offset;
        stream.weight = frame.weight;
    }
    const bool event_stream = stream.preface.kind == wire::StreamKind::Events;
    if (event_stream != (frame.traffic == TrafficKind::Event)) return false;
    if (frame.reset) {
        if (frame.length != 0) return false;
    } else if (frame.length > frame.record_size || frame.record_offset > frame.record_size - frame.length) {
        return false;
    }
    stream.payload_left = frame.length;
    stream.in_payload = true;
    return true;
}

void QuicStack::Impl::drop_front(RxStream& stream, std::size_t bytes) {
    stream.consumed += bytes;
    stream.queued -= bytes;
    while (bytes > 0) {
        RxChunk& chunk = stream.queue.front();
        const std::size_t take = std::min(bytes, chunk.length);
        chunk.offset += take;
        chunk.length -= take;
        bytes -= take;
        if (chunk.length == 0) stream.queue.pop_front();
    }
}

bool QuicStack::Impl::pull(Link& link, RxStream& stream, std::span<RecordFragment> into, std::size_t& produced, std::size_t limit) {
    std::size_t made = 0;
    const auto emit = [&](BufferHandle payload, std::size_t length, bool frame_done) {
        const wire::FrameHeader& frame = stream.frame;
        RecordFragment& fragment = into[produced++];
        fragment = RecordFragment{};
        fragment.id = frame.id;
        fragment.traffic = frame.traffic;
        fragment.delivery = frame.delivery;
        fragment.channel = frame.channel;
        fragment.key = frame.key;
        fragment.record_offset = stream.next_offset;
        fragment.record_size = frame.record_size;
        fragment.reset = frame.reset;
        fragment.first = !frame.reset && stream.next_offset == 0;
        fragment.last = frame_done && frame.last;
        fragment.channel_slot = frame.traffic == TrafficKind::Event ? 0 : stream.preface.slot;
        fragment.payload = std::move(payload);
        stream.next_offset += length;
        if (frame_done) stream.context_open = !frame.last && !frame.reset;
        ++made;
    };
    const bool record_stream = stream.preface.kind == wire::StreamKind::Channel;
    while (made < limit && produced < into.size() && stream.queued > 0) {
        if (!stream.in_payload) {
            if (record_stream && stream.headed) return false; // Bytes past the end of the stream's one record.
            std::array<std::byte, wire::kMaxFrameHeader> candidate;
            const std::size_t have = stream.carry.size();
            if (have > 0) std::memcpy(candidate.data(), stream.carry.data(), have);
            const std::size_t want = static_cast<std::size_t>(std::min<std::uint64_t>(wire::kMaxFrameHeader - have, stream.queued));
            copy_front(stream, candidate.data() + have, want);
            const std::size_t total = have + want;
            const std::size_t used = record_stream ? wire::get_record_header(candidate.data(), total, stream.frame) : wire::get_frame_header(candidate.data(), total, stream.frame);
            if (used == wire::kInvalid || (used == wire::kIncomplete && total >= wire::kMaxFrameHeader) || (used != wire::kIncomplete && used <= have)) return false;
            if (used == wire::kIncomplete) {
                stream.carry.assign(candidate.begin(), candidate.begin() + static_cast<std::ptrdiff_t>(total));
                drop_front(stream, want);
                continue;
            }
            drop_front(stream, used - have);
            stream.carry.clear();
            stream.headed = record_stream;
            if (!handle_header(link, stream)) return false;
            if (stream.payload_left == 0) {
                emit(BufferHandle{}, 0, true);
                stream.in_payload = false;
            }
            continue;
        }
        RxChunk& chunk = stream.queue.front();
        const std::size_t amount = static_cast<std::size_t>(std::min<std::uint64_t>(stream.payload_left, chunk.length));
        const std::uint64_t taken_ns = chunk.taken_ns;
        std::shared_ptr<const void> owner = chunk.slab;
        BufferHandle payload = std::make_shared<const Buffer>(std::move(owner), std::span<const std::byte>(chunk.slab.get() + chunk.offset, amount));
        drop_front(stream, amount);
        stream.payload_left -= amount;
        const bool done = stream.payload_left == 0;
        if (done && taken_ns != 0) link.event_stamps.push_back({stream.frame.id, taken_ns});
        emit(std::move(payload), amount, done);
        if (done) stream.in_payload = false;
    }
    if (stream.reset_pending && stream.queued == 0 && made < limit && produced < into.size()) {
        RecordFragment& fragment = into[produced++];
        fragment = RecordFragment{};
        fragment.reset = true;
        fragment.last = true;
        fragment.id = stream.reset_code;
        fragment.traffic = TrafficKind::Stream;
        fragment.channel_slot = stream.preface.slot;
        stream.reset_pending = false;
        stream.dead = true;
    }
    return true;
}

// A reset record's stream keeps only its preface, which the transport delivers first; its other bytes are dropped and the reset is handed up in the channel's order.
void QuicStack::Impl::on_stream_reset(Link& link, picoquic_cnx_t* cnx, std::uint64_t stream_id) {
    const auto found = link.rx_streams.find(stream_id);
    if (found == link.rx_streams.end() || found->second->stage != RxStage::Frames || found->second->preface.kind != wire::StreamKind::Channel) {
        violation(link, "the peer reset a stream that is not a record's");
        return;
    }
    RxStream& stream = *found->second;
    unaccount(link, stream);
    stream.consumed += stream.queued;
    stream.queue.clear();
    stream.queued = 0;
    stream.carry.clear();
    stream.in_payload = false;
    stream.reset_pending = true;
    stream.reset_code = picoquic_get_remote_stream_error(cnx, stream_id);
    stream.fin = true;
    account(link, stream);
    make_ready(link, stream);
}

void QuicStack::Impl::on_datagram(Link& link, const std::uint8_t* bytes, std::size_t length) {
    wire::DatagramHeader header;
    const std::size_t used = wire::get_datagram_header(reinterpret_cast<const std::byte*>(bytes), length, header);
    if (link.peer_epoch == 0 || used == wire::kIncomplete || used == wire::kInvalid) return;
    const std::uint64_t payload = length - used;
    const std::uint64_t charge = payload + kDatagramEntryCharge;
    if (link.datagram_bytes + charge > config.limits.data.chunk_bytes_per_link / 4 || link.datagram_ring.size() >= config.limits.data.chunks_per_link) {
        ++link.stats.datagrams_refused;
        return;
    }
    if (!link.guard.accept(header.traffic, header.channel, header.key, header.id)) {
        ++link.stats.datagrams_stale;
        wire::ProgressEntry entry;
        entry.id = header.id;
        entry.bytes = payload;
        entry.last = true;
        link.progress_out.push_back(entry);
        return;
    }
    HeldDatagram held;
    RecordFragment& fragment = held.fragment;
    fragment.id = header.id;
    fragment.traffic = header.traffic;
    fragment.delivery = DeliveryRule::LatestOnly;
    fragment.channel = header.channel;
    fragment.key = header.key;
    fragment.record_size = payload;
    fragment.first = true;
    fragment.last = true;
    fragment.standalone = true;
    if (payload > 0) {
        const auto* begin = reinterpret_cast<const std::byte*>(bytes + used);
        auto storage = std::make_shared<std::vector<std::byte>>(begin, begin + payload);
        const std::byte* view = storage->data();
        const std::size_t size = storage->size();
        std::shared_ptr<const void> owner = std::move(storage);
        fragment.payload = std::make_shared<const Buffer>(std::move(owner), std::span<const std::byte>(view, size));
    }
    if (carrier != nullptr && header.traffic == TrafficKind::Stream) {
        carrier->arrived(link.id, fragment);
        track_handed_up(link, fragment, payload);
        ++link.stats.datagrams_received;
        return;
    }
    held.charge = charge;
    link.datagram_bytes += charge;
    link.datagram_ring.push_back(std::move(held));
    ++link.stats.datagrams_received;
}

void QuicStack::Impl::track_handed_up(Link& link, const RecordFragment& fragment, std::size_t bytes) {
    if (fragment.standalone) {
        wire::ProgressEntry entry;
        entry.id = fragment.id;
        entry.bytes = fragment.record_size;
        entry.last = true;
        link.progress_out.push_back(entry);
        return;
    }
    const bool event = fragment.traffic == TrafficKind::Event;
    RxSlot& slot = event ? link.rx_events : link.rx_slots[fragment.channel_slot];
    if (fragment.reset) {
        if (slot.open && slot.id <= fragment.id) slot.open = false;
        slot.last_done = std::max(slot.last_done, fragment.id);
        wire::ProgressEntry entry;
        entry.id = fragment.id;
        entry.marker = true;
        link.progress_out.push_back(entry);
        return;
    }
    if (!slot.open || slot.id != fragment.id) {
        slot.open = true;
        slot.id = fragment.id;
    }
    slot.offset = fragment.record_offset + bytes;
    const bool finished = fragment.last;
    if (finished) {
        slot.open = false;
        slot.last_done = std::max(slot.last_done, fragment.id);
    }
    if (!link.progress_out.empty()) {
        wire::ProgressEntry& tail = link.progress_out.back();
        if (!tail.marker && tail.id == fragment.id && !tail.last) {
            tail.bytes += bytes;
            tail.last = finished;
            return;
        }
    }
    wire::ProgressEntry entry;
    entry.id = fragment.id;
    entry.bytes = bytes;
    entry.last = finished;
    link.progress_out.push_back(entry);
}

// Progress goes at most once per the delay picoquic asks of acknowledgements: RTT / 4, at most 10 ms, at least the announced min_ack_delay (frames.c picoquic_compute_ack_delay_max).
std::uint64_t QuicStack::Impl::progress_due_us(const Link& link) const {
    return link.progress_sent_us + std::max(std::min<std::uint64_t>(link.stats.rtt_us / 4, 10000), link.progress_floor_us);
}

void QuicStack::Impl::send_control(Link& link, std::uint64_t now_us) {
    const bool resume_due = link.resume_to_send && link.peer_epoch != 0;
    if (link.injected_control.empty() && !resume_due && (link.progress_out.empty() || now_us < progress_due_us(link))) return;
    std::vector<std::byte> out;
    out.swap(link.injected_control);
    if (resume_due) {
        wire::Resume resume;
        resume.epoch = link.peer_epoch;
        resume.events_last = link.rx_events.last_done;
        if (link.rx_events.open) resume.open.push_back({link.rx_events.id, link.rx_events.offset});
        for (std::size_t i = 0; i < link.rx_slots.size(); ++i) {
            const RxSlot& slot = link.rx_slots[i];
            if (slot.open) resume.open.push_back({slot.id, slot.offset});
            if (slot.last_done != 0) resume.done.push_back({static_cast<std::uint32_t>(i), slot.last_done});
        }
        wire::append_resume(out, resume);
        link.resume_to_send = false;
    }
    for (std::size_t offset = 0; offset < link.progress_out.size(); offset += kProgressPerMessage) {
        const std::size_t count = std::min(kProgressPerMessage, link.progress_out.size() - offset);
        wire::append_progress(out, std::span<const wire::ProgressEntry>(link.progress_out.data() + offset, count));
    }
    if (!link.progress_out.empty()) {
        link.progress_sent_us = now_us;
        ++link.stats.progress_messages;
    }
    link.progress_out.clear();
    if (!out.empty()) picoquic_add_to_stream(link.cnx, link.control_stream, reinterpret_cast<const std::uint8_t*>(out.data()), out.size(), 0);
}

void QuicStack::Impl::note_credit(Link& link, RxStream& stream) {
    if (stream.changed) return;
    stream.changed = true;
    link.credit_changed.push_back(stream.id);
}

// Credit a stream holds ahead of what was read; an ended stream holds only what it received.
std::uint64_t QuicStack::Impl::credit_held(const RxStream& stream) {
    const std::uint64_t limit = stream.fin ? stream.received : stream.granted;
    return limit > stream.consumed ? limit - stream.consumed : 0;
}

void QuicStack::Impl::unaccount(Link& link, RxStream& stream) {
    if (!stream.counted) return;
    const std::uint64_t held = credit_held(stream);
    link.channel_held -= held;
    --link.rx_channel_streams;
    if (stream.sharing) link.sharing_held -= held;
}

// Adds a channel stream back into the link's credit totals, and onto or off the list of streams that share the credit while they carry a record.
void QuicStack::Impl::account(Link& link, RxStream& stream) {
    const bool sharing = stream.counted && stream.current && !stream.dead && (stream.queued > 0 || stream.in_payload || stream.context_open || stream.hit_limit);
    if (sharing != stream.sharing) {
        stream.sharing = sharing;
        if (sharing) link.sharing_streams.push_back(stream.id);
        else link.sharing_streams.erase(std::find(link.sharing_streams.begin(), link.sharing_streams.end(), stream.id));
        link.credit_level_stale = true;
    }
    if (!stream.counted) return;
    const std::uint64_t held = credit_held(stream);
    link.channel_held += held;
    ++link.rx_channel_streams;
    if (sharing) link.sharing_held += held;
}

// The credit per unit of weight that fills the channels' budget when the sharing streams' windows ask for more than it holds: a stream that asks for less keeps what it asks for, and the rest is split by weight.
void QuicStack::Impl::level_credit(Link& link) {
    link.credit_level_stale = false;
    const std::uint64_t initial = initial_window();
    const std::uint64_t slots = sender_channel_slots(config.limits);
    const std::uint64_t reserve = slots > link.rx_channel_streams ? (slots - link.rx_channel_streams) * initial : 0;
    const std::uint64_t idle_held = link.channel_held - link.sharing_held;
    const std::uint64_t budget = config.limits.data.chunk_bytes_per_link / 2;
    double room = budget > reserve + idle_held ? double(budget - reserve - idle_held) : 0.0;
    struct Ask {
        double per_weight;
        double bytes;
        double weight;
    };
    std::vector<Ask> asks;
    double weights = 0;
    for (const std::uint64_t id : link.sharing_streams) {
        const RxStream& stream = *link.rx_streams.at(id);
        const double bytes = double(std::max(stream.window, initial));
        asks.push_back({bytes / double(stream.weight), bytes, double(stream.weight)});
        weights += double(stream.weight);
    }
    std::sort(asks.begin(), asks.end(), [](const Ask& a, const Ask& b) { return a.per_weight < b.per_weight; });
    link.credit_level = std::numeric_limits<double>::infinity();
    for (const Ask& ask : asks) {
        if (ask.per_weight * weights > room) {
            link.credit_level = weights > 0 ? room / weights : 0.0;
            break;
        }
        room -= ask.bytes;
        weights -= ask.weight;
    }
}

std::uint64_t QuicStack::Impl::events_window() const { return std::min<std::uint64_t>(config.stream_window_bytes, config.limits.events.chunk_bytes_per_link / 2); }

// A stream whose peer has used half the window its credit follows cannot wait for the next packet to wake the loop; grant_credit holds back less than that.
bool QuicStack::Impl::credit_wanted(const Link& link) const {
    for (const std::uint64_t id : link.credit_changed) {
        const auto found = link.rx_streams.find(id);
        if (found == link.rx_streams.end()) continue;
        const RxStream& stream = *found->second;
        if (stream.fin || stream.stage != RxStage::Frames) continue;
        const std::uint64_t window = stream.counted ? std::max(stream.window, initial_window()) : events_window();
        if (stream.granted <= stream.received + window / 2) return true;
    }
    return false;
}

// Credit follows what the upper stack took, from one budget per link; a channel's window doubles when its peer used all of it, and when the windows ask for more than the budget holds, the channels split it by the sender's weights, so the shares stay the scheduler's.
void QuicStack::Impl::grant_credit(Link& link, std::uint64_t now) {
    if (link.credit_changed.empty() || link.cnx == nullptr || !link.connection_ready) return;
    const std::uint64_t initial = initial_window();
    const std::uint64_t ceiling = std::max<std::uint64_t>(config.stream_window_bytes, initial);
    const std::uint64_t events = events_window();
    const std::uint64_t slots = sender_channel_slots(config.limits);
    const std::uint64_t budget = config.limits.data.chunk_bytes_per_link / 2;
    if (link.credit_level_stale) level_credit(link);
    const auto open = [&](RxStream& stream, std::uint64_t window, std::uint64_t limit) {
        if (limit <= stream.granted) return false;
        if (stream.granted > stream.received + window / 2 && limit - stream.granted < window / 4) return false; // Not worth a frame yet.
        if (picoquic_open_flow_control(link.cnx, stream.id, limit > stream.received ? limit - stream.received : 0) != 0) {
            note_credit(link, stream);
            return false;
        }
        stream.granted = limit;
        return true;
    };
    link.credit_scratch.swap(link.credit_changed);
    for (const std::uint64_t id : link.credit_scratch) {
        const auto found = link.rx_streams.find(id);
        if (found == link.rx_streams.end()) continue;
        RxStream& stream = *found->second;
        stream.changed = false;
        if (stream.stage == RxStage::Control) {
            const std::uint64_t window = std::max<std::uint64_t>(initial, 64 * 1024);
            open(stream, window, stream.consumed + window);
            continue;
        }
        if (stream.stage != RxStage::Frames) continue;
        if (!stream.counted) {
            open(stream, events, stream.consumed + events);
            continue;
        }
        if (stream.fin) continue; // The stream has all its bytes; no credit can help it.
        unaccount(link, stream);
        if (stream.held_at != 0 && stream.consumed >= stream.held_at) { // The peer used all its credit and the reader took all of it: the window held the peer.
            stream.held_at = 0;
            if (stream.window < ceiling) {
                stream.window = std::min(2 * stream.window, ceiling);
                link.credit_level_stale = true;
                ++link.probe.doublings_held;
            }
        }
        std::uint64_t target = initial;
        if (stream.sharing) {
            const double share = link.credit_level * double(stream.weight);
            target = std::max<std::uint64_t>(initial, share < double(stream.window) ? static_cast<std::uint64_t>(share) : stream.window);
        }
        const std::uint64_t reserve = slots > link.rx_channel_streams + 1 ? (slots - link.rx_channel_streams - 1) * initial : 0;
        const std::uint64_t held = credit_held(stream);
        const std::uint64_t free_credit = budget > reserve + link.channel_held + held ? budget - reserve - link.channel_held - held : 0;
        std::uint64_t limit = std::min(stream.consumed + target, stream.granted + free_credit);
        limit = std::max(limit, stream.consumed + initial); // Credit other streams hold never starves a stream below its first window.
        if (open(stream, target, limit)) {
            ++link.probe.grants;
            stream.hit_limit = false;
            // Credit raised again within two round trips, the reader's own interval included, means the window, not the reader, holds the peer (quiche's autotuning).
            if (stream.sharing && stream.raised_us != 0 && now - stream.raised_us < 2 * (link.stats.rtt_us + stream.read_gap_us) && stream.window < ceiling) {
                stream.window = std::min(2 * stream.window, ceiling);
                link.credit_level_stale = true;
                ++link.probe.doublings_quick;
            }
            stream.raised_us = now;
        }
        account(link, stream);
    }
    link.credit_scratch.clear();
}

} // namespace dv::net
