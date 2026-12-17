#include "net_test_support.hpp"

#include <string>

using namespace net_test;

namespace {

// Channel c sits in slot c - 1, the way a fresh sender numbers its channels, and events use no slot.
RecordFragment fragment(RecordId id, std::uint64_t offset, std::uint64_t length, std::uint64_t size, ChannelId channel = 1,
                        TrafficKind traffic = TrafficKind::Stream) {
    RecordFragment result;
    result.id = id;
    result.traffic = traffic;
    result.channel = channel;
    result.record_offset = offset;
    result.record_size = size;
    result.first = offset == 0;
    result.last = offset + length == size;
    if (traffic != TrafficKind::Event) result.channel_slot = static_cast<std::uint32_t>(channel - 1);
    if (length) {
        auto storage = std::make_shared<std::vector<std::byte>>(length);
        for (std::uint64_t i = 0; i < length; ++i) (*storage)[i] = pattern(offset + i, channel);
        std::shared_ptr<const void> owner = storage;
        result.payload = std::make_shared<const Buffer>(std::move(owner), std::span<const std::byte>(storage->data(), storage->size()));
    }
    return result;
}

RecordFragment reset_of(RecordId id, ChannelId channel = 1, TrafficKind traffic = TrafficKind::Stream) {
    RecordFragment marker;
    marker.id = id;
    marker.traffic = traffic;
    marker.channel = channel;
    marker.last = true;
    marker.reset = true;
    if (traffic != TrafficKind::Event) marker.channel_slot = static_cast<std::uint32_t>(channel - 1);
    return marker;
}

} // namespace

TEST_CASE("a record completes once, when every byte has arrived") {
    Reassembler reassembler(reassembly_limits());
    Collector sink;
    reassembler.accept(fragment(1, 0, 4, 10), sink);
    reassembler.accept(fragment(1, 4, 4, 10), sink);
    CHECK(sink.done.empty());
    CHECK(reassembler.open_records() == 1);
    reassembler.accept(fragment(1, 8, 2, 10), sink);
    REQUIRE(sink.done.size() == 1);
    CHECK(sink.done[0].size == 10);
    CHECK_FALSE(sink.done[0].streamed);
    CHECK(sink.chunks == 3);
    CHECK(sink.corrupt == 0);
    CHECK(reassembler.held_bytes() == 0);
    CHECK(reassembler.open_records() == 0);
}

TEST_CASE("a record that resumes on a later connection continues at the offset the receiver took") {
    Reassembler reassembler(reassembly_limits());
    Collector sink;
    reassembler.accept(fragment(1, 0, 4, 12), sink);
    reassembler.begin_link(5, sink);
    reassembler.begin_link(5, sink);
    reassembler.accept(fragment(1, 4, 4, 12), sink);
    reassembler.accept(fragment(1, 8, 4, 12), sink);
    REQUIRE(sink.done.size() == 1);
    CHECK(sink.cancelled.empty());
    CHECK(reassembler.stats().rejected == 0);
    CHECK(sink.corrupt == 0);
}

TEST_CASE("a fragment that does not continue the open record breaks it once and is counted") {
    Reassembler reassembler(reassembly_limits());
    Collector sink;
    reassembler.accept(fragment(1, 0, 4, 12), sink);
    reassembler.accept(fragment(1, 8, 4, 12), sink);
    REQUIRE(sink.cancelled.size() == 1);
    CHECK(sink.cancelled[0].reason == AbortReason::Gap);
    CHECK(sink.cancelled[0].id == 1);
    CHECK(reassembler.stats().rejected == 1);
    reassembler.accept(fragment(1, 4, 4, 12), sink);
    reassembler.accept(fragment(1, 8, 4, 12), sink);
    CHECK(sink.cancelled.size() == 1);
    CHECK(reassembler.stats().rejected == 3);
    CHECK(sink.done.empty());
    CHECK(reassembler.open_records() == 0);
    CHECK(reassembler.held_bytes() == 0);
}

TEST_CASE("a last fragment does not complete a record that is missing bytes") {
    Reassembler reassembler(reassembly_limits());
    Collector sink;
    reassembler.accept(fragment(1, 0, 4, 12), sink);
    RecordFragment short_last = fragment(1, 4, 4, 12);
    short_last.last = true;
    reassembler.accept(short_last, sink);
    CHECK(sink.done.empty());
    REQUIRE(sink.cancelled.size() == 1);
    CHECK(sink.cancelled[0].reason == AbortReason::Gap);
    CHECK(reassembler.held_bytes() == 0);
}

