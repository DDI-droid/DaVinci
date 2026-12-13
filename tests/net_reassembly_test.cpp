#include "net_test_support.hpp"

using namespace net_test;

namespace {

RecordFragment fragment(RecordId id, TransferAttempt attempt, std::uint64_t offset, std::uint64_t length, std::uint64_t size,
                        ChannelId channel = 1, TrafficKind traffic = TrafficKind::Stream) {
    RecordFragment result;
    result.id = id;
    result.attempt = attempt;
    result.traffic = traffic;
    result.channel = channel;
    result.record_offset = offset;
    result.record_size = size;
    result.first = offset == 0;
    result.last = offset + length == size;
    if (length) {
        auto storage = std::make_shared<std::vector<std::byte>>(length);
        for (std::uint64_t i = 0; i < length; ++i) (*storage)[i] = pattern(offset + i, channel);
        std::shared_ptr<const void> owner = storage;
        result.payload = std::make_shared<const Buffer>(std::move(owner), std::span<const std::byte>(storage->data(), storage->size()));
    }
    return result;
}

} // namespace

TEST_CASE("a record completes once, when every byte has arrived") {
    Reassembler reassembler(reassembly_limits());
    Collector sink;
    reassembler.accept(fragment(1, 0, 0, 4, 10), sink);
    reassembler.accept(fragment(1, 0, 4, 4, 10), sink);
    CHECK(sink.done.empty());
    reassembler.accept(fragment(1, 0, 8, 2, 10), sink);
    REQUIRE(sink.done.size() == 1);
    CHECK(sink.done[0].size == 10);
    CHECK_FALSE(sink.done[0].streamed);
    CHECK(sink.chunks == 3);
    CHECK(sink.corrupt == 0);
    CHECK(reassembler.held_bytes() == 0);
}

TEST_CASE("a record that follows a reconnected one is delivered") {
    Reassembler reassembler(reassembly_limits());
    Collector sink;
    reassembler.accept(fragment(1, 0, 0, 4, 8), sink);
    reassembler.accept(fragment(1, 1, 4, 4, 8), sink);
    reassembler.accept(fragment(2, 0, 0, 4, 4), sink);
    REQUIRE(sink.done.size() == 2);
    CHECK(sink.done[0].id == 1);
    CHECK(sink.done[1].id == 2);
    CHECK(sink.cancelled.empty());
    CHECK(sink.corrupt == 0);
}

TEST_CASE("a completed record that the transport sends again is not delivered twice") {
    Reassembler reassembler(reassembly_limits());
    Collector sink;
    reassembler.accept(fragment(1, 0, 0, 8, 8), sink);
    reassembler.accept(fragment(1, 0, 0, 8, 8), sink);
    reassembler.accept(fragment(1, 3, 0, 8, 8), sink);
    CHECK(sink.done.size() == 1);
    CHECK(reassembler.stats().duplicates == 2);
    reassembler.accept(fragment(1, 4, 0, 4, 8), sink);
    reassembler.accept(fragment(1, 4, 4, 4, 8), sink);
    CHECK(sink.done.size() == 1);
    CHECK(reassembler.stats().duplicates == 4);
    CHECK(sink.chunks == 1);
    CHECK(sink.corrupt == 0);
}

TEST_CASE("a last fragment does not complete a record that is missing bytes") {
    Reassembler reassembler(reassembly_limits());
    Collector sink;
    reassembler.accept(fragment(1, 0, 0, 4, 12), sink);
    reassembler.accept(fragment(1, 0, 8, 4, 12), sink);
    CHECK(sink.done.empty());
    REQUIRE(sink.cancelled.size() == 1);
    CHECK(sink.cancelled[0].reason == AbortReason::Gap);
    CHECK(sink.cancelled[0].id == 1);
    reassembler.accept(fragment(2, 0, 0, 4, 12), sink);
    RecordFragment short_last = fragment(2, 0, 4, 4, 12);
    short_last.last = true;
    reassembler.accept(short_last, sink);
    CHECK(sink.done.empty());
    REQUIRE(sink.cancelled.size() == 2);
    CHECK(sink.cancelled[1].reason == AbortReason::Gap);
    CHECK(reassembler.held_bytes() == 0);
}

