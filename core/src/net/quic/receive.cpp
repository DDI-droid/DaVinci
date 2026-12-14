#include <algorithm>
#include <cstring>
#include <unordered_map>

#include "quic_impl.hpp"

namespace dv::net {

namespace {

constexpr std::uint64_t kResetIdBits = 38;
constexpr std::uint64_t kResetIdMask = (std::uint64_t(1) << kResetIdBits) - 1;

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

} // namespace

std::uint64_t QuicStack::Impl::window_for(bool event) const {
    const std::uint64_t ring = event ? config.limits.events.chunk_bytes_per_link : config.limits.data.chunk_bytes_per_link;
    return std::max<std::uint64_t>(std::min<std::uint64_t>(config.stream_window_bytes, ring / 4), 2 * kPacketBytes);
}

void QuicStack::Impl::violation(Link& link, const char* what) {
    (void)what;
    push_error(link, LinkError::ProtocolViolation);
    if (link.cnx != nullptr) picoquic_close(link.cnx, 0x0A);
}

void QuicStack::Impl::reset_receive_state(Link& link) {
    link.rx_streams.clear();
    for (InboundRing& ring : link.inbound_rings) ring.clear();
    link.progress_out.clear();
    link.events_received = 0;
    link.credit_dirty = false;
}

bool QuicStack::Impl::adopt_epoch(Link& link, LinkEpoch epoch) {
    if (epoch == 0) return false;
    if (link.epoch_adopted) return epoch == link.peer_epoch;
    link.epoch_adopted = true;
    if (epoch != link.peer_epoch) {
        std::fill(link.rx_slots.begin(), link.rx_slots.end(), RxSlot{});
        link.rx_events = RxSlot{};
        link.guard.clear();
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

void QuicStack::Impl::on_stream_data(Link& link, picoquic_cnx_t*, std::uint64_t stream_id, const std::uint8_t* bytes, std::size_t length) {
    if ((stream_id & 3) != (link.inbound ? 2u : 3u)) {
        violation(link, "the peer opened a stream it may not");
        return;
    }
    auto found = link.rx_streams.find(stream_id);
    if (found == link.rx_streams.end()) {
        auto stream = std::make_unique<RxStream>();
        stream->id = stream_id;
        stream->granted = std::min(window_for(true), window_for(false));
        found = link.rx_streams.emplace(stream_id, std::move(stream)).first;
    }
    RxStream& stream = *found->second;
    stream.received += length;
    if (stream.stage == RxStage::Dead || length == 0) return;
    stream.slab.reset();
    stream.slab_base = bytes;
    stream.slab_size = length;
    if (!consume(link, stream, bytes, length)) violation(link, "the peer sent bytes that are not a valid stream");
    stream.slab.reset();
}

bool QuicStack::Impl::consume(Link& link, RxStream& stream, const std::uint8_t* data, std::size_t length) {
    struct Handler final : wire::ControlHandler {
        Handler(Impl& stack_ref, Link& link_ref) : stack(stack_ref), link(link_ref) {}
        void hello(const wire::Hello& value) override { stack.on_hello(link, value); }
        void progress(const wire::ProgressEntry& entry) override { link.sender->progress(entry.id, entry.bytes, entry.last, entry.marker); }
        void resume(const wire::Resume& value) override { stack.apply_resume(link, value); }
        Impl& stack;
        Link& link;
    };

    std::size_t position = 0;
    while (position < length) {
        switch (stream.stage) {
        case RxStage::Preface: {
            const std::size_t take = std::min(length - position, wire::kMaxPreface - stream.carry.size());
            const auto* begin = reinterpret_cast<const std::byte*>(data + position);
            stream.carry.insert(stream.carry.end(), begin, begin + take);
            const std::size_t used = wire::get_preface(stream.carry.data(), stream.carry.size(), stream.preface);
            if (used == wire::kInvalid) return false;
            if (used == wire::kIncomplete) {
                if (stream.carry.size() >= wire::kMaxPreface) return false;
                position += take;
                break;
            }
            position += take - (stream.carry.size() - used);
            stream.overhead = used;
            stream.carry.clear();
            if (stream.preface.kind == wire::StreamKind::Control) {
                stream.stage = RxStage::Control;
                break;
            }
            if (!adopt_epoch(link, stream.preface.epoch)) return false;
            if (stream.preface.kind == wire::StreamKind::Channel && stream.preface.slot >= link.rx_slots.size()) return false;
            stream.stage = RxStage::Frames;
            break;
        }
        case RxStage::Control: {
            stream.control.feed(reinterpret_cast<const std::byte*>(data + position), length - position);
            position = length;
            Handler handler(*this, link);
            if (!stream.control.parse(handler)) return false;
            stream.consumed = stream.received;
            break;
        }
        case RxStage::Frames: {
            if (!stream.in_payload) {
                const std::size_t take = std::min(length - position, wire::kMaxFrameHeader - stream.carry.size());
                const auto* begin = reinterpret_cast<const std::byte*>(data + position);
                stream.carry.insert(stream.carry.end(), begin, begin + take);
                const std::size_t used = wire::get_frame_header(stream.carry.data(), stream.carry.size(), stream.frame);
                if (used == wire::kInvalid) return false;
                if (used == wire::kIncomplete) {
                    if (stream.carry.size() >= wire::kMaxFrameHeader) return false;
                    position += take;
                    break;
                }
                position += take - (stream.carry.size() - used);
                stream.carry.clear();
                stream.overhead += used;
                if (!handle_header(link, stream)) return false;
                if (stream.payload_left == 0) {
                    if (!emit_piece(link, stream, nullptr, 0, true)) return false;
                    stream.in_payload = false;
                }
                break;
            }
            const std::size_t amount = static_cast<std::size_t>(std::min<std::uint64_t>(stream.payload_left, length - position));
            stream.payload_left -= amount;
            const bool done = stream.payload_left == 0;
            if (!emit_piece(link, stream, data + position, amount, done)) return false;
            position += amount;
            if (done) stream.in_payload = false;
            break;
        }
        case RxStage::Dead: return true;
        }
    }
    return true;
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

bool QuicStack::Impl::emit_piece(Link& link, RxStream& stream, const std::uint8_t* data, std::size_t length, bool frame_done) {
    const wire::FrameHeader& frame = stream.frame;
    const bool event = frame.traffic == TrafficKind::Event;
    Inbound item;
    RecordFragment& fragment = item.fragment;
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
    fragment.channel_slot = event ? 0 : stream.preface.slot;
    if (length > 0) {
        if (!stream.slab) {
            const auto* begin = reinterpret_cast<const std::byte*>(stream.slab_base);
            stream.slab = std::make_shared<std::vector<std::byte>>(begin, begin + stream.slab_size);
        }
        std::shared_ptr<const void> owner = stream.slab;
        const std::byte* view = stream.slab->data() + (data - stream.slab_base);
        fragment.payload = std::make_shared<const Buffer>(std::move(owner), std::span<const std::byte>(view, length));
    }
    item.stream = stream.id;
    item.wire_bytes = length + stream.overhead;
    item.charge = item.wire_bytes;
    stream.overhead = 0;
    stream.next_offset += length;
    if (frame_done) stream.context_open = !frame.last && !frame.reset;
    return link.inbound_rings[event ? kEventLane : kDataLane].push(std::move(item));
}

void QuicStack::Impl::on_stream_reset(Link& link, picoquic_cnx_t* cnx, std::uint64_t stream_id) {
    const std::uint64_t code = picoquic_get_remote_stream_error(cnx, stream_id);
    const std::uint64_t slot = code >> kResetIdBits;
    if (slot >= link.rx_slots.size()) {
        violation(link, "the peer reset a stream for a channel it does not have");
        return;
    }
    const auto found = link.rx_streams.find(stream_id);
    if (found != link.rx_streams.end()) found->second->stage = RxStage::Dead;
    Inbound item;
    item.fragment.reset = true;
    item.fragment.last = true;
    item.fragment.id = code & kResetIdMask;
    item.fragment.traffic = TrafficKind::Stream;
    item.fragment.channel_slot = static_cast<std::uint32_t>(slot);
    if (!link.inbound_rings[kDataLane].push(std::move(item))) violation(link, "the receive queue overflowed");
}

void QuicStack::Impl::on_datagram(Link& link, const std::uint8_t* bytes, std::size_t length) {
    wire::DatagramHeader header;
    const std::size_t used = wire::get_datagram_header(reinterpret_cast<const std::byte*>(bytes), length, header);
    if (link.peer_epoch == 0 || used == wire::kIncomplete || used == wire::kInvalid) return;
    if (!link.guard.accept(header.traffic, header.channel, header.key, header.id)) {
        ++link.stats.datagrams_stale;
        return;
    }
    Inbound item;
    RecordFragment& fragment = item.fragment;
    fragment.id = header.id;
    fragment.traffic = header.traffic;
    fragment.delivery = DeliveryRule::LatestOnly;
    fragment.channel = header.channel;
    fragment.key = header.key;
    fragment.record_size = length - used;
    fragment.first = true;
    fragment.last = true;
    fragment.standalone = true;
    if (length > used) {
        const auto* begin = reinterpret_cast<const std::byte*>(bytes + used);
        auto storage = std::make_shared<std::vector<std::byte>>(begin, begin + (length - used));
        const std::byte* view = storage->data();
        const std::size_t size = storage->size();
        std::shared_ptr<const void> owner = std::move(storage);
        fragment.payload = std::make_shared<const Buffer>(std::move(owner), std::span<const std::byte>(view, size));
    }
    item.charge = length - used;
    if (link.inbound_rings[kDataLane].push(std::move(item))) ++link.stats.datagrams_received;
}

void QuicStack::Impl::track_handed_up(Link& link, const RecordFragment& fragment, std::size_t bytes) {
    if (fragment.standalone) return;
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

void QuicStack::Impl::send_control(Link& link) {
    std::vector<std::byte> out;
    if (link.resume_to_send && link.peer_epoch != 0) {
        if (link.stale_resume_pending) {
            wire::Resume stale;
            stale.epoch = link.peer_epoch ^ 0xA5A5A5A5A5A5A5A5ull;
            wire::append_resume(out, stale);
            link.stale_resume_pending = false;
        }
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
    if (!link.progress_out.empty()) {
        wire::append_progress(out, link.progress_out);
        link.progress_out.clear();
    }
    if (!out.empty()) picoquic_add_to_stream(link.cnx, link.control_stream, reinterpret_cast<const std::uint8_t*>(out.data()), out.size(), 0);
}

void QuicStack::Impl::grant_credit(Link& link) {
    for (auto& entry : link.rx_streams) {
        RxStream& stream = *entry.second;
        if (stream.stage == RxStage::Dead || stream.stage == RxStage::Preface) continue;
        if (stream.needs_app_flow) {
            picoquic_set_app_flow_control(link.cnx, stream.id, 1);
            stream.needs_app_flow = false;
        }
        const std::uint64_t window = window_for(stream.preface.kind == wire::StreamKind::Events);
        const std::uint64_t limit = stream.consumed + window;
        if (limit > stream.granted && limit - stream.granted >= window / 4) {
            picoquic_open_flow_control(link.cnx, stream.id, limit > stream.received ? limit - stream.received : 0);
            stream.granted = limit;
        }
    }
    link.credit_dirty = false;
}

} // namespace dv::net