TEST_CASE("a fragment that disagrees about the record size aborts the record") {
    Reassembler reassembler(reassembly_limits());
    Collector sink;
    reassembler.accept(fragment(1, 0, 4, 8), sink);
    reassembler.accept(fragment(1, 4, 4, 12), sink);
    REQUIRE(sink.cancelled.size() == 1);
    CHECK(sink.cancelled[0].reason == AbortReason::Overrun);
    reassembler.accept(fragment(2, 0, 8, 4), sink);
    REQUIRE(sink.cancelled.size() == 2);
    CHECK(sink.cancelled[1].reason == AbortReason::Overrun);
    CHECK(sink.done.empty());
}

TEST_CASE("a first fragment replaces the open record of its slot and reports it") {
    Reassembler reassembler(reassembly_limits());
    Collector sink;
    reassembler.accept(fragment(1, 0, 4, 8), sink);
    reassembler.accept(fragment(2, 0, 4, 4), sink);
    REQUIRE(sink.cancelled.size() == 1);
    CHECK(sink.cancelled[0].id == 1);
    CHECK(sink.cancelled[0].reason == AbortReason::Replaced);
    REQUIRE(sink.done.size() == 1);
    CHECK(sink.done[0].id == 2);
    CHECK(reassembler.held_bytes() == 0);
}

TEST_CASE("a record restarted from zero is reported once and then completes") {
    Reassembler reassembler(reassembly_limits());
    Collector sink;
    reassembler.accept(fragment(1, 0, 4, 12), sink);
    reassembler.accept(fragment(1, 4, 4, 12), sink);
    reassembler.accept(fragment(1, 0, 12, 12), sink);
    REQUIRE(sink.cancelled.size() == 1);
    CHECK(sink.cancelled[0].reason == AbortReason::Replaced);
    REQUIRE(sink.done.size() == 1);
    CHECK(sink.chunks == 3);
    CHECK(sink.corrupt == 0);
}

TEST_CASE("a reset aborts the open record of its slot, and one for a record never seen is quiet") {
    Reassembler reassembler(reassembly_limits());
    Collector sink;
    reassembler.accept(fragment(3, 0, 4, 12), sink);
    reassembler.accept(reset_of(3), sink);
    REQUIRE(sink.cancelled.size() == 1);
    CHECK(sink.cancelled[0].reason == AbortReason::Reset);
    CHECK(sink.cancelled[0].id == 3);
    CHECK(reassembler.held_bytes() == 0);
    reassembler.accept(reset_of(4), sink);
    CHECK(sink.cancelled.size() == 1);
    CHECK(reassembler.stats().resets == 2);
    reassembler.accept(fragment(5, 0, 4, 4), sink);
    REQUIRE(sink.done.size() == 1);
    CHECK(sink.done[0].id == 5);
}

TEST_CASE("a reset also clears an older partial record and leaves a newer one alone") {
    Reassembler reassembler(reassembly_limits());
    Collector sink;
    reassembler.accept(fragment(3, 0, 4, 12), sink);
    reassembler.accept(reset_of(5), sink);
    REQUIRE(sink.cancelled.size() == 1);
    CHECK(sink.cancelled[0].id == 3);
    reassembler.accept(fragment(9, 0, 4, 12), sink);
    reassembler.accept(reset_of(7), sink);
    CHECK(sink.cancelled.size() == 1);
    CHECK(reassembler.open_records() == 1);
    reassembler.accept(fragment(9, 4, 8, 12), sink);
    REQUIRE(sink.done.size() == 1);
    CHECK(sink.corrupt == 0);
}

TEST_CASE("channel slots are independent, however their fragments interleave") {
    ReassemblyLimits limits = reassembly_limits();
    limits.channels = 4;
    Reassembler reassembler(limits);
    Collector sink;
    for (ChannelId channel = 1; channel <= 4; ++channel) reassembler.accept(fragment(channel, 0, 4, 8, channel), sink);
    CHECK(reassembler.open_records() == 4);
    for (ChannelId channel = 4; channel >= 1; --channel) reassembler.accept(fragment(channel, 4, 4, 8, channel), sink);
    CHECK(sink.done.size() == 4);
    CHECK(sink.cancelled.empty());
    CHECK(reassembler.open_records() == 0);
    CHECK(sink.corrupt == 0);
}

TEST_CASE("a fragment of a slot beyond the table is counted and delivers nothing") {
    ReassemblyLimits limits = reassembly_limits();
    limits.channels = 2;
    Reassembler reassembler(limits);
    Collector sink;
    reassembler.accept(fragment(1, 0, 4, 4, 3), sink);
    CHECK(reassembler.stats().refused == 1);
    CHECK(sink.done.empty());
    CHECK(sink.cancelled.empty());
    reassembler.accept(fragment(2, 0, 4, 4, 2), sink);
    CHECK(sink.done.size() == 1);
}