TEST_CASE("a newer record id voids the open record") {
    Reassembler reassembler(reassembly_limits());
    Collector sink;
    reassembler.accept(fragment(1, 0, 0, 4, 8), sink);
    reassembler.accept(fragment(2, 0, 0, 4, 4), sink);
    REQUIRE(sink.cancelled.size() == 1);
    CHECK(sink.cancelled[0].id == 1);
    CHECK(sink.cancelled[0].reason == AbortReason::Replaced);
    REQUIRE(sink.done.size() == 1);
    CHECK(sink.done[0].id == 2);
    reassembler.accept(fragment(1, 0, 4, 4, 8), sink);
    CHECK(sink.done.size() == 1);
    CHECK(reassembler.stats().duplicates == 1);
}

TEST_CASE("fragments of an older attempt are dropped once a newer one is seen") {
    Reassembler reassembler(reassembly_limits());
    Collector sink;
    reassembler.accept(fragment(1, 1, 0, 4, 8), sink);
    reassembler.accept(fragment(1, 0, 4, 4, 8), sink);
    CHECK(reassembler.stats().stale == 1);
    CHECK(sink.done.empty());
    reassembler.accept(fragment(1, 1, 4, 4, 8), sink);
    REQUIRE(sink.done.size() == 1);
    CHECK(sink.corrupt == 0);
}

TEST_CASE("a resend that overlaps what was received continues from the first missing byte") {
    Reassembler reassembler(reassembly_limits());
    Collector sink;
    reassembler.accept(fragment(1, 0, 0, 4, 12), sink);
    reassembler.accept(fragment(1, 0, 4, 4, 12), sink);
    reassembler.accept(fragment(1, 1, 0, 12, 12), sink);
    REQUIRE(sink.done.size() == 1);
    CHECK(sink.corrupt == 0);
    CHECK(sink.cancelled.empty());
    CHECK(reassembler.stats().duplicates == 0);
    CHECK(sink.chunks == 3);
}

TEST_CASE("a fragment of a record whose start was never seen is ignored") {
    Reassembler reassembler(reassembly_limits());
    Collector sink;
    reassembler.accept(fragment(1, 0, 4, 4, 8), sink);
    CHECK(reassembler.stats().orphans == 1);
    CHECK(sink.done.empty());
    CHECK(sink.cancelled.empty());
    CHECK(sink.chunks == 0);
}

TEST_CASE("a fragment that disagrees about the record size voids the record") {
    Reassembler reassembler(reassembly_limits());
    Collector sink;
    reassembler.accept(fragment(1, 0, 0, 4, 8), sink);
    reassembler.accept(fragment(1, 0, 4, 4, 12), sink);
    REQUIRE(sink.cancelled.size() == 1);
    CHECK(sink.cancelled[0].reason == AbortReason::Overrun);
    reassembler.accept(fragment(2, 0, 0, 8, 4), sink);
    REQUIRE(sink.cancelled.size() == 2);
    CHECK(sink.cancelled[1].reason == AbortReason::Overrun);
    CHECK(sink.done.empty());
}

TEST_CASE("the channel table is bounded, recycles idle channels and never evicts an open record") {
    ReassemblyLimits limits = reassembly_limits();
    limits.channels = 4;
    Reassembler reassembler(limits);
    Collector sink;
    for (ChannelId channel = 1; channel <= 100; ++channel) {
        reassembler.accept(fragment(1, 0, 0, 4, 4, channel), sink);
        REQUIRE(reassembler.tracked_channels() <= 4);
    }
    CHECK(sink.done.size() == 100);
    CHECK(reassembler.stats().recycled == 96);
    for (ChannelId channel = 101; channel <= 104; ++channel) reassembler.accept(fragment(2, 0, 0, 4, 8, channel), sink);
    reassembler.accept(fragment(2, 0, 0, 4, 8, 105), sink);
    CHECK(reassembler.stats().refused == 1);
    REQUIRE(sink.cancelled.size() == 1);
    CHECK(sink.cancelled[0].reason == AbortReason::NoRoom);
    CHECK(sink.cancelled[0].channel == 105);
    for (ChannelId channel = 101; channel <= 104; ++channel) reassembler.accept(fragment(2, 0, 4, 4, 8, channel), sink);
    CHECK(sink.done.size() == 104);
    CHECK(sink.corrupt == 0);
}

