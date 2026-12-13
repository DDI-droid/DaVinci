#include "net_test_support.hpp"

#include <string>

using namespace net_test;

namespace {

// Channel c sits in slot c - 1 as its first instance in epoch 1, the way a fresh sender numbers its channels.
RecordFragment fragment(RecordId id, TransferAttempt attempt, std::uint64_t offset, std::uint64_t length, std::uint64_t size,
                        ChannelId channel = 1, TrafficKind traffic = TrafficKind::Stream) {
    RecordFragment result;
    result.epoch = 1;
    result.id = id;
    result.attempt = attempt;
    result.traffic = traffic;
    result.channel = channel;
    result.record_offset = offset;
    result.record_size = size;
    result.first = offset == 0;
    result.last = offset + length == size;
    if (traffic != TrafficKind::Event) {
        result.channel_slot = static_cast<std::uint32_t>(channel - 1);
        result.channel_instance = 1;
    }
    if (length) {
        auto storage = std::make_shared<std::vector<std::byte>>(length);
        for (std::uint64_t i = 0; i < length; ++i) (*storage)[i] = pattern(offset + i, channel);
        std::shared_ptr<const void> owner = storage;
        result.payload = std::make_shared<const Buffer>(std::move(owner), std::span<const std::byte>(storage->data(), storage->size()));
    }
    return result;
}

RecordFragment on_slot(RecordFragment source, std::uint32_t slot, ChannelInstance instance) {
    source.channel_slot = slot;
    source.channel_instance = instance;
    return source;
}

RecordFragment void_marker(RecordId id, ChannelId channel = 1, TrafficKind traffic = TrafficKind::Stream) {
    RecordFragment marker;
    marker.epoch = 1;
    marker.id = id;
    marker.traffic = traffic;
    marker.channel = channel;
    marker.last = true;
    marker.voided = true;
    if (traffic != TrafficKind::Event) {
        marker.channel_slot = static_cast<std::uint32_t>(channel - 1);
        marker.channel_instance = 1;
    }
    return marker;
}

RecordFragment with_epoch(RecordFragment source, LinkEpoch epoch) {
    source.epoch = epoch;
    return source;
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

TEST_CASE("fragments of a record whose start never arrived make one report and disturb no other record") {
    Reassembler reassembler(reassembly_limits());
    Collector sink;
    reassembler.accept(fragment(2, 0, 0, 4, 8, 2), sink);
    reassembler.accept(fragment(3, 0, 0, 4, 8, 3), sink);
    for (std::uint64_t offset = 1; offset < 4096; ++offset) reassembler.accept(fragment(1, 0, offset, 1, 8192, 1), sink);
    CHECK(reassembler.stats().orphans == 4095);
    REQUIRE(sink.cancelled.size() == 1);
    CHECK(sink.cancelled[0].reason == AbortReason::Orphan);
    CHECK(sink.cancelled[0].id == 1);
    CHECK(reassembler.stats().repeats == 4094);
    reassembler.accept(fragment(2, 0, 4, 4, 8, 2), sink);
    reassembler.accept(fragment(3, 0, 4, 4, 8, 3), sink);
    CHECK(sink.done.size() == 2);
    CHECK(sink.corrupt == 0);
}

TEST_CASE("an abort is reported once however many fragments of the record follow") {
    Reassembler reassembler(reassembly_limits());
    Collector sink;
    reassembler.accept(fragment(7, 0, 0, 4, 24), sink);
    reassembler.accept(fragment(7, 0, 12, 4, 24), sink);
    reassembler.accept(fragment(7, 0, 16, 4, 24), sink);
    reassembler.accept(fragment(7, 0, 20, 4, 24), sink);
    REQUIRE(sink.cancelled.size() == 1);
    CHECK(sink.cancelled[0].reason == AbortReason::Gap);
    CHECK(reassembler.stats().orphans == 2);
    CHECK(reassembler.stats().repeats == 2);
}

TEST_CASE("the memory of reported records is bounded to the most recent ones") {
    Reassembler reassembler(reassembly_limits());
    CHECK(reassembler.report_window() == Reassembler::kMinReports);
    Collector sink;
    for (RecordId id = 1; id <= 70; ++id) {
        reassembler.accept(fragment(id, 0, 0, 4, 12), sink);
        reassembler.accept(fragment(id, 0, 8, 4, 12), sink);
    }
    CHECK(sink.cancelled.size() == 70);
    reassembler.accept(fragment(70, 0, 4, 4, 12), sink);
    CHECK(sink.cancelled.size() == 70);
    reassembler.accept(fragment(1, 0, 4, 4, 12), sink);
    CHECK(sink.cancelled.size() == 71);
}

TEST_CASE("the memory of reported records grows with the table and holds every interleaved refused record") {
    ReassemblyLimits limits = reassembly_limits();
    limits.channels = 40;
    Reassembler reassembler(limits);
    CHECK(reassembler.report_window() == 80);
    Collector sink;
    for (std::uint64_t offset = 0; offset < 12; offset += 4)
        for (ChannelId channel = 41; channel <= 110; ++channel) reassembler.accept(fragment(channel, 0, offset, 4, 12, channel), sink);
    REQUIRE(sink.cancelled.size() == 70);
    for (const Abort& cancelled : sink.cancelled) CHECK(cancelled.reason == AbortReason::NoRoom);
    CHECK(reassembler.stats().refused == 210);
    CHECK(reassembler.stats().repeats == 140);
    CHECK(sink.done.empty());
}

TEST_CASE("a record that reopens after it was reported is reported again when it is lost again") {
    Reassembler reassembler(reassembly_limits());
    Collector sink;
    reassembler.accept(fragment(7, 0, 0, 4, 12), sink);
    reassembler.accept(fragment(7, 0, 8, 4, 12), sink);
    REQUIRE(sink.cancelled.size() == 1);
    reassembler.accept(fragment(7, 1, 0, 4, 12), sink);
    reassembler.accept(fragment(7, 1, 8, 4, 12), sink);
    REQUIRE(sink.cancelled.size() == 2);
    CHECK(sink.cancelled[1].id == 7);
    CHECK(sink.cancelled[1].reason == AbortReason::Gap);
    reassembler.accept(fragment(7, 1, 4, 4, 12), sink);
    reassembler.accept(fragment(7, 1, 8, 4, 12), sink);
    CHECK(sink.cancelled.size() == 2);
    CHECK(reassembler.stats().repeats == 2);
    CHECK(sink.corrupt == 0);
}

TEST_CASE("an orphan report does not hide the loss of the same record once it reopens") {
    Reassembler reassembler(reassembly_limits());
    Collector sink;
    reassembler.accept(fragment(5, 0, 4, 4, 12), sink);
    REQUIRE(sink.cancelled.size() == 1);
    CHECK(sink.cancelled[0].reason == AbortReason::Orphan);
    reassembler.accept(fragment(5, 1, 0, 4, 12), sink);
    reassembler.accept(fragment(5, 1, 8, 4, 12), sink);
    REQUIRE(sink.cancelled.size() == 2);
    CHECK(sink.cancelled[1].reason == AbortReason::Gap);
    CHECK(sink.corrupt == 0);
}

TEST_CASE("a record that restarts after a reset is reported again when it is lost again") {
    Reassembler reassembler(reassembly_limits());
    Collector sink;
    reassembler.accept(fragment(7, 0, 0, 4, 12), sink);
    reassembler.reset(sink);
    REQUIRE(sink.cancelled.size() == 1);
    CHECK(sink.cancelled[0].reason == AbortReason::Reset);
    reassembler.accept(fragment(7, 1, 0, 4, 12), sink);
    reassembler.accept(fragment(7, 1, 8, 4, 12), sink);
    REQUIRE(sink.cancelled.size() == 2);
    CHECK(sink.cancelled[1].reason == AbortReason::Gap);
    CHECK(sink.corrupt == 0);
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

TEST_CASE("an older record id never opens after a newer one was seen") {
    Reassembler reassembler(reassembly_limits());
    Collector sink;
    reassembler.accept(fragment(7, 0, 0, 4, 12), sink);
    reassembler.accept(fragment(7, 0, 8, 4, 12), sink);
    REQUIRE(sink.cancelled.size() == 1);
    reassembler.accept(fragment(6, 0, 0, 4, 4), sink);
    CHECK(sink.done.empty());
    CHECK(reassembler.stats().stale == 1);
    reassembler.accept(fragment(7, 1, 0, 12, 12), sink);
    REQUIRE(sink.done.size() == 1);
    CHECK(sink.done[0].id == 7);
}

TEST_CASE("a new instance of a channel slot replaces the old one and reports what it drops, without touching other slots") {
    ReassemblyLimits limits = reassembly_limits();
    limits.channels = 4;
    Reassembler reassembler(limits);
    Collector sink;
    for (ChannelId channel = 1; channel <= 4; ++channel) reassembler.accept(fragment(1, 0, 0, 4, 8, channel), sink);
    CHECK(sink.cancelled.empty());
    reassembler.accept(on_slot(fragment(2, 0, 0, 4, 4, 9), 0, 2), sink);
    REQUIRE(sink.cancelled.size() == 1);
    CHECK(sink.cancelled[0].reason == AbortReason::Replaced);
    CHECK(sink.cancelled[0].channel == 1);
    CHECK(sink.done.size() == 1);
    for (ChannelId channel = 2; channel <= 4; ++channel) reassembler.accept(fragment(1, 0, 4, 4, 8, channel), sink);
    CHECK(sink.done.size() == 4);
    CHECK(reassembler.tracked_channels() == 4);
    CHECK(sink.corrupt == 0);
}

TEST_CASE("an older channel instance never comes back after a newer one, and each record it drops is reported once") {
    Reassembler reassembler(reassembly_limits());
    Collector sink;
    reassembler.accept(on_slot(fragment(10, 0, 0, 4, 4, 7), 0, 5), sink);
    REQUIRE(sink.done.size() == 1);
    reassembler.accept(on_slot(fragment(3, 0, 0, 4, 4, 7), 0, 4), sink);
    CHECK(sink.done.size() == 1);
    CHECK(reassembler.stats().stale == 1);
    REQUIRE(sink.cancelled.size() == 1);
    CHECK(sink.cancelled[0].reason == AbortReason::StaleInstance);
    CHECK(sink.cancelled[0].id == 3);
    CHECK(sink.cancelled[0].channel == 7);
    reassembler.accept(on_slot(fragment(11, 0, 0, 4, 4, 9), 0, 6), sink);
    CHECK(sink.done.size() == 2);
    reassembler.accept(on_slot(fragment(10, 1, 0, 4, 4, 7), 0, 5), sink);
    CHECK(sink.done.size() == 2);
    CHECK(reassembler.stats().stale == 2);
    REQUIRE(sink.cancelled.size() == 2);
    CHECK(sink.cancelled[1].id == 10);
    reassembler.accept(on_slot(fragment(10, 2, 0, 4, 4, 7), 0, 5), sink);
    CHECK(sink.cancelled.size() == 2);
    CHECK(reassembler.stats().repeats == 1);
    reassembler.accept(on_slot(void_marker(4, 7), 0, 3), sink);
    CHECK(sink.cancelled.size() == 2);
    CHECK(reassembler.stats().stale == 4);
    CHECK(sink.corrupt == 0);
}

TEST_CASE("a table smaller than the sender refuses the records beyond it loudly, once each") {
    ReassemblyLimits limits = reassembly_limits();
    limits.channels = 2;
    Reassembler reassembler(limits);
    Collector sink;
    const QueueLimits sender = ::net_test::limits();
    CHECK(sender_channel_slots(sender) == 8);
    CHECK_FALSE(reassembly_covers(limits, sender));
    CHECK(reassembly_covers(reassembly_limits(), sender));
    reassembler.accept(fragment(1, 0, 0, 4, 8, 1), sink);
    reassembler.accept(fragment(1, 0, 0, 4, 8, 2), sink);
    reassembler.accept(fragment(1, 0, 0, 4, 8, 3), sink);
    reassembler.accept(fragment(1, 0, 4, 4, 8, 3), sink);
    reassembler.accept(fragment(1, 0, 4, 4, 8, 1), sink);
    reassembler.accept(fragment(1, 0, 4, 4, 8, 2), sink);
    CHECK(sink.done.size() == 2);
    REQUIRE(sink.cancelled.size() == 1);
    CHECK(sink.cancelled[0].reason == AbortReason::NoRoom);
    CHECK(sink.cancelled[0].channel == 3);
    CHECK(reassembler.stats().refused == 2);
    CHECK(reassembler.stats().repeats == 1);
}

TEST_CASE("a delivered event is never forgotten while state channels churn") {
    ReassemblyLimits limits = reassembly_limits();
    limits.channels = 2;
    Reassembler reassembler(limits);
    Collector sink;
    reassembler.accept(fragment(1, 0, 0, 4, 4, 1, TrafficKind::Event), sink);
    for (std::uint32_t round = 0; round < 4; ++round)
        reassembler.accept(on_slot(fragment(round + 1, 0, 0, 4, 4, 5 + round, TrafficKind::State), round % 2, round + 1), sink);
    CHECK(sink.done.size() == 5);
    reassembler.accept(fragment(1, 3, 0, 4, 4, 1, TrafficKind::Event), sink);
    CHECK(sink.done.size() == 5);
    CHECK(reassembler.stats().duplicates == 1);
}

TEST_CASE("events are never refused when open partial records fill the table") {
    ReassemblyLimits limits = reassembly_limits();
    limits.channels = 2;
    Reassembler reassembler(limits);
    Collector sink;
    reassembler.accept(fragment(1, 0, 0, 4, 8, 1, TrafficKind::State), sink);
    reassembler.accept(fragment(1, 0, 0, 4, 8, 2, TrafficKind::State), sink);
    reassembler.accept(fragment(1, 0, 0, 4, 4, 1, TrafficKind::Event), sink);
    CHECK(sink.cancelled.empty());
    REQUIRE(sink.done.size() == 1);
    CHECK(sink.done[0].traffic == TrafficKind::Event);
    reassembler.accept(on_slot(fragment(2, 0, 0, 4, 8, 3, TrafficKind::State), 0, 2), sink);
    REQUIRE(sink.cancelled.size() == 1);
    CHECK(sink.cancelled[0].reason == AbortReason::Replaced);
    reassembler.accept(fragment(2, 0, 0, 4, 4, 9, TrafficKind::Event), sink);
    CHECK(sink.done.size() == 2);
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
    CHECK(reassembler.tracked_channels() == 0);
}

TEST_CASE("a void marker voids the open record and later fragments of it are dropped quietly") {
    Reassembler reassembler(reassembly_limits());
    Collector sink;
    reassembler.accept(fragment(3, 0, 0, 4, 12), sink);
    reassembler.accept(void_marker(3), sink);
    REQUIRE(sink.cancelled.size() == 1);
    CHECK(sink.cancelled[0].reason == AbortReason::Voided);
    CHECK(sink.cancelled[0].id == 3);
    reassembler.accept(fragment(3, 1, 4, 4, 12), sink);
    CHECK(sink.cancelled.size() == 1);
    CHECK(reassembler.stats().duplicates == 1);
    reassembler.accept(fragment(4, 0, 0, 4, 4), sink);
    REQUIRE(sink.done.size() == 1);
    CHECK(sink.done[0].id == 4);
    CHECK(reassembler.stats().voids == 1);
    CHECK(reassembler.held_bytes() == 0);
}

TEST_CASE("a void marker for an event is honoured and one for a record never seen is harmless") {
    Reassembler reassembler(reassembly_limits());
    Collector sink;
    reassembler.accept(void_marker(7, 4, TrafficKind::State), sink);
    CHECK(reassembler.stats().voids == 1);
    CHECK(sink.cancelled.empty());
    reassembler.accept(fragment(5, 0, 0, 4, 8, 1, TrafficKind::Event), sink);
    reassembler.accept(void_marker(5, 1, TrafficKind::Event), sink);
    REQUIRE(sink.cancelled.size() == 1);
    CHECK(sink.cancelled[0].traffic == TrafficKind::Event);
    CHECK(sink.cancelled[0].id == 5);
    reassembler.accept(fragment(6, 0, 0, 4, 4, 1, TrafficKind::Event), sink);
    CHECK(sink.done.size() == 1);
}

TEST_CASE("a fragment of a newer link epoch resets the reassembler and reports the old partial records") {
    Reassembler reassembler(reassembly_limits());
    Collector sink;
    reassembler.accept(with_epoch(fragment(1, 0, 0, 4, 4), 1), sink);
    reassembler.accept(with_epoch(fragment(2, 0, 0, 4, 8, 5), 1), sink);
    reassembler.accept(with_epoch(fragment(1, 0, 0, 4, 4), 2), sink);
    CHECK(sink.done.size() == 2);
    CHECK(reassembler.stats().epoch_resets == 1);
    CHECK(reassembler.stats().duplicates == 0);
    CHECK(reassembler.epoch() == 2);
    REQUIRE(sink.cancelled.size() == 1);
    CHECK(sink.cancelled[0].reason == AbortReason::Epoch);
    CHECK(sink.cancelled[0].channel == 5);
}

TEST_CASE("a fragment of an older epoch is reported once per record") {
    Reassembler reassembler(reassembly_limits());
    Collector sink;
    reassembler.accept(with_epoch(fragment(1, 0, 0, 4, 4), 5), sink);
    reassembler.accept(with_epoch(fragment(9, 0, 0, 4, 4, 2), 3), sink);
    REQUIRE(sink.cancelled.size() == 1);
    CHECK(sink.cancelled[0].reason == AbortReason::StaleEpoch);
    CHECK(sink.cancelled[0].id == 9);
    CHECK(sink.cancelled[0].channel == 2);
    reassembler.accept(with_epoch(fragment(9, 0, 0, 4, 4, 2), 3), sink);
    CHECK(sink.cancelled.size() == 1);
    CHECK(reassembler.stats().stale_epoch == 2);
    CHECK(sink.done.size() == 1);
    reassembler.accept(with_epoch(fragment(2, 0, 0, 4, 4), 5), sink);
    REQUIRE(sink.done.size() == 2);
    CHECK(sink.done[1].id == 2);
    CHECK(reassembler.epoch() == 5);
}

TEST_CASE("a fragment with no epoch is rejected like an older one, in any state of the receiver") {
    Reassembler reassembler(reassembly_limits());
    Collector sink;
    reassembler.accept(with_epoch(fragment(1, 0, 0, 4, 4), 0), sink);
    CHECK(sink.done.empty());
    REQUIRE(sink.cancelled.size() == 1);
    CHECK(sink.cancelled[0].reason == AbortReason::StaleEpoch);
    reassembler.accept(with_epoch(fragment(1, 0, 0, 4, 4), 0), sink);
    CHECK(sink.cancelled.size() == 1);
    CHECK(reassembler.stats().stale_epoch == 2);
    CHECK(reassembler.epoch() == 0);
    reassembler.accept(fragment(1, 0, 0, 4, 4), sink);
    CHECK(sink.done.size() == 1);
    reassembler.accept(with_epoch(fragment(2, 0, 0, 4, 4), 0), sink);
    CHECK(sink.done.size() == 1);
    CHECK(sink.cancelled.size() == 2);
    CHECK(reassembler.epoch() == 1);
}

TEST_CASE("a connection start adopts a lower epoch, so a clock stepped back never wedges the link") {
    Reassembler reassembler(reassembly_limits());
    Collector sink;
    reassembler.accept(with_epoch(fragment(1, 0, 0, 4, 4), 100), sink);
    reassembler.accept(with_epoch(fragment(2, 0, 0, 4, 8, 2), 100), sink);
    reassembler.accept(with_epoch(fragment(1, 0, 0, 4, 4), 50), sink);
    CHECK(reassembler.stats().stale_epoch == 1);
    REQUIRE(sink.cancelled.size() == 1);
    CHECK(sink.cancelled[0].reason == AbortReason::StaleEpoch);
    reassembler.begin_link(50, sink);
    CHECK(reassembler.epoch() == 50);
    CHECK(reassembler.stats().epoch_resets == 1);
    REQUIRE(sink.cancelled.size() == 2);
    CHECK(sink.cancelled[1].reason == AbortReason::Epoch);
    CHECK(sink.cancelled[1].channel == 2);
    reassembler.accept(with_epoch(fragment(1, 0, 0, 4, 4), 50), sink);
    reassembler.accept(with_epoch(fragment(2, 0, 0, 4, 4, 2), 50), sink);
    CHECK(sink.done.size() == 3);
    CHECK(sink.corrupt == 0);
}

TEST_CASE("a connection start with the epoch already held keeps the open records, and zero changes nothing") {
    Reassembler reassembler(reassembly_limits());
    Collector sink;
    reassembler.begin_link(7, sink);
    CHECK(reassembler.epoch() == 7);
    CHECK(reassembler.stats().epoch_resets == 0);
    reassembler.accept(with_epoch(fragment(1, 0, 0, 4, 8), 7), sink);
    reassembler.begin_link(7, sink);
    reassembler.begin_link(0, sink);
    CHECK(reassembler.epoch() == 7);
    CHECK(sink.cancelled.empty());
    reassembler.accept(with_epoch(fragment(1, 1, 4, 4, 8), 7), sink);
    REQUIRE(sink.done.size() == 1);
    CHECK(reassembler.stats().epoch_resets == 0);
    CHECK(sink.corrupt == 0);
}

TEST_CASE("held bytes count what a piece really costs and its storage is released with the record") {
    Reassembler reassembler(reassembly_limits());
    Collector sink;
    for (std::uint64_t i = 0; i < 19; ++i) reassembler.accept(fragment(1, 0, i, 1, 20), sink);
    CHECK(reassembler.held_bytes() == 19 * (1 + Reassembler::piece_overhead()));
    CHECK(reassembler.piece_capacity() >= 19);
    reassembler.accept(fragment(1, 0, 19, 1, 20), sink);
    REQUIRE(sink.done.size() == 1);
    CHECK(reassembler.held_bytes() == 0);
    CHECK(reassembler.piece_capacity() == 0);
}

TEST_CASE("reassembly limits are validated and a bad set names its problem") {
    ReassemblyLimits limits = reassembly_limits();
    CHECK(check_reassembly_limits(limits) == ReassemblyProblem::None);
    limits.channels = 0;
    CHECK(check_reassembly_limits(limits) == ReassemblyProblem::Channels);
    limits.channels = (std::size_t(1) << 24) + 1;
    CHECK(check_reassembly_limits(limits) == ReassemblyProblem::Channels);
    limits = reassembly_limits();
    limits.bytes_per_channel = limits.bytes_total + 1;
    CHECK(check_reassembly_limits(limits) == ReassemblyProblem::Bytes);
    CHECK(std::string(reassembly_problem_name(ReassemblyProblem::Channels)) == "channels");
    limits.bytes_per_channel = 0;
    limits.bytes_total = 0;
    CHECK(check_reassembly_limits(limits) == ReassemblyProblem::None);
    const ReassemblyLimits sized = reassembly_limits_for(::net_test::limits(), kMiB, 4 * kMiB);
    CHECK(sized.channels == 8);
    CHECK(reassembly_covers(sized, ::net_test::limits()));
}

TEST_CASE("a record above the piece limit streams its chunks and keeps nothing") {
    const std::uint64_t cost = 10 + Reassembler::piece_overhead();
    ReassemblyLimits limits = reassembly_limits();
    limits.bytes_per_channel = 2 * cost + 5;
    Reassembler reassembler(limits);
    Collector sink;
    reassembler.accept(fragment(1, 0, 0, 10, 40), sink);
    CHECK(reassembler.held_bytes() == cost);
    reassembler.accept(fragment(1, 0, 10, 10, 40), sink);
    CHECK(reassembler.held_bytes() == 2 * cost);
    reassembler.accept(fragment(1, 0, 20, 10, 40), sink);
    CHECK(reassembler.held_bytes() == 0);
    reassembler.accept(fragment(1, 0, 30, 10, 40), sink);
    REQUIRE(sink.done.size() == 1);
    CHECK(sink.done[0].streamed);
    CHECK(sink.chunks == 4);
    CHECK(sink.corrupt == 0);
    CHECK(reassembler.stats().streamed == 1);
}

TEST_CASE("pieces held by all records together are bounded by the total limit") {
    const std::uint64_t cost = 10 + Reassembler::piece_overhead();
    ReassemblyLimits limits = reassembly_limits();
    limits.bytes_per_channel = cost + 5;
    limits.bytes_total = cost + 5;
    Reassembler reassembler(limits);
    Collector sink;
    reassembler.accept(fragment(1, 0, 0, 10, 20, 1), sink);
    CHECK(reassembler.held_bytes() == cost);
    reassembler.accept(fragment(1, 0, 0, 10, 20, 2), sink);
    CHECK(reassembler.held_bytes() == cost);
    reassembler.accept(fragment(1, 0, 10, 10, 20, 2), sink);
    REQUIRE(sink.done.size() == 1);
    CHECK(sink.done[0].streamed);
    reassembler.accept(fragment(1, 0, 10, 10, 20, 1), sink);
    REQUIRE(sink.done.size() == 2);
    CHECK(reassembler.held_bytes() == 0);
    CHECK(sink.corrupt == 0);
}

TEST_CASE("reset reports every open record and forgets the delivered ids") {
    Reassembler reassembler(reassembly_limits());
    Collector sink;
    reassembler.accept(fragment(5, 0, 0, 4, 4), sink);
    reassembler.accept(fragment(1, 0, 0, 4, 4), sink);
    CHECK(sink.done.size() == 1);
    reassembler.accept(fragment(2, 0, 0, 4, 8, 2), sink);
    reassembler.reset(sink);
    REQUIRE(sink.cancelled.size() == 1);
    CHECK(sink.cancelled[0].reason == AbortReason::Reset);
    CHECK(sink.cancelled[0].channel == 2);
    CHECK(reassembler.held_bytes() == 0);
    CHECK(reassembler.tracked_channels() == 0);
    reassembler.accept(fragment(1, 0, 0, 4, 4), sink);
    CHECK(sink.done.size() == 2);
    CHECK(reassembler.tracked_channels() == 1);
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
        CHECK(receiver.reassembler.tracked_channels() <= 4);
    }
    CHECK(receiver.sink.done.size() == sent);
    CHECK(receiver.sink.corrupt == 0);
    CHECK(receiver.sink.cancelled.empty());
}