TEST_CASE("events have their own entry and never use the table") {
    ReassemblyLimits limits = reassembly_limits();
    limits.channels = 2;
    Reassembler reassembler(limits);
    Collector sink;
    reassembler.accept(fragment(1, 0, 4, 8, 1, TrafficKind::State), sink);
    reassembler.accept(fragment(2, 0, 4, 8, 2, TrafficKind::State), sink);
    reassembler.accept(fragment(3, 0, 4, 4, 5, TrafficKind::Event), sink);
    REQUIRE(sink.done.size() == 1);
    CHECK(sink.done[0].traffic == TrafficKind::Event);
    reassembler.accept(fragment(4, 0, 4, 8, 6, TrafficKind::Event), sink);
    reassembler.accept(fragment(1, 4, 4, 8, 1, TrafficKind::State), sink);
    reassembler.accept(fragment(2, 4, 4, 8, 2, TrafficKind::State), sink);
    reassembler.accept(fragment(4, 4, 4, 8, 6, TrafficKind::Event), sink);
    CHECK(sink.done.size() == 4);
    CHECK(sink.cancelled.empty());
    CHECK(reassembler.open_records() == 0);
    CHECK(reassembler.stats().refused == 0);
    CHECK(sink.corrupt == 0);
}

TEST_CASE("a connection start with the epoch already held keeps the open records and a different one starts a new session") {
    Reassembler reassembler(reassembly_limits());
    Collector sink;
    reassembler.begin_link(7, sink);
    CHECK(reassembler.epoch() == 7);
    CHECK(reassembler.stats().epoch_resets == 0);
    reassembler.accept(fragment(1, 0, 4, 8), sink);
    reassembler.begin_link(7, sink);
    reassembler.begin_link(0, sink);
    CHECK(reassembler.epoch() == 7);
    CHECK(sink.cancelled.empty());
    reassembler.accept(fragment(1, 4, 4, 8), sink);
    REQUIRE(sink.done.size() == 1);
    reassembler.accept(fragment(2, 0, 4, 8, 2), sink);
    reassembler.begin_link(3, sink);
    CHECK(reassembler.epoch() == 3);
    CHECK(reassembler.stats().epoch_resets == 1);
    REQUIRE(sink.cancelled.size() == 1);
    CHECK(sink.cancelled[0].reason == AbortReason::Epoch);
    CHECK(sink.cancelled[0].channel == 2);
    CHECK(reassembler.open_records() == 0);
    reassembler.accept(fragment(1, 0, 4, 4), sink);
    CHECK(sink.done.size() == 2);
    CHECK(sink.corrupt == 0);
}

TEST_CASE("reset reports every open record and forgets the session") {
    Reassembler reassembler(reassembly_limits());
    Collector sink;
    reassembler.begin_link(5, sink);
    reassembler.accept(fragment(1, 0, 4, 4), sink);
    reassembler.accept(fragment(2, 0, 4, 8, 2), sink);
    reassembler.accept(fragment(3, 0, 4, 8, 4, TrafficKind::Event), sink);
    CHECK(reassembler.open_records() == 2);
    reassembler.reset(sink);
    REQUIRE(sink.cancelled.size() == 2);
    for (const Abort& cancelled : sink.cancelled) CHECK(cancelled.reason == AbortReason::Closed);
    CHECK(reassembler.held_bytes() == 0);
    CHECK(reassembler.open_records() == 0);
    CHECK(reassembler.epoch() == 0);
    reassembler.accept(fragment(1, 0, 4, 4), sink);
    CHECK(sink.done.size() == 2);
}

TEST_CASE("held bytes count what a piece really costs and its storage is released with the record") {
    Reassembler reassembler(reassembly_limits());
    Collector sink;
    for (std::uint64_t i = 0; i < 19; ++i) reassembler.accept(fragment(1, i, 1, 20), sink);
    CHECK(reassembler.held_bytes() == 19 * (1 + Reassembler::piece_overhead()));
    CHECK(reassembler.piece_capacity() >= 19);
    reassembler.accept(fragment(1, 19, 1, 20), sink);
    REQUIRE(sink.done.size() == 1);
    CHECK(reassembler.held_bytes() == 0);
    CHECK(reassembler.piece_capacity() == 0);
}

TEST_CASE("reassembly limits are validated and a bad set names its problem") {
    ReassemblyLimits limits = reassembly_limits();
    CHECK(check_reassembly_limits(limits) == ReassemblyProblem::None);
    limits.channels = 0;
    CHECK(check_reassembly_limits(limits) == ReassemblyProblem::Channels);
    limits.channels = kMaxChannelSlots + 1;
    CHECK(check_reassembly_limits(limits) == ReassemblyProblem::Channels);
    limits = reassembly_limits();
    limits.bytes_per_channel = limits.bytes_total + 1;
    CHECK(check_reassembly_limits(limits) == ReassemblyProblem::Bytes);
    CHECK(std::string(reassembly_problem_name(ReassemblyProblem::Channels)) == "channels");
    limits.bytes_per_channel = 0;
    limits.bytes_total = 0;
    CHECK(check_reassembly_limits(limits) == ReassemblyProblem::None);
    const ReassemblyLimits sized = reassembly_limits_for(::net_test::limits(), kMiB, 4 * kMiB);
    CHECK(sized.channels == sender_channel_slots(::net_test::limits()));
    CHECK(sized.channels == 8);
}