TEST_CASE("events are delivered once however many event channels were used") {
    ReassemblyLimits limits = reassembly_limits();
    limits.channels = 2;
    Reassembler reassembler(limits);
    Collector sink;
    for (ChannelId channel = 1; channel <= 50; ++channel)
        reassembler.accept(fragment(channel, 0, 0, 4, 4, channel, TrafficKind::Event), sink);
    CHECK(sink.done.size() == 50);
    reassembler.accept(fragment(3, 1, 0, 4, 4, 3, TrafficKind::Event), sink);
    CHECK(sink.done.size() == 50);
    CHECK(reassembler.stats().duplicates == 1);
    CHECK(reassembler.stats().recycled == 0);
    CHECK(reassembler.tracked_channels() == 1);
}

TEST_CASE("a record above the piece limit streams its chunks and keeps nothing") {
    ReassemblyLimits limits = reassembly_limits();
    limits.bytes_per_channel = 64;
    Reassembler reassembler(limits);
    Collector sink;
    reassembler.accept(fragment(1, 0, 0, 10, 30), sink);
    CHECK(reassembler.held_bytes() > 0);
    reassembler.accept(fragment(1, 0, 10, 10, 30), sink);
    CHECK(reassembler.held_bytes() == 0);
    reassembler.accept(fragment(1, 0, 20, 10, 30), sink);
    REQUIRE(sink.done.size() == 1);
    CHECK(sink.done[0].streamed);
    CHECK(sink.chunks == 3);
    CHECK(sink.corrupt == 0);
    CHECK(reassembler.stats().streamed == 1);
}

TEST_CASE("pieces held by all records together are bounded by the total limit") {
    ReassemblyLimits limits = reassembly_limits();
    limits.bytes_total = 64;
    Reassembler reassembler(limits);
    Collector sink;
    reassembler.accept(fragment(1, 0, 0, 10, 20, 1), sink);
    const std::uint64_t held = reassembler.held_bytes();
    CHECK(held > 0);
    reassembler.accept(fragment(1, 0, 0, 10, 20, 2), sink);
    CHECK(reassembler.held_bytes() == held);
    reassembler.accept(fragment(1, 0, 10, 10, 20, 2), sink);
    REQUIRE(sink.done.size() == 1);
    CHECK(sink.done[0].streamed);
    reassembler.accept(fragment(1, 0, 10, 10, 20, 1), sink);
    REQUIRE(sink.done.size() == 2);
    CHECK(reassembler.held_bytes() == 0);
    CHECK(sink.corrupt == 0);
}

TEST_CASE("a reset reassembler accepts the ids of a new link epoch") {
    Reassembler reassembler(reassembly_limits());
    Collector sink;
    reassembler.accept(fragment(5, 0, 0, 4, 4), sink);
    reassembler.accept(fragment(1, 0, 0, 4, 4), sink);
    CHECK(sink.done.size() == 1);
    reassembler.reset();
    reassembler.accept(fragment(1, 0, 0, 4, 4), sink);
    CHECK(sink.done.size() == 2);
    CHECK(reassembler.tracked_channels() == 1);
}

TEST_CASE("the loopback hands a many-channel flood to a bounded reassembler without losing a record") {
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
        CHECK(receiver.reassembler.tracked_channels() <= 4);
    }
    CHECK(receiver.sink.done.size() == sent);
    CHECK(receiver.sink.corrupt == 0);
    CHECK(receiver.sink.cancelled.empty());
}
