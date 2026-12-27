// Streams' records skip the step: the network thread hands them to the carrier as they arrive, and takes from it what goes out.
#include <algorithm>
#include <array>

#include "davinci/net/links.hpp"
#include "quic_impl.hpp"

namespace dv::net {

void QuicStack::Impl::carry_streams(StreamCarrier* taker) {
    Lock lock(mutex);
    carrier = taker;
}

void QuicStack::Impl::feed_streams() {
    if (carrier != nullptr) carrier->feed();
}

// False until enough of the record's header is there; one cut short goes to the step's reader, which reports it.
bool QuicStack::Impl::sort_stream(RxStream& stream) {
    if (stream.sorted) return true;
    std::array<std::byte, wire::kMaxFrameHeader> head;
    const std::size_t have = static_cast<std::size_t>(std::min<std::uint64_t>(head.size(), stream.queued));
    copy_front(stream, head.data(), have);
    wire::FrameHeader frame;
    const std::size_t used = wire::get_record_header(head.data(), have, frame);
    if (used == wire::kIncomplete && !stream.fin) return false;
    stream.sorted = true;
    stream.carried = used != wire::kIncomplete && used != wire::kInvalid && frame.traffic == TrafficKind::Stream;
    stream.carried_channel = frame.channel;
    return true;
}

// Each stream that arrived goes on the step's list or, when carrying, to the carrier; the list grows as records end and the next ones come up.
void QuicStack::Impl::sort_arrived(Link& link, bool carrying) {
    std::size_t kept = 0;
    for (std::size_t i = 0; i < link.arrived.size(); ++i) {
        const std::uint64_t id = link.arrived[i];
        const auto found = link.rx_streams.find(id);
        if (found == link.rx_streams.end()) continue;
        RxStream& stream = *found->second;
        if (!sort_stream(stream)) stream.ready = false;
        else if (!stream.carried || carrier == nullptr) link.ready_streams.push_back(id);
        else if (!carrying || !carry_record(link, stream)) link.arrived[kept++] = id;
    }
    link.arrived.resize(kept);
}

// Hands over all there is of the record; false when its consumer has no room for it yet, so its sender keeps the rest.
bool QuicStack::Impl::carry_record(Link& link, RxStream& stream) {
    if (!stream.headed && !stream.reset_pending && !carrier->ready(link.id, stream.carried_channel)) return false;
    std::array<RecordFragment, 16> fragments;
    RxRead read = RxRead::More;
    while (read == RxRead::More) {
        std::size_t produced = 0;
        read = read_stream(link, stream, fragments, produced);
        for (RecordFragment& fragment : std::span(fragments).first(produced)) {
            track_handed_up(link, fragment, fragment.payload ? fragment.payload->size() : 0);
            carrier->arrived(link.id, fragment);
            fragment = RecordFragment{};
        }
    }
    return true;
}

} // namespace dv::net