TEST_CASE("a record above the piece limit streams its chunks and keeps nothing") {
    const std::uint64_t cost = 10 + Reassembler::piece_overhead();
    ReassemblyLimits limits = reassembly_limits();
    limits.bytes_per_channel = 2 * cost + 5;
    Reassembler reassembler(limits);
    Collector sink;
    reassembler.accept(fragment(1, 0, 10, 40), sink);
    CHECK(reassembler.held_bytes() == cost);
    reassembler.accept(fragment(1, 10, 10, 40), sink);
    CHECK(reassembler.held_bytes() == 2 * cost);
    reassembler.accept(fragment(1, 20, 10, 40), sink);
    CHECK(reassembler.held_bytes() == 0);
    reassembler.accept(fragment(1, 30, 10, 40), sink);
    REQUIRE(sink.done.size() == 1);
    CHECK(sink.done[0].streamed);
    CHECK(sink.chunks == 4);
    CHECK(sink.corrupt == 0);
    CHECK(reassembler.stats().streamed == 1);
}

// A record that can never be held must not hold its pieces until the limit and then let them all go at once, which stalls the reader and the allocator the network thread shares (N1 8-peer stall).
TEST_CASE("a record too large for the piece limit holds nothing from its first chunk") {
    const std::uint64_t cost = 10 + Reassembler::piece_overhead();
    ReassemblyLimits limits = reassembly_limits();
    limits.bytes_per_channel = 2 * cost + 5;
    Reassembler reassembler(limits);
    Collector sink;
    const std::uint64_t size = limits.bytes_per_channel + 10;
    for (std::uint64_t offset = 0; offset < size; offset += 10) {
        reassembler.accept(fragment(1, offset, std::min<std::uint64_t>(10, size - offset), size), sink);
        CHECK(reassembler.held_bytes() == 0);
        CHECK(reassembler.piece_capacity() == 0);
    }
    REQUIRE(sink.done.size() == 1);
    CHECK(sink.done[0].streamed);
    CHECK(sink.done[0].size == size);
    CHECK(sink.corrupt == 0);
    CHECK(reassembler.stats().streamed == 1);
}

TEST_CASE("pieces held by all records together are bounded by the total limit") {
    const std::uint64_t cost = 10 + Reassembler::piece_overhead();
    ReassemblyLimits limits = reassembly_limits();
    limits.bytes_per_channel = cost + 15; // A 20-byte record fits a channel's limit, so it is held from its first chunk and the total is what runs out.
    limits.bytes_total = cost + 15;
    Reassembler reassembler(limits);
    Collector sink;
    reassembler.accept(fragment(1, 0, 10, 20, 1), sink);
    CHECK(reassembler.held_bytes() == cost);
    reassembler.accept(fragment(2, 0, 10, 20, 2), sink);
    CHECK(reassembler.held_bytes() == cost);
    reassembler.accept(fragment(2, 10, 10, 20, 2), sink);
    REQUIRE(sink.done.size() == 1);
    CHECK(sink.done[0].streamed);
    reassembler.accept(fragment(1, 10, 10, 20, 1), sink);
    REQUIRE(sink.done.size() == 2);
    CHECK(reassembler.held_bytes() == 0);
    CHECK(sink.corrupt == 0);
}

TEST_CASE("one channel slot carries two hundred different channels in turn without losing a record") {
    QueueLimits q = limits();
    q.data.records_per_link = 8;
    q.data.channels_per_kind = 8;
    Loopback stack(q, kPeerKey);
    open_link(stack);
    ReassemblyLimits small = reassembly_limits();
    small.channels = 4;
    Receiver receiver(small);
    std::size_t sent = 0;
    for (ChannelId channel = 1; channel <= 200; ++channel) {
        REQUIRE(send_one(stack, ordered(TrafficKind::State, channel, kKiB)).code == SendCode::Accepted);
        ++sent;
        pump_all(stack, receiver);
        CHECK(receiver.reassembler.open_records() == 0);
    }
    CHECK(receiver.sink.done.size() == sent);
    CHECK(receiver.sink.corrupt == 0);
    CHECK(receiver.sink.cancelled.empty());
    CHECK(receiver.reassembler.stats().refused == 0);
}
