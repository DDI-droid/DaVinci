#include "net_test_support.hpp"

#include <bit>
#include <set>
#include <string>

using namespace net_test;

namespace {

BufferHandle resident_buffer(std::size_t size, ChannelId seed) {
    auto storage = std::make_shared<std::vector<std::byte>>(size);
    for (std::size_t i = 0; i < size; ++i) (*storage)[i] = pattern(i, seed);
    std::shared_ptr<const void> owner = storage;
    return std::make_shared<const Buffer>(std::move(owner), std::span<const std::byte>(storage->data(), storage->size()));
}

Record resident(TrafficKind traffic, ChannelId channel, std::size_t size) {
    Record record;
    record.traffic = traffic;
    record.channel = channel;
    record.source = std::make_shared<ResidentSource>(resident_buffer(size, channel));
    return record;
}

// Serves the first unit of a record, then fails every later read.
class FailAfterFirstSource final : public RecordSource {
public:
    explicit FailAfterFirstSource(ChannelId seed) : seed_(seed) {}

    std::uint64_t size() const noexcept override { return 8 * kKiB; }

    BufferHandle read_chunk(std::uint64_t offset, std::size_t max_bytes) const override {
        if (offset != 0) return {};
        return PatternSource(size(), seed_).read_chunk(0, max_bytes);
    }

private:
    ChannelId seed_;
};

Record failing(TrafficKind traffic, ChannelId channel) {
    Record record;
    record.traffic = traffic;
    record.channel = channel;
    record.source = std::make_shared<FailAfterFirstSource>(channel);
    return record;
}

// A clock a test sets by hand, including backwards.
std::uint64_t g_clock = 0;
std::uint64_t test_clock() { return g_clock; }

// Shared totals two links can exhaust exactly, so a leaked unit changes what the next links may take.
QueueLimits pristine_limits() {
    QueueLimits q = limits();
    q.data.records_total = 10;
    q.data.bytes_per_channel = 2 * kUnit;
    q.data.bytes_per_link = 4 * kUnit;
    q.data.bytes_total = 4 * kUnit;
    q.data.chunk_bytes_total = 10 * kUnit;
    q.events.records_total = 10;
    q.events.bytes_per_link = 8 * kUnit;
    q.events.bytes_total = 10 * kUnit;
    q.events.chunk_bytes_per_link = 8 * kUnit;
    q.events.chunk_bytes_total = 10 * kUnit;
    return q;
}

void drain_link(Loopback& stack, LinkId link) {
    std::array<RecordFragment, 8> buffer;
    while (true) {
        const PumpResult result = stack.pump(link);
        const ReceiveResult received = stack.receive(link, buffer);
        for (std::size_t i = 0; i < received.fragments; ++i) buffer[i] = {};
        if (!result.fragments && !received.fragments && !received.discarded_fragments) return;
    }
}

// Fills the shared pools of two links to their exact limits, then abandons both links.
void expect_pools_pristine(Loopback& stack) {
    open_link(stack, kLink);
    open_link(stack, kOtherLink);
    for (ChannelId channel : {1, 1, 1, 1, 2, 2, 2, 2}) CHECK(send_one(stack, ordered(TrafficKind::State, channel, 0), kLink).code == SendCode::Accepted);
    CHECK(send_one(stack, ordered(TrafficKind::State, 3, 0), kLink).reason == RefusalReason::RecordSlots);
    CHECK(send_one(stack, ordered(TrafficKind::State, 1, 0), kOtherLink).code == SendCode::Accepted);
    CHECK(send_one(stack, ordered(TrafficKind::State, 1, 0), kOtherLink).code == SendCode::Accepted);
    CHECK(send_one(stack, ordered(TrafficKind::State, 1, 0), kOtherLink).reason == RefusalReason::RecordSlotsTotal);
    drain_link(stack, kLink);
    drain_link(stack, kOtherLink);
    for (std::size_t i = 0; i < 8; ++i) CHECK(send_one(stack, ordered(TrafficKind::Event, 1, 0), kLink).code == SendCode::Accepted);
    CHECK(send_one(stack, ordered(TrafficKind::Event, 1, 0), kLink).reason == RefusalReason::RecordSlots);
    CHECK(send_one(stack, ordered(TrafficKind::Event, 1, 0), kOtherLink).code == SendCode::Accepted);
    CHECK(send_one(stack, ordered(TrafficKind::Event, 1, 0), kOtherLink).code == SendCode::Accepted);
    CHECK(send_one(stack, ordered(TrafficKind::Event, 1, 0), kOtherLink).reason == RefusalReason::RecordSlotsTotal);
    drain_link(stack, kLink);
    drain_link(stack, kOtherLink);

    CHECK(send_one(stack, ordered(TrafficKind::Stream, 1, kMiB), kLink).code == SendCode::Accepted);
    CHECK(send_one(stack, ordered(TrafficKind::Stream, 1, kMiB), kLink).code == SendCode::Accepted);
    CHECK(send_one(stack, ordered(TrafficKind::Stream, 2, kMiB), kLink).code == SendCode::Accepted);
    CHECK(send_one(stack, ordered(TrafficKind::Stream, 2, kMiB), kLink).reason == RefusalReason::BytesTotal);
    CHECK(send_one(stack, ordered(TrafficKind::Stream, 1, kMiB), kOtherLink).code == SendCode::Accepted);
    CHECK(send_one(stack, ordered(TrafficKind::Stream, 1, kMiB), kOtherLink).reason == RefusalReason::BytesTotal);
    for (std::size_t i = 0; i < 7; ++i) CHECK(send_one(stack, ordered(TrafficKind::Event, 1, kUnit), kLink).code == SendCode::Accepted);
    CHECK(send_one(stack, ordered(TrafficKind::Event, 1, kUnit), kLink).reason == RefusalReason::BytesTotal);
    for (std::size_t i = 0; i < 3; ++i) CHECK(send_one(stack, ordered(TrafficKind::Event, 1, kUnit), kOtherLink).code == SendCode::Accepted);
    CHECK(send_one(stack, ordered(TrafficKind::Event, 1, kUnit), kOtherLink).code == SendCode::Backpressured);
    const LoopbackStats first_before = stack.stats(kLink);
    const LoopbackStats second_before = stack.stats(kOtherLink);
    for (std::size_t i = 0; i < 40; ++i) stack.pump(kLink);
    for (std::size_t i = 0; i < 40; ++i) stack.pump(kOtherLink);
    CHECK(stack.stats(kLink).data_units - first_before.data_units == 7);
    CHECK(stack.stats(kLink).event_units - first_before.event_units == 7);
    CHECK(stack.stats(kOtherLink).data_units - second_before.data_units == 3);
    CHECK(stack.stats(kOtherLink).event_units - second_before.event_units == 3);
    CHECK(stack.apply({LinkIntentKind::Abandon, kLink, {}}) == IntentResult::Accepted);
    CHECK(stack.apply({LinkIntentKind::Abandon, kOtherLink, {}}) == IntentResult::Accepted);
    std::array<LinkStatus, 8> statuses;
    while (stack.poll_status(statuses)) {
    }
}

} // namespace

TEST_CASE("each traffic kind arrives once and in order per channel") {
    Loopback stack(limits(), kPeerKey);
    open_link(stack);
    Receiver receiver;
    for (std::size_t i = 0; i < 3; ++i) REQUIRE(send_one(stack, ordered(TrafficKind::State, 1, 3 * kKiB + i * kKiB)).code == SendCode::Accepted);
    REQUIRE(send_one(stack, ordered(TrafficKind::Event, 2, 16)).code == SendCode::Accepted);
    REQUIRE(send_one(stack, ordered(TrafficKind::Stream, 3, 20 * kKiB)).code == SendCode::Accepted);
    REQUIRE(send_one(stack, ordered(TrafficKind::State, 4, 0)).code == SendCode::Accepted);
    pump_all(stack, receiver);
    REQUIRE(receiver.sink.done.size() == 6);
    CHECK(receiver.sink.corrupt == 0);
    CHECK(receiver.sink.cancelled.empty());
    std::vector<RecordId> channel_one;
    for (const Completion& done : receiver.sink.done)
        if (done.channel == 1) channel_one.push_back(done.id);
    CHECK(channel_one == std::vector<RecordId>{1, 2, 3});
}

TEST_CASE("an idle link is not blocked and a send reports the ids it assigned") {
    Loopback stack(limits(), kPeerKey);
    open_link(stack);
    const PumpResult idle = stack.pump(kLink);
    CHECK(idle.fragments == 0);
    CHECK_FALSE(idle.blocked);
    const std::array<Record, 3> batch{ordered(TrafficKind::State, 1, kKiB), ordered(TrafficKind::State, 2, kKiB),
                                      ordered(TrafficKind::State, 3, kKiB)};
    const SendResult sent = stack.send(kLink, batch);
    CHECK(sent.code == SendCode::Accepted);
    CHECK(sent.accepted_records == 3);
    CHECK(sent.first_id == 1);
    CHECK(send_one(stack, ordered(TrafficKind::State, 4, kKiB)).first_id == 4);
}

TEST_CASE("a record larger than the window and the queue limits arrives whole inside the byte bounds") {
    QueueLimits q = limits();
    q.data.bytes_per_channel = kUnit;
    q.data.bytes_per_link = kUnit;
    q.data.bytes_total = 4 * kUnit;
    q.data.chunk_bytes_per_link = 2 * kUnit;
    q.data.chunk_bytes_total = 8 * kUnit;
    Loopback stack(q, kPeerKey);
    open_link(stack);
    Receiver receiver;
    REQUIRE(send_one(stack, ordered(TrafficKind::Stream, 1, kMiB)).code == SendCode::Accepted);
    CHECK(stack.pump(kLink).fragments == 1);
    CHECK(stack.pump(kLink).fragments == 1);
    const PumpResult full = stack.pump(kLink);
    CHECK(full.fragments == 0);
    CHECK(full.blocked);
    CHECK(stack.stats(kLink).peak_chunk_bytes == 2 * kUnit);
    receiver.drain(stack);
    pump_all(stack, receiver);
    REQUIRE(receiver.sink.done.size() == 1);
    CHECK(receiver.sink.done[0].size == kMiB);
    CHECK(receiver.sink.corrupt == 0);
    CHECK(stack.stats(kLink).peak_chunk_bytes == 2 * kUnit);
    CHECK(stack.stats(kLink).peak_record_bytes == kUnit);
}

TEST_CASE("an event overtakes a big record at the next send unit") {
    Loopback stack(limits(), kPeerKey);
    open_link(stack);
    Receiver receiver;
    REQUIRE(send_one(stack, ordered(TrafficKind::Stream, 2, 4 * kMiB)).code == SendCode::Accepted);
    pump_units(stack, receiver, 3);
    REQUIRE(send_one(stack, ordered(TrafficKind::Event, 1, 16)).code == SendCode::Accepted);
    pump_units(stack, receiver, 1);
    REQUIRE(receiver.sink.done.size() == 1);
    CHECK(receiver.sink.done[0].traffic == TrafficKind::Event);
    pump_all(stack, receiver);
    REQUIRE(receiver.sink.done.size() == 2);
    CHECK(receiver.sink.done[1].traffic == TrafficKind::Stream);
    CHECK(receiver.sink.corrupt == 0);
}

TEST_CASE("every event sent during a big record arrives before the record finishes") {
    Loopback stack(limits(), kPeerKey);
    open_link(stack);
    Receiver receiver;
    REQUIRE(send_one(stack, ordered(TrafficKind::Stream, 2, 8 * kMiB)).code == SendCode::Accepted);
    std::size_t sent = 0;
    for (std::size_t unit = 0; unit < 4000 && receiver.sink.done.size() < 9; ++unit) {
        if (unit % 200 == 7 && sent < 8) {
            REQUIRE(send_one(stack, ordered(TrafficKind::Event, 1, 16)).code == SendCode::Accepted);
            ++sent;
        }
        pump_units(stack, receiver, 1);
    }
    REQUIRE(receiver.sink.done.size() == 9);
    for (std::size_t i = 0; i < 8; ++i) CHECK(receiver.sink.done[i].traffic == TrafficKind::Event);
    CHECK(receiver.sink.done[8].traffic == TrafficKind::Stream);
    CHECK(receiver.sink.corrupt == 0);
}

TEST_CASE("events keep flowing when the data ring is full and nobody receives") {
    Loopback stack(limits(), kPeerKey);
    open_link(stack);
    Receiver receiver;
    REQUIRE(send_one(stack, ordered(TrafficKind::Stream, 2, 4 * kMiB)).code == SendCode::Accepted);
    for (std::size_t i = 0; i < 8; ++i) REQUIRE(stack.pump(kLink).fragments == 1);
    const PumpResult full = stack.pump(kLink);
    CHECK(full.blocked);
    CHECK(full.fragments == 0);
    for (std::size_t i = 0; i < 5; ++i) REQUIRE(send_one(stack, ordered(TrafficKind::Event, 1, 16)).code == SendCode::Accepted);
    for (std::size_t i = 0; i < 5; ++i) {
        const PumpResult sent = stack.pump(kLink);
        CHECK(sent.fragments == 1);
        CHECK_FALSE(sent.blocked);
    }
    CHECK(stack.stats(kLink).event_units == 5);
    receiver.drain(stack);
    REQUIRE(receiver.sink.done.size() == 5);
    for (const Completion& done : receiver.sink.done) CHECK(done.traffic == TrafficKind::Event);
    CHECK(receiver.sink.corrupt == 0);
}

TEST_CASE("data keeps flowing when the event ring is full and nobody receives") {
    QueueLimits q = limits();
    q.events.chunks_per_link = 4;
    q.max_events_per_round = 8;
    Loopback stack(q, kPeerKey);
    open_link(stack);
    Receiver receiver;
    REQUIRE(send_one(stack, ordered(TrafficKind::Stream, 2, 4 * kMiB)).code == SendCode::Accepted);
    for (std::size_t i = 0; i < 6; ++i) REQUIRE(send_one(stack, ordered(TrafficKind::Event, 1, 16)).code == SendCode::Accepted);
    for (std::size_t i = 0; i < 4; ++i) REQUIRE(stack.pump(kLink).fragments == 1);
    CHECK(stack.stats(kLink).event_units == 4);
    CHECK(stack.stats(kLink).data_units == 0);
    for (std::size_t i = 0; i < 2; ++i) {
        const PumpResult sent = stack.pump(kLink);
        CHECK(sent.fragments == 1);
        CHECK_FALSE(sent.blocked);
    }
    CHECK(stack.stats(kLink).data_units == 2);
    CHECK(stack.stats(kLink).event_units == 4);
    receiver.drain(stack);
    pump_units(stack, receiver, 10);
    std::size_t events = 0;
    for (const Completion& done : receiver.sink.done)
        if (done.traffic == TrafficKind::Event) ++events;
    CHECK(events == 6);
    CHECK(receiver.sink.corrupt == 0);
}

TEST_CASE("the event ring's byte limit holds back events and nothing else") {
    QueueLimits q = limits();
    q.max_events_per_round = 8;
    q.events.chunk_bytes_per_link = 2 * kUnit;
    q.events.chunk_bytes_total = 8 * kUnit;
    Loopback stack(q, kPeerKey);
    open_link(stack);
    Receiver receiver;
    for (std::size_t i = 0; i < 3; ++i) REQUIRE(send_one(stack, ordered(TrafficKind::Event, 1, kUnit)).code == SendCode::Accepted);
    REQUIRE(send_one(stack, ordered(TrafficKind::Stream, 2, kMiB)).code == SendCode::Accepted);
    CHECK(stack.pump(kLink).fragments == 1);
    CHECK(stack.pump(kLink).fragments == 1);
    CHECK(stack.stats(kLink).event_units == 2);
    const PumpResult third = stack.pump(kLink);
    CHECK(third.fragments == 1);
    CHECK_FALSE(third.blocked);
    CHECK(stack.stats(kLink).event_units == 2);
    CHECK(stack.stats(kLink).data_units == 1);
    receiver.drain(stack);
    stack.pump(kLink);
    CHECK(stack.stats(kLink).event_units == 3);
    receiver.drain(stack);
    std::size_t events = 0;
    for (const Completion& done : receiver.sink.done)
        if (done.traffic == TrafficKind::Event) ++events;
    CHECK(events == 3);
    CHECK(receiver.sink.corrupt == 0);
}

TEST_CASE("a stalled link cannot take the shared chunk total from another link or hold up its events") {
    QueueLimits q = limits();
    q.data.chunk_bytes_total = 10 * kUnit;
    Loopback stack(q, kPeerKey);
    open_link(stack, kLink);
    open_link(stack, kOtherLink);
    REQUIRE(send_one(stack, ordered(TrafficKind::Stream, 1, 4 * kMiB), kLink).code == SendCode::Accepted);
    REQUIRE(send_one(stack, ordered(TrafficKind::Stream, 1, 4 * kMiB), kOtherLink).code == SendCode::Accepted);
    std::size_t stalled_units = 0;
    for (std::size_t i = 0; i < 12; ++i) stalled_units += stack.pump(kLink).fragments;
    CHECK(stalled_units == 7);
    std::size_t other_units = 0;
    for (std::size_t i = 0; i < 12; ++i) other_units += stack.pump(kOtherLink).fragments;
    CHECK(other_units == 3);
    for (std::size_t i = 0; i < 6; ++i) REQUIRE(send_one(stack, ordered(TrafficKind::Event, 9, 16), kOtherLink).code == SendCode::Accepted);
    for (std::size_t i = 0; i < 6; ++i) CHECK(stack.pump(kOtherLink).fragments == 1);
    CHECK(stack.stats(kOtherLink).event_units == 6);
    REQUIRE(send_one(stack, ordered(TrafficKind::Event, 9, 16), kLink).code == SendCode::Accepted);
    CHECK(stack.pump(kLink).fragments == 1);
}

TEST_CASE("a full data reserve never blocks an event") {
    QueueLimits q = limits();
    q.data.records_per_link = 1;
    q.data.records_per_channel = 1;
    Loopback stack(q, kPeerKey);
    open_link(stack);
    Receiver receiver;
    REQUIRE(send_one(stack, ordered(TrafficKind::Stream, 2, 2 * kMiB)).code == SendCode::Accepted);
    const SendResult blocked = send_one(stack, ordered(TrafficKind::Stream, 3, kKiB));
    CHECK(blocked.code == SendCode::Backpressured);
    CHECK(blocked.accepted_records == 0);
    CHECK(blocked.reason == RefusalReason::RecordSlots);
    REQUIRE(send_one(stack, ordered(TrafficKind::Event, 1, 16)).code == SendCode::Accepted);
    pump_units(stack, receiver, 1);
    REQUIRE(receiver.sink.done.size() == 1);
    CHECK(receiver.sink.done[0].traffic == TrafficKind::Event);
    pump_all(stack, receiver);
    CHECK(receiver.sink.done.size() == 2);
}

TEST_CASE("the event reserve is separate and bounded and events cannot be latest-only") {
    QueueLimits q = limits();
    q.events.records_per_link = 1;
    Loopback stack(q, kPeerKey);
    open_link(stack);
    REQUIRE(send_one(stack, ordered(TrafficKind::Event, 1, 16)).code == SendCode::Accepted);
    const SendResult full = send_one(stack, ordered(TrafficKind::Event, 1, 16));
    CHECK(full.code == SendCode::Backpressured);
    CHECK(full.reason == RefusalReason::RecordSlots);
    const SendResult latest_event = send_one(stack, latest(TrafficKind::Event, 1, 5, 16));
    CHECK(latest_event.code == SendCode::InvalidRecord);
    CHECK(latest_event.reason == RefusalReason::EventLatest);
}

TEST_CASE("events are sent in bounded runs when data waits") {
    QueueLimits q = limits();
    q.max_events_per_round = 2;
    Loopback stack(q, kPeerKey);
    open_link(stack);
    REQUIRE(send_one(stack, ordered(TrafficKind::Stream, 1, kMiB)).code == SendCode::Accepted);
    for (std::size_t i = 0; i < 5; ++i) REQUIRE(send_one(stack, ordered(TrafficKind::Event, 2, 16)).code == SendCode::Accepted);
    std::vector<bool> event_unit;
    for (std::size_t i = 0; i < 6; ++i) {
        const LoopbackStats before = stack.stats(kLink);
        stack.pump(kLink);
        event_unit.push_back(stack.stats(kLink).event_units > before.event_units);
    }
    CHECK(event_unit == std::vector<bool>{true, true, false, true, true, false});
}

TEST_CASE("events sent while no data waits do not spend the budget of the next data") {
    Loopback stack(limits(), kPeerKey);
    open_link(stack);
    std::array<RecordFragment, 4> buffer;
    for (std::size_t i = 0; i < 100; ++i) {
        REQUIRE(send_one(stack, ordered(TrafficKind::Event, 1, 16)).code == SendCode::Accepted);
        REQUIRE(stack.pump(kLink).fragments == 1);
        REQUIRE(stack.receive(kLink, buffer).fragments == 1);
        buffer[0] = {};
    }
    REQUIRE(send_one(stack, ordered(TrafficKind::Stream, 2, kMiB)).code == SendCode::Accepted);
    REQUIRE(send_one(stack, ordered(TrafficKind::Event, 1, 16)).code == SendCode::Accepted);
    REQUIRE(send_one(stack, ordered(TrafficKind::Event, 1, 16)).code == SendCode::Accepted);
    stack.pump(kLink);
    stack.pump(kLink);
    CHECK(stack.stats(kLink).event_units == 102);
    CHECK(stack.stats(kLink).data_units == 0);
    stack.pump(kLink);
    CHECK(stack.stats(kLink).data_units == 1);
}

TEST_CASE("receive interleaves events and data at the sender's ratio even with a span of one") {
    Loopback stack(limits(), kPeerKey);
    open_link(stack);
    REQUIRE(send_one(stack, ordered(TrafficKind::Stream, 2, kMiB)).code == SendCode::Accepted);
    for (std::size_t i = 0; i < 6; ++i) REQUIRE(send_one(stack, ordered(TrafficKind::Event, 1, 16)).code == SendCode::Accepted);
    for (std::size_t i = 0; i < 8; ++i) REQUIRE(stack.pump(kLink).fragments == 1);
    std::array<RecordFragment, 1> one;
    std::vector<TrafficKind> order;
    for (std::size_t i = 0; i < 8; ++i) {
        REQUIRE(stack.receive(kLink, one).fragments == 1);
        order.push_back(one[0].traffic);
        one[0] = {};
    }
    const std::vector<TrafficKind> expected{TrafficKind::Event, TrafficKind::Event, TrafficKind::Event, TrafficKind::Event,
                                            TrafficKind::Stream, TrafficKind::Event, TrafficKind::Event, TrafficKind::Stream};
    CHECK(order == expected);
}

TEST_CASE("weights share data units in proportion") {
    Loopback stack(limits(), kPeerKey);
    open_link(stack);
    REQUIRE(send_one(stack, ordered(TrafficKind::Stream, 1, kMiB, 3)).code == SendCode::Accepted);
    REQUIRE(send_one(stack, ordered(TrafficKind::Stream, 2, kMiB, 1)).code == SendCode::Accepted);
    std::uint64_t bytes_heavy = 0;
    std::uint64_t bytes_light = 0;
    std::array<RecordFragment, 4> buffer;
    for (std::size_t i = 0; i < 100; ++i) {
        REQUIRE(stack.pump(kLink).fragments == 1);
        REQUIRE(stack.receive(kLink, buffer).fragments == 1);
        if (buffer[0].channel == 1) bytes_heavy += buffer[0].payload->size();
        else bytes_light += buffer[0].payload->size();
        buffer[0] = {};
    }
    CHECK(bytes_light == 25 * kUnit);
    CHECK(bytes_heavy == 3 * bytes_light);
}

TEST_CASE("empty records cannot monopolise the data lane") {
    Loopback stack(limits(), kPeerKey);
    open_link(stack);
    REQUIRE(send_one(stack, ordered(TrafficKind::Stream, 2, kMiB)).code == SendCode::Accepted);
    std::size_t bulk_units = 0;
    std::array<RecordFragment, 8> buffer;
    for (std::size_t i = 0; i < 700; ++i) {
        send_one(stack, ordered(TrafficKind::State, 1, 0));
        send_one(stack, ordered(TrafficKind::State, 1, 0));
        stack.pump(kLink);
        const ReceiveResult received = stack.receive(kLink, buffer);
        for (std::size_t f = 0; f < received.fragments; ++f) {
            if (buffer[f].channel == 2) ++bulk_units;
            buffer[f] = {};
        }
    }
    CHECK(bulk_units >= 8);
}

TEST_CASE("state and bulk progress under a sustained event flood") {
    Loopback stack(limits(), kPeerKey);
    open_link(stack);
    Receiver receiver;
    REQUIRE(send_one(stack, ordered(TrafficKind::State, 1, 16 * kKiB)).code == SendCode::Accepted);
    REQUIRE(send_one(stack, ordered(TrafficKind::Stream, 2, kMiB)).code == SendCode::Accepted);
    std::size_t refused = 0;
    for (std::size_t i = 0; i < 200; ++i) {
        const SendResult sent = send_one(stack, ordered(TrafficKind::Event, 3, 16));
        if (sent.code == SendCode::Backpressured) ++refused;
        else REQUIRE(sent.code == SendCode::Accepted);
        pump_units(stack, receiver, 1);
    }
    CHECK(refused > 0);
    bool state_done = false;
    for (const Completion& done : receiver.sink.done) state_done = state_done || done.traffic == TrafficKind::State;
    CHECK(state_done);
    CHECK(stack.stats(kLink).data_units >= 30);
    CHECK(stack.stats(kLink).event_units >= 150);
    CHECK(receiver.sink.corrupt == 0);
}

TEST_CASE("one channel cannot take every record slot and a full channel table refuses only its own kind") {
    Loopback stack(limits(), kPeerKey);
    open_link(stack);
    std::array<Record, 6> batch;
    for (Record& record : batch) record = ordered(TrafficKind::State, 1, kKiB);
    const SendResult hog = stack.send(kLink, batch);
    CHECK(hog.code == SendCode::Backpressured);
    CHECK(hog.accepted_records == 4);
    CHECK(hog.reason == RefusalReason::ChannelSlots);
    CHECK(send_one(stack, ordered(TrafficKind::State, 2, kKiB)).code == SendCode::Accepted);

    QueueLimits q = limits();
    q.data.channels_per_kind = 2;
    Loopback tables(q, kPeerKey);
    open_link(tables);
    CHECK(send_one(tables, ordered(TrafficKind::Stream, 10, kKiB)).code == SendCode::Accepted);
    CHECK(send_one(tables, ordered(TrafficKind::Stream, 11, kKiB)).code == SendCode::Accepted);
    const SendResult third = send_one(tables, ordered(TrafficKind::Stream, 12, kKiB));
    CHECK(third.code == SendCode::Backpressured);
    CHECK(third.reason == RefusalReason::ChannelTable);
    CHECK(send_one(tables, ordered(TrafficKind::State, 1, kKiB)).code == SendCode::Accepted);
}

TEST_CASE("a channel keeps one weight while it holds records") {
    Loopback stack(limits(), kPeerKey);
    open_link(stack);
    Receiver receiver;
    REQUIRE(send_one(stack, ordered(TrafficKind::Stream, 1, 8 * kKiB, 1)).code == SendCode::Accepted);
    const SendResult conflict = send_one(stack, ordered(TrafficKind::Stream, 1, 8 * kKiB, 2));
    CHECK(conflict.code == SendCode::Backpressured);
    CHECK(conflict.reason == RefusalReason::ChannelWeight);
    const SendResult zero = send_one(stack, ordered(TrafficKind::Stream, 1, 8 * kKiB, 0));
    CHECK(zero.code == SendCode::InvalidRecord);
    CHECK(zero.reason == RefusalReason::ZeroWeight);
    pump_all(stack, receiver);
    CHECK(send_one(stack, ordered(TrafficKind::Stream, 1, 8 * kKiB, 2)).code == SendCode::Accepted);
}

TEST_CASE("an unsent latest-only record is replaced by the newer generation") {
    Loopback stack(limits(), kPeerKey);
    open_link(stack);
    Receiver receiver;
    REQUIRE(send_one(stack, latest(TrafficKind::Stream, 1, 9, kMiB)).code == SendCode::Accepted);
    const SendResult second = send_one(stack, latest(TrafficKind::Stream, 1, 9, 16 * kKiB));
    CHECK(second.code == SendCode::Accepted);
    CHECK(second.replaced_records == 1);
    CHECK(second.first_id == 2);
    pump_all(stack, receiver);
    REQUIRE(receiver.sink.done.size() == 1);
    CHECK(receiver.sink.done[0].id == 2);
    CHECK(receiver.sink.done[0].size == 16 * kKiB);
}

TEST_CASE("a lost middle fragment is never completed and a newer generation replaces it") {
    Loopback stack(limits(), kPeerKey);
    open_link(stack);
    Receiver receiver;
    REQUIRE(send_one(stack, latest(TrafficKind::Stream, 1, 9, 64 * kKiB)).code == SendCode::Accepted);
    pump_units(stack, receiver, 1);
    REQUIRE(stack.drop_next_fragment(kLink));
    pump_units(stack, receiver, 1);
    pump_units(stack, receiver, 1);
    REQUIRE(receiver.sink.cancelled.size() == 1);
    CHECK(receiver.sink.cancelled[0].reason == AbortReason::Gap);
    REQUIRE(send_one(stack, latest(TrafficKind::Stream, 1, 9, 8 * kKiB)).code == SendCode::Accepted);
    pump_all(stack, receiver);
    REQUIRE(receiver.sink.done.size() == 1);
    CHECK(receiver.sink.done[0].id == 2);
    CHECK(receiver.sink.done[0].size == 8 * kKiB);
    CHECK(receiver.sink.corrupt == 0);
}

TEST_CASE("a newer generation replaces a record whose first units were received") {
    Loopback stack(limits(), kPeerKey);
    open_link(stack);
    Receiver receiver;
    REQUIRE(send_one(stack, latest(TrafficKind::Stream, 1, 9, 64 * kKiB)).code == SendCode::Accepted);
    pump_units(stack, receiver, 2);
    REQUIRE(send_one(stack, latest(TrafficKind::Stream, 1, 9, 8 * kKiB)).code == SendCode::Accepted);
    pump_all(stack, receiver);
    REQUIRE(receiver.sink.done.size() == 1);
    CHECK(receiver.sink.done[0].id == 2);
    REQUIRE(receiver.sink.cancelled.size() == 1);
    CHECK(receiver.sink.cancelled[0].reason == AbortReason::Replaced);
    CHECK(receiver.sink.corrupt == 0);
}

TEST_CASE("units of a replaced record that still sit in the ring are discarded by the stack") {
    Loopback stack(limits(), kPeerKey);
    open_link(stack);
    Receiver receiver;
    REQUIRE(send_one(stack, latest(TrafficKind::Stream, 1, 9, 64 * kKiB)).code == SendCode::Accepted);
    for (std::size_t i = 0; i < 3; ++i) REQUIRE(stack.pump(kLink).fragments == 1);
    REQUIRE(send_one(stack, latest(TrafficKind::Stream, 1, 9, 8 * kKiB)).code == SendCode::Accepted);
    pump_all(stack, receiver);
    CHECK(stack.stats(kLink).discarded_fragments == 3);
    REQUIRE(receiver.sink.done.size() == 1);
    CHECK(receiver.sink.done[0].id == 2);
    CHECK(receiver.sink.cancelled.empty());
    CHECK(receiver.sink.corrupt == 0);
}

TEST_CASE("link loss resumes a partly received record at the offset the receiver took") {
    Loopback stack(limits(), kPeerKey);
    open_link(stack);
    Receiver receiver;
    REQUIRE(send_one(stack, ordered(TrafficKind::Stream, 1, 64 * kKiB)).code == SendCode::Accepted);
    pump_units(stack, receiver, 5);
    stack.pump(kLink);
    stack.pump(kLink);
    CHECK(stack.stats(kLink).payload_bytes_sent == 7 * kUnit);
    reconnect(stack);
    pump_all(stack, receiver);
    REQUIRE(receiver.sink.done.size() == 1);
    CHECK(receiver.sink.done[0].id == 1);
    CHECK(receiver.sink.corrupt == 0);
    CHECK(receiver.sink.cancelled.empty());
    CHECK(stack.stats(kLink).payload_bytes_sent == 18 * kUnit);
    CHECK(receiver.reassembler.stats().duplicates == 0);
}

TEST_CASE("link loss restarts a record from zero when the receiver took nothing of it") {
    Loopback stack(limits(), kPeerKey);
    open_link(stack);
    Receiver receiver;
    REQUIRE(send_one(stack, ordered(TrafficKind::Stream, 1, 64 * kKiB)).code == SendCode::Accepted);
    stack.pump(kLink);
    stack.pump(kLink);
    reconnect(stack);
    std::array<RecordFragment, 1> raw;
    REQUIRE(stack.pump(kLink).fragments == 1);
    REQUIRE(stack.receive(kLink, raw).fragments == 1);
    CHECK(raw[0].record_offset == 0);
    CHECK(raw[0].attempt == 1);
    CHECK(raw[0].id == 1);
    receiver.reassembler.accept(raw[0], receiver.sink);
    pump_all(stack, receiver);
    REQUIRE(receiver.sink.done.size() == 1);
    CHECK(receiver.sink.corrupt == 0);
    CHECK(stack.stats(kLink).payload_bytes_sent == 18 * kUnit);
}

TEST_CASE("a receiver that lost its progress gets the record again and delivers it once") {
    Loopback stack(limits(), kPeerKey);
    open_link(stack);
    Receiver receiver;
    REQUIRE(send_one(stack, ordered(TrafficKind::Stream, 1, 64 * kKiB)).code == SendCode::Accepted);
    pump_units(stack, receiver, 3);
    REQUIRE(stack.forget_progress(kLink));
    reconnect(stack);
    pump_all(stack, receiver);
    REQUIRE(receiver.sink.done.size() == 1);
    CHECK(receiver.sink.corrupt == 0);
    CHECK(receiver.sink.cancelled.empty());
    CHECK(stack.stats(kLink).payload_bytes_sent == 19 * kUnit);
    CHECK(receiver.reassembler.stats().duplicates == 3);
}

TEST_CASE("records sent after a reconnect and after two outages are delivered") {
    Loopback stack(limits(), kPeerKey);
    open_link(stack);
    Receiver receiver;
    REQUIRE(send_one(stack, ordered(TrafficKind::State, 1, 64 * kKiB)).code == SendCode::Accepted);
    pump_units(stack, receiver, 2);
    reconnect(stack);
    pump_all(stack, receiver);
    REQUIRE(send_one(stack, ordered(TrafficKind::State, 1, 8 * kKiB)).code == SendCode::Accepted);
    pump_all(stack, receiver);
    REQUIRE(send_one(stack, ordered(TrafficKind::State, 1, 64 * kKiB)).code == SendCode::Accepted);
    pump_units(stack, receiver, 3);
    reconnect(stack);
    reconnect(stack);
    REQUIRE(send_one(stack, ordered(TrafficKind::State, 1, 8 * kKiB)).code == SendCode::Accepted);
    pump_all(stack, receiver);
    REQUIRE(receiver.sink.done.size() == 4);
    for (std::size_t i = 0; i < 4; ++i) CHECK(receiver.sink.done[i].id == i + 1);
    CHECK(receiver.sink.corrupt == 0);
    CHECK(receiver.sink.cancelled.empty());
}

TEST_CASE("a record longer than the time between outages still completes") {
    Loopback stack(limits(), kPeerKey);
    open_link(stack);
    Receiver receiver;
    REQUIRE(send_one(stack, ordered(TrafficKind::Stream, 1, 256 * kKiB)).code == SendCode::Accepted);
    std::size_t outages = 0;
    while (receiver.sink.done.empty() && outages < 20) {
        pump_units(stack, receiver, 10);
        if (receiver.sink.done.empty()) {
            reconnect(stack);
            ++outages;
        }
    }
    REQUIRE(receiver.sink.done.size() == 1);
    CHECK(outages == 6);
    CHECK(stack.stats(kLink).payload_bytes_sent == 256 * kKiB);
    CHECK(receiver.sink.corrupt == 0);
}

TEST_CASE("admission charges bytes per channel and per link and reports the accepted prefix") {
    QueueLimits q = limits();
    q.data.bytes_per_channel = 2 * kUnit;
    q.data.bytes_per_link = 3 * kUnit;
    Loopback stack(q, kPeerKey);
    open_link(stack);
    const std::array<Record, 3> batch{ordered(TrafficKind::Stream, 1, kMiB), ordered(TrafficKind::Stream, 1, kMiB),
                                      ordered(TrafficKind::Stream, 1, kMiB)};
    const SendResult first = stack.send(kLink, batch);
    CHECK(first.code == SendCode::Backpressured);
    CHECK(first.accepted_records == 2);
    CHECK(first.reason == RefusalReason::BytesChannel);
    CHECK(send_one(stack, ordered(TrafficKind::Stream, 2, kMiB)).code == SendCode::Accepted);
    const SendResult over = send_one(stack, ordered(TrafficKind::Stream, 3, kMiB));
    CHECK(over.code == SendCode::Backpressured);
    CHECK(over.reason == RefusalReason::BytesLink);
    CHECK(stack.stats(kLink).held_record_bytes == 3 * kUnit);
}

TEST_CASE("one link holding its whole shared share leaves the other link its guarantee") {
    QueueLimits q = limits();
    q.data.bytes_per_channel = 2 * kUnit;
    q.data.bytes_per_link = 4 * kUnit;
    q.data.bytes_total = 4 * kUnit;
    Loopback stack(q, kPeerKey);
    open_link(stack, kLink);
    open_link(stack, kOtherLink);
    CHECK(send_one(stack, ordered(TrafficKind::Stream, 1, kMiB), kLink).code == SendCode::Accepted);
    CHECK(send_one(stack, ordered(TrafficKind::Stream, 1, kMiB), kLink).code == SendCode::Accepted);
    CHECK(send_one(stack, ordered(TrafficKind::Stream, 2, kMiB), kLink).code == SendCode::Accepted);
    const SendResult more = send_one(stack, ordered(TrafficKind::Stream, 2, kMiB), kLink);
    CHECK(more.code == SendCode::Backpressured);
    CHECK(more.reason == RefusalReason::BytesTotal);
    CHECK(send_one(stack, ordered(TrafficKind::Stream, 1, kMiB), kOtherLink).code == SendCode::Accepted);
    const SendResult second = send_one(stack, ordered(TrafficKind::Stream, 1, kMiB), kOtherLink);
    CHECK(second.code == SendCode::Backpressured);
    CHECK(second.reason == RefusalReason::BytesTotal);
}

TEST_CASE("random sends, pumps, receives, drops and link flaps leave every shared account at zero") {
    const QueueLimits q = pristine_limits();
    Loopback stack(q, kPeerKey);
    expect_pools_pristine(stack);
    open_link(stack, kLink);
    const auto cap = [&q](std::size_t total, std::size_t per_link) {
        return std::min(per_link, FairPool(total, q.max_links, per_link).largest());
    };
    const std::size_t data_record_cap = cap(q.data.bytes_total, q.data.bytes_per_link);
    const std::size_t event_record_cap = cap(q.events.bytes_total, q.events.bytes_per_link);
    const std::size_t data_chunk_cap = cap(q.data.chunk_bytes_total, q.data.chunk_bytes_per_link);
    const std::size_t event_chunk_cap = cap(q.events.chunk_bytes_total, q.events.chunk_bytes_per_link);
    const std::size_t data_slot_cap = cap(q.data.records_total, q.data.records_per_link);
    const std::size_t event_slot_cap = cap(q.events.records_total, q.events.records_per_link);
    Receiver receiver;
    std::uint64_t seed = 99;
    const auto draw = [&seed](std::uint64_t bound) {
        seed = seed * 6364136223846793005ull + 1442695040888963407ull;
        return (seed >> 33) % bound;
    };
    const std::array<std::uint64_t, 7> sizes{0, 1, 100, kUnit, 5000, 20000, 70000};
    std::array<RecordFragment, 1> one;
    std::array<LinkStatus, 8> statuses;
    for (std::size_t step = 0; step < 6000; ++step) {
        switch (draw(12)) {
        case 0:
        case 1:
        case 2: {
            const ChannelId channel = draw(6) + 1;
            const std::uint64_t size = sizes[draw(sizes.size())];
            const std::uint64_t kind = draw(3);
            Record record;
            if (kind == 0) record = ordered(TrafficKind::Event, channel, size);
            else if (draw(3) == 0) record = latest(kind == 1 ? TrafficKind::State : TrafficKind::Stream, channel, draw(4), size);
            else record = ordered(kind == 1 ? TrafficKind::State : TrafficKind::Stream, channel, size);
            if (kind != 0 && draw(8) == 0) record = failing(kind == 1 ? TrafficKind::State : TrafficKind::Stream, channel);
            record.weight = static_cast<ChannelWeight>(channel % 3 + 1);
            send_one(stack, record);
            break;
        }
        case 3:
        case 4:
        case 5:
        case 6:
            stack.pump(kLink);
            break;
        case 7:
            receiver.drain(stack);
            break;
        case 8:
            receive_records(stack, kLink, one, receiver.reassembler, receiver.sink);
            break;
        case 9:
            if (draw(6) == 0) {
                if (draw(3) == 0) stack.forget_progress(kLink);
                reconnect(stack);
            }
            break;
        case 10:
            if (draw(8) == 0) stack.drop_next_fragment(kLink);
            break;
        default:
            stack.poll_status(statuses);
            break;
        }
        const LoopbackStats now = stack.stats(kLink);
        REQUIRE(now.held_lane_record_bytes[kDataLane] <= data_record_cap);
        REQUIRE(now.held_lane_record_bytes[kEventLane] <= event_record_cap);
        REQUIRE(now.held_lane_chunk_bytes[kDataLane] <= data_chunk_cap);
        REQUIRE(now.held_lane_chunk_bytes[kEventLane] <= event_chunk_cap);
        REQUIRE(now.held_records[kDataLane] <= data_slot_cap);
        REQUIRE(now.held_records[kEventLane] <= event_slot_cap);
    }
    for (std::size_t i = 0; i < 100000; ++i) {
        const PumpResult result = stack.pump(kLink);
        receiver.drain(stack);
        stack.poll_status(statuses);
        const LoopbackStats now = stack.stats(kLink);
        if (!result.fragments && !result.dropped_fragments && now.held_records[kDataLane] + now.held_records[kEventLane] == 0) break;
    }
    receiver.drain(stack);
    while (stack.poll_status(statuses)) {
    }
    const LoopbackStats end = stack.stats(kLink);
    CHECK(receiver.sink.corrupt == 0);
    CHECK(end.held_records[kDataLane] == 0);
    CHECK(end.held_records[kEventLane] == 0);
    CHECK(end.held_lane_record_bytes[kDataLane] == 0);
    CHECK(end.held_lane_record_bytes[kEventLane] == 0);
    CHECK(end.held_chunk_bytes == 0);
    CHECK(stack.apply({LinkIntentKind::Close, kLink, {}}) == IntentResult::Accepted);
    expect_pools_pristine(stack);
}

namespace {

void check_exactly_once(std::uint64_t first_seed) {
    Loopback stack(limits(), kPeerKey);
    open_link(stack);
    Receiver receiver;
    std::uint64_t seed = first_seed;
    const auto draw = [&seed](std::uint64_t bound) {
        seed = seed * 6364136223846793005ull + 1442695040888963407ull;
        return (seed >> 33) % bound;
    };
    const std::array<std::uint64_t, 6> sizes{0, 1, kUnit, 5000, 20000, 70000};
    std::array<RecordFragment, 1> one;
    std::set<RecordId> expected;
    for (std::size_t step = 0; step < 6000; ++step) {
        switch (draw(10)) {
        case 0:
        case 1:
        case 2: {
            const ChannelId channel = draw(6) + 1;
            const std::uint64_t size = sizes[draw(sizes.size())];
            const std::uint64_t kind = draw(3);
            const bool is_latest = kind != 0 && draw(4) == 0;
            Record record;
            if (kind == 0) record = ordered(TrafficKind::Event, channel, size);
            else if (is_latest) record = latest(kind == 1 ? TrafficKind::State : TrafficKind::Stream, channel, draw(3), size);
            else record = ordered(kind == 1 ? TrafficKind::State : TrafficKind::Stream, channel, size);
            record.weight = static_cast<ChannelWeight>(channel % 3 + 1);
            const SendResult sent = send_one(stack, record);
            if (sent.code == SendCode::Accepted && !is_latest) expected.insert(sent.first_id);
            break;
        }
        case 3:
        case 4:
        case 5:
        case 6:
            stack.pump(kLink);
            break;
        case 7:
            receiver.drain(stack);
            break;
        case 8:
            receive_records(stack, kLink, one, receiver.reassembler, receiver.sink);
            break;
        default:
            if (draw(5) == 0) {
                if (draw(2) == 0) stack.forget_progress(kLink);
                reconnect(stack);
            }
            break;
        }
    }
    for (std::size_t i = 0; i < 100000; ++i) {
        const PumpResult result = stack.pump(kLink);
        receiver.drain(stack);
        if (!result.fragments) break;
    }
    receiver.drain(stack);
    std::map<RecordId, std::size_t> delivered;
    for (const Completion& done : receiver.sink.done) ++delivered[done.id];
    std::size_t missing = 0;
    std::size_t repeated = 0;
    for (RecordId id : expected) {
        if (!delivered.count(id)) ++missing;
        else if (delivered[id] != 1) ++repeated;
    }
    std::size_t voided = 0;
    for (const Abort& cancelled : receiver.sink.cancelled)
        if (expected.count(cancelled.id)) ++voided;
    CHECK(expected.size() > 100);
    CHECK(missing == 0);
    CHECK(repeated == 0);
    CHECK(voided == 0);
    CHECK(receiver.sink.corrupt == 0);
}

void check_exactly_once_or_failed(std::uint64_t first_seed) {
    Loopback stack(limits(), kPeerKey);
    open_link(stack);
    Receiver receiver;
    std::uint64_t seed = first_seed;
    const auto draw = [&seed](std::uint64_t bound) {
        seed = seed * 6364136223846793005ull + 1442695040888963407ull;
        return (seed >> 33) % bound;
    };
    const std::array<std::uint64_t, 6> sizes{0, 1, kUnit, 5000, 20000, 70000};
    std::array<RecordFragment, 1> one;
    std::array<LinkStatus, 8> statuses;
    std::set<RecordId> expected;
    std::set<RecordId> failed;
    const auto collect = [&]() {
        while (const std::size_t count = stack.poll_status(statuses))
            for (std::size_t i = 0; i < count; ++i)
                if (statuses[i].kind == LinkStatusKind::RecordFailed) failed.insert(statuses[i].record);
    };
    for (std::size_t step = 0; step < 6000; ++step) {
        switch (draw(12)) {
        case 0:
        case 1:
        case 2: {
            const ChannelId channel = draw(6) + 1;
            const std::uint64_t size = sizes[draw(sizes.size())];
            const std::uint64_t kind = draw(3);
            Record record;
            if (kind == 0) record = ordered(TrafficKind::Event, channel, size);
            else if (draw(5) == 0) record = failing(kind == 1 ? TrafficKind::State : TrafficKind::Stream, channel);
            else record = ordered(kind == 1 ? TrafficKind::State : TrafficKind::Stream, channel, size);
            record.weight = static_cast<ChannelWeight>(channel % 3 + 1);
            const SendResult sent = send_one(stack, record);
            if (sent.code == SendCode::Accepted) expected.insert(sent.first_id);
            break;
        }
        case 3:
        case 4:
        case 5:
        case 6:
            stack.pump(kLink);
            break;
        case 7:
            receiver.drain(stack);
            break;
        case 8:
            receive_records(stack, kLink, one, receiver.reassembler, receiver.sink);
            break;
        case 9:
            collect();
            if (draw(5) == 0) {
                if (draw(2) == 0) stack.forget_progress(kLink);
                REQUIRE(stack.set_link_up(kLink, false));
                REQUIRE(stack.set_link_up(kLink, true));
            }
            break;
        case 10:
            if (draw(6) == 0) stack.drop_next_fragment(kLink);
            break;
        default:
            collect();
            break;
        }
    }
    for (std::size_t i = 0; i < 100000; ++i) {
        const PumpResult result = stack.pump(kLink);
        receiver.drain(stack);
        collect();
        const LoopbackStats now = stack.stats(kLink);
        if (!result.fragments && !result.dropped_fragments && now.held_records[kDataLane] + now.held_records[kEventLane] == 0) break;
    }
    receiver.drain(stack);
    collect();
    std::map<RecordId, std::size_t> delivered;
    for (const Completion& done : receiver.sink.done) ++delivered[done.id];
    std::size_t missing = 0;
    std::size_t repeated = 0;
    std::size_t both = 0;
    for (RecordId id : expected) {
        const std::size_t count = delivered.count(id) ? delivered[id] : 0;
        const bool failure = failed.count(id) != 0;
        if (count > 1) ++repeated;
        else if (count == 1 && failure) ++both;
        else if (count == 0 && !failure) ++missing;
    }
    CHECK(expected.size() > 100);
    CHECK(failed.size() > 5);
    CHECK(missing == 0);
    CHECK(repeated == 0);
    CHECK(both == 0);
    CHECK(receiver.sink.corrupt == 0);
}

} // namespace

TEST_CASE("every accepted ordered record is delivered exactly once through flaps and restarts") {
    for (const std::uint64_t seed : {4242ull, 17ull, 90210ull}) {
        CAPTURE(seed);
        check_exactly_once(seed);
    }
}

TEST_CASE("every ordered record is delivered exactly once or reported failed, through failures, drops, flaps and restarts") {
    for (const std::uint64_t seed : {777ull, 31ull, 65537ull}) {
        CAPTURE(seed);
        check_exactly_once_or_failed(seed);
    }
}

TEST_CASE("abandons, reopened links and a receiver smaller than the sender never corrupt or repeat a record") {
    const QueueLimits q = pristine_limits();
    Loopback stack(q, kPeerKey);
    expect_pools_pristine(stack);
    open_link(stack);
    ReassemblyLimits small = reassembly_limits();
    small.channels = 3;
    Receiver receiver(small);
    std::uint64_t seed = 2024;
    const auto draw = [&seed](std::uint64_t bound) {
        seed = seed * 6364136223846793005ull + 1442695040888963407ull;
        return (seed >> 33) % bound;
    };
    const std::array<std::uint64_t, 6> sizes{0, 1, 100, kUnit, 5000, 20000};
    std::array<RecordFragment, 1> one;
    std::array<LinkStatus, 8> statuses;
    std::size_t segment_start = 0;
    std::size_t abandons = 0;
    std::size_t repeated = 0;
    const auto close_segment = [&]() {
        std::map<RecordId, std::size_t> seen;
        for (std::size_t i = segment_start; i < receiver.sink.done.size(); ++i)
            if (++seen[receiver.sink.done[i].id] > 1) ++repeated;
        segment_start = receiver.sink.done.size();
    };
    for (std::size_t step = 0; step < 6000; ++step) {
        switch (draw(14)) {
        case 0:
        case 1:
        case 2: {
            const ChannelId channel = draw(6) + 1;
            const std::uint64_t size = sizes[draw(sizes.size())];
            const std::uint64_t kind = draw(3);
            Record record;
            if (kind == 0) record = ordered(TrafficKind::Event, channel, size);
            else if (draw(5) == 0) record = failing(kind == 1 ? TrafficKind::State : TrafficKind::Stream, channel);
            else record = ordered(kind == 1 ? TrafficKind::State : TrafficKind::Stream, channel, size);
            record.weight = static_cast<ChannelWeight>(channel % 3 + 1);
            send_one(stack, record);
            break;
        }
        case 3:
        case 4:
        case 5:
        case 6:
            stack.pump(kLink);
            break;
        case 7:
            receiver.drain(stack);
            break;
        case 8:
            receive_records(stack, kLink, one, receiver.reassembler, receiver.sink);
            break;
        case 9:
            if (draw(6) == 0) {
                if (draw(3) == 0) stack.forget_progress(kLink);
                reconnect(stack);
            }
            break;
        case 10:
            if (draw(8) == 0) stack.drop_next_fragment(kLink);
            break;
        case 11:
            if (draw(10) == 0) {
                while (stack.poll_status(statuses)) {
                }
                REQUIRE(stack.apply({LinkIntentKind::Abandon, kLink, {}}) == IntentResult::Accepted);
                close_segment();
                ++abandons;
                if (draw(2) == 0) receiver.reassembler.reset(receiver.sink);
                while (stack.poll_status(statuses)) {
                }
                open_link(stack);
            }
            break;
        default:
            stack.poll_status(statuses);
            break;
        }
    }
    for (std::size_t i = 0; i < 100000; ++i) {
        const PumpResult result = stack.pump(kLink);
        receiver.drain(stack);
        stack.poll_status(statuses);
        const LoopbackStats now = stack.stats(kLink);
        if (!result.fragments && !result.dropped_fragments && now.held_records[kDataLane] + now.held_records[kEventLane] == 0) break;
    }
    receiver.drain(stack);
    while (stack.poll_status(statuses)) {
    }
    close_segment();
    CHECK(abandons > 5);
    CHECK(receiver.sink.done.size() > 50);
    CHECK(receiver.reassembler.stats().refused > 0);
    CHECK(repeated == 0);
    CHECK(receiver.sink.corrupt == 0);
    CHECK(stack.apply({LinkIntentKind::Close, kLink, {}}) == IntentResult::Accepted);
    expect_pools_pristine(stack);
}

TEST_CASE("the record count limit refuses the rest of a batch explicitly") {
    QueueLimits q = limits();
    q.data.records_per_link = 2;
    q.data.records_per_channel = 2;
    Loopback stack(q, kPeerKey);
    open_link(stack);
    Receiver receiver;
    const std::array<Record, 3> batch{ordered(TrafficKind::State, 1, kKiB), ordered(TrafficKind::State, 1, kKiB),
                                      ordered(TrafficKind::State, 1, kKiB)};
    const SendResult first = stack.send(kLink, batch);
    CHECK(first.code == SendCode::Backpressured);
    CHECK(first.accepted_records == 2);
    CHECK(first.reason == RefusalReason::RecordSlots);
    pump_all(stack, receiver);
    CHECK(send_one(stack, batch[2]).code == SendCode::Accepted);
}

TEST_CASE("a source that keeps its whole payload resident is charged for all of it") {
    QueueLimits q = limits();
    q.data.bytes_per_link = 80 * kKiB;
    Loopback stack(q, kPeerKey);
    open_link(stack);
    Receiver receiver;
    const SendResult huge = send_one(stack, resident(TrafficKind::Stream, 1, kMiB));
    CHECK(huge.code == SendCode::InvalidRecord);
    CHECK(huge.reason == RefusalReason::TooLarge);
    CHECK(send_one(stack, resident(TrafficKind::Stream, 1, 32 * kKiB)).code == SendCode::Accepted);
    CHECK(send_one(stack, resident(TrafficKind::Stream, 2, 32 * kKiB)).code == SendCode::Accepted);
    const SendResult third = send_one(stack, resident(TrafficKind::Stream, 3, 32 * kKiB));
    CHECK(third.code == SendCode::Backpressured);
    CHECK(third.reason == RefusalReason::BytesLink);
    CHECK(send_one(stack, ordered(TrafficKind::Stream, 3, kMiB)).code == SendCode::Accepted);
    CHECK(stack.stats(kLink).held_record_bytes == 64 * kKiB + kUnit);
    pump_all(stack, receiver);
    CHECK(receiver.sink.done.size() == 3);
    CHECK(receiver.sink.corrupt == 0);
    CHECK(stack.stats(kLink).held_record_bytes == 0);
}

TEST_CASE("payloads are shared, not copied, from the source to the receiver") {
    Loopback stack(limits(), kPeerKey);
    open_link(stack);
    auto issued = std::make_shared<std::vector<BufferHandle>>();
    Record record;
    record.traffic = TrafficKind::Stream;
    record.channel = 1;
    record.source = std::make_shared<PatternSource>(256 * kKiB, 1, issued);
    REQUIRE(send_one(stack, record).code == SendCode::Accepted);
    std::size_t index = 0;
    std::array<RecordFragment, 1> buffer;
    while (stack.pump(kLink).fragments) {
        REQUIRE(stack.receive(kLink, buffer).fragments == 1);
        REQUIRE(index < issued->size());
        CHECK(buffer[0].payload == (*issued)[index]);
        ++index;
        buffer[0] = {};
    }
    CHECK(index == 64);
}

TEST_CASE("a failing source is reported through poll_status and frees its slot when its void marker is taken") {
    QueueLimits q = limits();
    q.data.records_per_link = 1;
    q.data.records_per_channel = 1;
    Loopback stack(q, kPeerKey);
    open_link(stack);
    Receiver receiver;
    Record broken;
    broken.traffic = TrafficKind::Stream;
    broken.channel = 1;
    broken.source = std::make_shared<BrokenSource>();
    REQUIRE(send_one(stack, broken).code == SendCode::Accepted);
    const PumpResult failed = stack.pump(kLink);
    CHECK(failed.source_error);
    CHECK(failed.fragments == 1);
    CHECK(stack.stats(kLink).source_errors == 1);
    CHECK(stack.stats(kLink).voids_sent == 1);
    std::array<LinkStatus, 4> statuses;
    REQUIRE(stack.poll_status(statuses) == 1);
    CHECK(statuses[0].kind == LinkStatusKind::RecordFailed);
    CHECK(statuses[0].error == LinkError::SourceFailed);
    CHECK(statuses[0].record == 1);
    CHECK(statuses[0].traffic == TrafficKind::Stream);
    CHECK(statuses[0].channel == 1);
    CHECK(send_one(stack, ordered(TrafficKind::Stream, 1, kUnit)).reason == RefusalReason::RecordSlots);
    receiver.drain(stack);
    CHECK(stack.stats(kLink).held_record_bytes == 0);
    REQUIRE(send_one(stack, ordered(TrafficKind::Stream, 1, kUnit)).code == SendCode::Accepted);
    pump_all(stack, receiver);
    REQUIRE(receiver.sink.done.size() == 1);
    CHECK(receiver.sink.corrupt == 0);
}

TEST_CASE("a source failure is kept until the status queue has room") {
    QueueLimits q = limits();
    q.max_status_events = 2;
    q.data.records_per_link = 1;
    q.data.records_per_channel = 1;
    Loopback stack(q, kPeerKey);
    Receiver receiver;
    REQUIRE(stack.apply({LinkIntentKind::Open, kLink, kEndpoint}) == IntentResult::Accepted);
    Record broken;
    broken.traffic = TrafficKind::Stream;
    broken.channel = 1;
    broken.source = std::make_shared<BrokenSource>();
    REQUIRE(send_one(stack, broken).code == SendCode::Accepted);
    CHECK(stack.pump(kLink).source_error);
    const SendResult held = send_one(stack, ordered(TrafficKind::Stream, 1, kUnit));
    CHECK(held.code == SendCode::Backpressured);
    CHECK(held.reason == RefusalReason::RecordSlots);
    std::array<LinkStatus, 4> statuses;
    REQUIRE(stack.poll_status(statuses) == 3);
    CHECK(statuses[0].kind == LinkStatusKind::Candidate);
    CHECK(statuses[1].kind == LinkStatusKind::Up);
    CHECK(statuses[2].kind == LinkStatusKind::RecordFailed);
    receiver.drain(stack);
    CHECK(send_one(stack, ordered(TrafficKind::Stream, 1, kUnit)).code == SendCode::Accepted);
}

TEST_CASE("dropping the last fragment of a latest-only record frees it") {
    QueueLimits q = limits();
    q.data.records_per_link = 1;
    q.data.records_per_channel = 1;
    Loopback stack(q, kPeerKey);
    open_link(stack);
    REQUIRE(send_one(stack, latest(TrafficKind::Stream, 1, 1, kUnit)).code == SendCode::Accepted);
    REQUIRE(stack.drop_next_fragment(kLink));
    CHECK(stack.pump(kLink).dropped_fragments == 1);
    CHECK(stack.stats(kLink).transport_failures == 0);
    CHECK(send_one(stack, latest(TrafficKind::Stream, 1, 1, kUnit)).code == SendCode::Accepted);
}

TEST_CASE("a fragment the transport gives up on fails an ordered record loudly and voids what the receiver holds") {
    Loopback stack(limits(), kPeerKey);
    open_link(stack);
    Receiver receiver;
    REQUIRE(send_one(stack, ordered(TrafficKind::Stream, 1, 3 * kUnit)).code == SendCode::Accepted);
    pump_units(stack, receiver, 1);
    REQUIRE(stack.drop_next_fragment(kLink));
    CHECK(stack.pump(kLink).dropped_fragments == 1);
    CHECK(stack.stats(kLink).transport_failures == 1);
    std::array<LinkStatus, 4> statuses;
    REQUIRE(stack.poll_status(statuses) == 1);
    CHECK(statuses[0].kind == LinkStatusKind::RecordFailed);
    CHECK(statuses[0].error == LinkError::TransportFailure);
    CHECK(statuses[0].record == 1);
    pump_all(stack, receiver);
    REQUIRE(receiver.sink.cancelled.size() == 1);
    CHECK(receiver.sink.cancelled[0].reason == AbortReason::Voided);
    CHECK(receiver.sink.cancelled[0].id == 1);
    CHECK(receiver.sink.done.empty());
    CHECK(stack.stats(kLink).held_record_bytes == 0);
    CHECK(send_one(stack, ordered(TrafficKind::Stream, 1, kUnit)).code == SendCode::Accepted);
}

TEST_CASE("an ordered record whose last fragment was given up fails too") {
    Loopback stack(limits(), kPeerKey);
    open_link(stack);
    Receiver receiver;
    REQUIRE(send_one(stack, ordered(TrafficKind::State, 1, kUnit)).code == SendCode::Accepted);
    REQUIRE(stack.drop_next_fragment(kLink));
    CHECK(stack.pump(kLink).dropped_fragments == 1);
    std::array<LinkStatus, 4> statuses;
    REQUIRE(stack.poll_status(statuses) == 1);
    CHECK(statuses[0].error == LinkError::TransportFailure);
    pump_all(stack, receiver);
    CHECK(stack.stats(kLink).held_record_bytes == 0);
    CHECK(receiver.sink.done.empty());
    CHECK(stack.apply({LinkIntentKind::Close, kLink, {}}) == IntentResult::Accepted);
}

TEST_CASE("latest-only keys that share a home cell in the real index are never refused") {
    constexpr std::size_t kRecords = 64;
    constexpr std::uint64_t kSeed = 0x5EED5EED5EEDull;
    const std::size_t mask = std::bit_ceil(2 * kRecords) - 1;
    const KeyHasher hasher(kSeed);
    std::vector<RecordKey> keys;
    for (RecordKey key = 1; keys.size() < kRecords + 1 && key < 10000000; ++key)
        if ((hasher(static_cast<std::uint8_t>(TrafficKind::Stream), 7, key) & mask) == 0) keys.push_back(key);
    REQUIRE(keys.size() == kRecords + 1);
    QueueLimits q = limits();
    q.hash_seed = kSeed;
    q.data.records_per_link = kRecords;
    q.data.records_per_channel = kRecords;
    q.data.records_total = 2 * kRecords;
    Loopback stack(q, kPeerKey);
    open_link(stack);
    for (std::size_t i = 0; i < kRecords; ++i) REQUIRE(send_one(stack, latest(TrafficKind::Stream, 7, keys[i], 512)).code == SendCode::Accepted);
    const SendResult full = send_one(stack, latest(TrafficKind::Stream, 7, keys[kRecords], 512));
    CHECK(full.code == SendCode::Backpressured);
    CHECK(full.reason == RefusalReason::RecordSlots);
    for (std::size_t i = 0; i < kRecords; ++i) {
        const SendResult again = send_one(stack, latest(TrafficKind::Stream, 7, keys[i], 512));
        CHECK(again.code == SendCode::Accepted);
        CHECK(again.replaced_records == 1);
    }
    CHECK(stack.stats(kLink).latest_index_probes > 16 * kRecords);
    CHECK(stack.stats(kLink).latest_index_probes < 4 * kRecords * kRecords);
}

TEST_CASE("keys chosen to collide under one seed stay cheap under another") {
    constexpr std::size_t kRecords = 64;
    constexpr std::uint64_t kSeed = 0x5EED5EED5EEDull;
    const std::size_t mask = std::bit_ceil(2 * kRecords) - 1;
    const KeyHasher hasher(kSeed);
    std::vector<RecordKey> keys;
    for (RecordKey key = 1; keys.size() < kRecords && key < 10000000; ++key)
        if ((hasher(static_cast<std::uint8_t>(TrafficKind::Stream), 7, key) & mask) == 0) keys.push_back(key);
    REQUIRE(keys.size() == kRecords);
    QueueLimits q = limits();
    q.hash_seed = 0xA11CE5EEDull;
    q.data.records_per_link = kRecords;
    q.data.records_per_channel = kRecords;
    q.data.records_total = 2 * kRecords;
    Loopback stack(q, kPeerKey);
    open_link(stack);
    for (std::size_t i = 0; i < kRecords; ++i) REQUIRE(send_one(stack, latest(TrafficKind::Stream, 7, keys[i], 512)).code == SendCode::Accepted);
    for (std::size_t i = 0; i < kRecords; ++i) REQUIRE(send_one(stack, latest(TrafficKind::Stream, 7, keys[i], 512)).replaced_records == 1);
    CHECK(stack.stats(kLink).latest_index_probes < 2 * kRecords * 8);
}

TEST_CASE("a link with pending records closes by abandoning them and reports how many") {
    Loopback stack(limits(), kPeerKey);
    open_link(stack);
    REQUIRE(send_one(stack, ordered(TrafficKind::State, 1, 64 * kKiB)).code == SendCode::Accepted);
    REQUIRE(send_one(stack, ordered(TrafficKind::State, 1, kKiB)).code == SendCode::Accepted);
    REQUIRE(send_one(stack, ordered(TrafficKind::Event, 2, 16)).code == SendCode::Accepted);
    CHECK(stack.pump(kLink).fragments == 1);
    CHECK(stack.apply({LinkIntentKind::Close, kLink, {}}) == IntentResult::Backpressured);
    CHECK(stack.apply({LinkIntentKind::Abandon, kLink, {}}) == IntentResult::Accepted);
    std::array<LinkStatus, 4> statuses;
    REQUIRE(stack.poll_status(statuses) == 2);
    CHECK(statuses[0].kind == LinkStatusKind::Down);
    CHECK(statuses[1].kind == LinkStatusKind::Abandoned);
    CHECK(statuses[1].cancelled_records == 3);
    CHECK(send_one(stack, ordered(TrafficKind::State, 1, 16)).code == SendCode::UnknownLink);
}

TEST_CASE("abandoning a link that is down reports only the cancelled records and frees its place") {
    Loopback stack(limits(), kPeerKey);
    open_link(stack, kLink);
    open_link(stack, kOtherLink);
    REQUIRE(send_one(stack, ordered(TrafficKind::State, 1, kKiB)).code == SendCode::Accepted);
    REQUIRE(stack.set_link_up(kLink, false));
    std::array<LinkStatus, 4> statuses;
    REQUIRE(stack.poll_status(statuses) == 1);
    CHECK(stack.apply({LinkIntentKind::Abandon, kLink, {}}) == IntentResult::Accepted);
    REQUIRE(stack.poll_status(statuses) == 1);
    CHECK(statuses[0].kind == LinkStatusKind::Abandoned);
    CHECK(statuses[0].cancelled_records == 1);
    CHECK(stack.apply({LinkIntentKind::Open, 3, kEndpoint}) == IntentResult::Accepted);
}

TEST_CASE("abandoning a link returns what it held to the shared pools") {
    QueueLimits q = limits();
    q.data.chunk_bytes_total = 8 * kUnit;
    Loopback stack(q, kPeerKey);
    open_link(stack, kLink);
    REQUIRE(send_one(stack, ordered(TrafficKind::Stream, 1, 4 * kMiB), kLink).code == SendCode::Accepted);
    for (std::size_t i = 0; i < 3; ++i) REQUIRE(stack.pump(kLink).fragments == 1);
    CHECK(stack.apply({LinkIntentKind::Abandon, kLink, {}}) == IntentResult::Accepted);
    open_link(stack, kOtherLink);
    REQUIRE(send_one(stack, ordered(TrafficKind::Stream, 1, 4 * kMiB), kOtherLink).code == SendCode::Accepted);
    std::size_t units = 0;
    for (std::size_t i = 0; i < 12; ++i) units += stack.pump(kOtherLink).fragments;
    CHECK(units == 6);
}

TEST_CASE("invalid records and a too small receive buffer are refused with a reason") {
    Loopback stack(limits(), kPeerKey);
    open_link(stack);
    Record record = ordered(TrafficKind::State, 1, kKiB);
    record.traffic = static_cast<TrafficKind>(9);
    const SendResult unknown_traffic = send_one(stack, record);
    CHECK(unknown_traffic.code == SendCode::InvalidRecord);
    CHECK(unknown_traffic.reason == RefusalReason::InvalidTraffic);
    record = ordered(TrafficKind::State, 1, kKiB);
    record.delivery = static_cast<DeliveryRule>(9);
    CHECK(send_one(stack, record).reason == RefusalReason::InvalidDelivery);
    record = ordered(TrafficKind::State, 1, kKiB);
    record.source.reset();
    CHECK(send_one(stack, record).reason == RefusalReason::NoSource);
    REQUIRE(send_one(stack, ordered(TrafficKind::State, 1, kKiB)).code == SendCode::Accepted);
    REQUIRE(stack.pump(kLink).fragments == 1);
    const std::span<RecordFragment> none{};
    CHECK(stack.receive(kLink, none).code == ReceiveCode::BufferTooSmall);
    CHECK(stack.receive(99, none).code == ReceiveCode::UnknownLink);
    REQUIRE(stack.set_link_up(kLink, false));
    std::array<RecordFragment, 1> one;
    CHECK(stack.receive(kLink, one).code == ReceiveCode::LinkDown);
}

TEST_CASE("a batch of events and data together is refused whole") {
    Loopback stack(limits(), kPeerKey);
    open_link(stack);
    const std::array<Record, 2> mixed{ordered(TrafficKind::State, 1, kKiB), ordered(TrafficKind::Event, 2, 16)};
    const SendResult refused = stack.send(kLink, mixed);
    CHECK(refused.code == SendCode::InvalidRecord);
    CHECK(refused.reason == RefusalReason::MixedBatch);
    CHECK(refused.accepted_records == 0);
    const std::array<Record, 2> events{ordered(TrafficKind::Event, 1, 16), ordered(TrafficKind::Event, 2, 16)};
    CHECK(stack.send(kLink, events).accepted_records == 2);
    const std::array<Record, 2> data{ordered(TrafficKind::State, 1, kKiB), ordered(TrafficKind::Stream, 1, kKiB)};
    CHECK(stack.send(kLink, data).accepted_records == 2);
}

TEST_CASE("twenty failing records are each voided and reported at a receiver sized for the sender, and later records still flow") {
    QueueLimits q = limits();
    q.data.records_per_link = 24;
    q.data.records_per_channel = 4;
    q.data.records_total = 48;
    q.data.channels_per_kind = 24;
    Loopback stack(q, kPeerKey);
    open_link(stack);
    Receiver receiver(reassembly_limits_for(q, kMiB, 4 * kMiB));
    for (ChannelId channel = 1; channel <= 20; ++channel) REQUIRE(send_one(stack, failing(TrafficKind::Stream, channel)).code == SendCode::Accepted);
    pump_all(stack, receiver);
    std::array<LinkStatus, 8> statuses;
    std::size_t failures = 0;
    while (const std::size_t count = stack.poll_status(statuses))
        for (std::size_t i = 0; i < count; ++i)
            if (statuses[i].kind == LinkStatusKind::RecordFailed && statuses[i].error == LinkError::SourceFailed) ++failures;
    CHECK(failures == 20);
    REQUIRE(receiver.sink.cancelled.size() == 20);
    for (const Abort& cancelled : receiver.sink.cancelled) CHECK(cancelled.reason == AbortReason::Voided);
    CHECK(receiver.sink.done.empty());
    CHECK(receiver.reassembler.held_bytes() == 0);
    CHECK(stack.stats(kLink).held_records[kDataLane] == 0);
    REQUIRE(send_one(stack, ordered(TrafficKind::State, 99, 5 * kKiB)).code == SendCode::Accepted);
    REQUIRE(send_one(stack, ordered(TrafficKind::Event, 7, 16)).code == SendCode::Accepted);
    pump_all(stack, receiver);
    CHECK(receiver.sink.done.size() == 2);
    CHECK(receiver.sink.corrupt == 0);
}

TEST_CASE("a receiver smaller than the sender reports every record it cannot hold once, and the others still complete") {
    QueueLimits q = limits();
    q.data.records_per_link = 24;
    q.data.records_per_channel = 4;
    q.data.records_total = 48;
    q.data.channels_per_kind = 24;
    Loopback stack(q, kPeerKey);
    open_link(stack);
    Receiver receiver;
    CHECK_FALSE(reassembly_covers(reassembly_limits(), q));
    for (ChannelId channel = 1; channel <= 20; ++channel) REQUIRE(send_one(stack, ordered(TrafficKind::Stream, channel, 8 * kKiB)).code == SendCode::Accepted);
    pump_all(stack, receiver);
    CHECK(receiver.sink.done.size() == 16);
    REQUIRE(receiver.sink.cancelled.size() == 4);
    for (const Abort& cancelled : receiver.sink.cancelled) CHECK(cancelled.reason == AbortReason::NoRoom);
    CHECK(receiver.reassembler.stats().refused == 8);
    CHECK(receiver.reassembler.stats().repeats == 4);
    CHECK(receiver.sink.corrupt == 0);
    CHECK(stack.stats(kLink).held_records[kDataLane] == 0);
}

TEST_CASE("a reopened link is never mistaken for duplicates and its old partial record is reported") {
    Loopback stack(limits(), kPeerKey);
    open_link(stack);
    Receiver receiver;
    for (std::size_t i = 0; i < 3; ++i) REQUIRE(send_one(stack, ordered(TrafficKind::State, 1, kKiB)).code == SendCode::Accepted);
    pump_all(stack, receiver);
    REQUIRE(receiver.sink.done.size() == 3);
    REQUIRE(send_one(stack, ordered(TrafficKind::Stream, 2, 64 * kKiB)).code == SendCode::Accepted);
    pump_units(stack, receiver, 2);
    CHECK(stack.apply({LinkIntentKind::Abandon, kLink, {}}) == IntentResult::Accepted);
    open_link(stack);
    REQUIRE(send_one(stack, ordered(TrafficKind::State, 1, kKiB)).first_id == 1);
    pump_all(stack, receiver);
    REQUIRE(receiver.sink.done.size() == 4);
    CHECK(receiver.sink.done[3].id == 1);
    CHECK(receiver.reassembler.stats().epoch_resets == 1);
    CHECK(receiver.reassembler.stats().duplicates == 0);
    REQUIRE(receiver.sink.cancelled.size() == 1);
    CHECK(receiver.sink.cancelled[0].reason == AbortReason::Epoch);
    CHECK(receiver.sink.cancelled[0].channel == 2);
    CHECK(receiver.sink.corrupt == 0);
}

TEST_CASE("a sender that is ahead of the receiver loses the record loudly, never silently") {
    Loopback stack(limits(), kPeerKey);
    open_link(stack);
    Receiver receiver;
    REQUIRE(send_one(stack, ordered(TrafficKind::Stream, 1, 64 * kKiB)).code == SendCode::Accepted);
    pump_units(stack, receiver, 3);
    receiver.reassembler = Reassembler(reassembly_limits());
    reconnect(stack);
    pump_all(stack, receiver);
    CHECK(receiver.sink.done.empty());
    REQUIRE(receiver.sink.cancelled.size() == 1);
    CHECK(receiver.sink.cancelled[0].reason == AbortReason::Orphan);
    CHECK(receiver.sink.cancelled[0].id == 1);
    CHECK(receiver.reassembler.stats().orphans == 13);
    CHECK(receiver.reassembler.stats().repeats == 12);
    CHECK(stack.stats(kLink).held_record_bytes == 0);
}

TEST_CASE("a reset that reported a partial record does not report its later fragments again") {
    Loopback stack(limits(), kPeerKey);
    open_link(stack);
    Receiver receiver;
    REQUIRE(send_one(stack, ordered(TrafficKind::Stream, 1, 64 * kKiB)).code == SendCode::Accepted);
    pump_units(stack, receiver, 3);
    receiver.reassembler.reset(receiver.sink);
    reconnect(stack);
    pump_all(stack, receiver);
    REQUIRE(receiver.sink.cancelled.size() == 1);
    CHECK(receiver.sink.cancelled[0].reason == AbortReason::Reset);
    CHECK(receiver.reassembler.stats().orphans == 13);
}

TEST_CASE("a marker queued behind a later record of its channel changes nothing at the receiver") {
    Loopback stack(limits(), kPeerKey);
    open_link(stack);
    Receiver receiver;
    REQUIRE(send_one(stack, ordered(TrafficKind::Stream, 1, kUnit)).code == SendCode::Accepted);
    REQUIRE(send_one(stack, ordered(TrafficKind::Stream, 1, kUnit)).code == SendCode::Accepted);
    REQUIRE(stack.drop_next_fragment(kLink));
    CHECK(stack.pump(kLink).dropped_fragments == 1);
    std::array<LinkStatus, 4> statuses;
    REQUIRE(stack.poll_status(statuses) == 1);
    CHECK(statuses[0].kind == LinkStatusKind::RecordFailed);
    CHECK(statuses[0].record == 1);
    pump_all(stack, receiver);
    REQUIRE(receiver.sink.done.size() == 1);
    CHECK(receiver.sink.done[0].id == 2);
    CHECK(receiver.sink.cancelled.empty());
    CHECK(receiver.reassembler.stats().voids == 1);
    CHECK(stack.stats(kLink).held_record_bytes == 0);
}

TEST_CASE("a restarted sender whose ids start again is accepted, and a late fragment of the old sender is reported once") {
    Receiver receiver;
    RecordFragment late;
    LinkEpoch first_epoch = 0;
    {
        Loopback first(limits(), kPeerKey);
        open_link(first);
        for (std::size_t i = 0; i < 3; ++i) REQUIRE(send_one(first, ordered(TrafficKind::State, 1, kKiB)).code == SendCode::Accepted);
        pump_all(first, receiver);
        REQUIRE(receiver.sink.done.size() == 3);
        REQUIRE(send_one(first, ordered(TrafficKind::Stream, 2, 64 * kKiB)).code == SendCode::Accepted);
        pump_units(first, receiver, 2);
        REQUIRE(send_one(first, ordered(TrafficKind::State, 3, kKiB)).code == SendCode::Accepted);
        std::array<RecordFragment, 1> raw;
        for (std::size_t i = 0; i < 10 && !late.id; ++i) {
            REQUIRE(first.pump(kLink).fragments == 1);
            REQUIRE(first.receive(kLink, raw).fragments == 1);
            if (raw[0].channel == 3) late = raw[0];
            else receiver.reassembler.accept(raw[0], receiver.sink);
        }
        REQUIRE(late.id == 5);
        first_epoch = late.epoch;
    }
    Loopback second(limits(), kPeerKey);
    open_link(second);
    REQUIRE(send_one(second, ordered(TrafficKind::State, 1, kKiB)).first_id == 1);
    pump_all(second, receiver);
    REQUIRE(receiver.sink.done.size() == 4);
    CHECK(receiver.sink.done[3].id == 1);
    CHECK(receiver.reassembler.epoch() > first_epoch);
    CHECK(receiver.reassembler.stats().epoch_resets == 1);
    CHECK(receiver.reassembler.stats().duplicates == 0);
    const std::size_t reports = receiver.sink.cancelled.size();
    receiver.reassembler.accept(late, receiver.sink);
    receiver.reassembler.accept(late, receiver.sink);
    CHECK(receiver.reassembler.stats().stale_epoch == 2);
    REQUIRE(receiver.sink.cancelled.size() == reports + 1);
    CHECK(receiver.sink.cancelled.back().reason == AbortReason::StaleEpoch);
    CHECK(receiver.sink.cancelled.back().id == 5);
    CHECK(receiver.sink.corrupt == 0);
}

TEST_CASE("epochs never fall, repeat or reach zero while one Loopback runs, even if its clock steps back") {
    g_clock = 9000;
    Loopback stack(limits(), kPeerKey, test_clock);
    open_link(stack, kLink);
    open_link(stack, kOtherLink);
    CHECK(stack.link_epoch(kLink) == 9000);
    CHECK(stack.link_epoch(kOtherLink) == 9001);
    g_clock = 10;
    CHECK(stack.apply({LinkIntentKind::Abandon, kLink, {}}) == IntentResult::Accepted);
    std::array<LinkStatus, 4> statuses;
    stack.poll_status(statuses);
    open_link(stack, kLink);
    CHECK(stack.link_epoch(kLink) == 9002);
    CHECK(stack.link_epoch(99) == 0);
    g_clock = 0;
    Loopback fresh(limits(), kPeerKey, test_clock);
    open_link(fresh);
    CHECK(fresh.link_epoch(kLink) == 1);
}

TEST_CASE("a restarted sender whose clock stepped back is refused loudly until the connection start announces its epoch") {
    Receiver receiver;
    g_clock = 5000000;
    {
        Loopback first(limits(), kPeerKey, test_clock);
        open_link(first);
        for (std::size_t i = 0; i < 2; ++i) REQUIRE(send_one(first, ordered(TrafficKind::State, 1, kKiB)).code == SendCode::Accepted);
        pump_all(first, receiver);
        REQUIRE(receiver.sink.done.size() == 2);
        CHECK(receiver.reassembler.epoch() == 5000000);
    }
    g_clock = 1000;
    Loopback second(limits(), kPeerKey, test_clock);
    open_link(second);
    CHECK(second.link_epoch(kLink) == 1000);
    REQUIRE(send_one(second, ordered(TrafficKind::State, 1, kKiB)).first_id == 1);
    pump_all(second, receiver);
    CHECK(receiver.sink.done.size() == 2);
    REQUIRE(receiver.sink.cancelled.size() == 1);
    CHECK(receiver.sink.cancelled[0].reason == AbortReason::StaleEpoch);
    CHECK(receiver.reassembler.epoch() == 5000000);
    receiver.reassembler.begin_link(second.link_epoch(kLink), receiver.sink);
    CHECK(receiver.reassembler.epoch() == 1000);
    REQUIRE(send_one(second, ordered(TrafficKind::State, 1, kKiB)).code == SendCode::Accepted);
    pump_all(second, receiver);
    REQUIRE(receiver.sink.done.size() == 3);
    CHECK(receiver.sink.done[2].id == 2);
    CHECK(receiver.sink.cancelled.size() == 1);
    CHECK(receiver.sink.corrupt == 0);
}

TEST_CASE("a link with a failed record cannot close until the failure is reported and its marker taken") {
    QueueLimits q = limits();
    q.max_status_events = 2;
    Loopback stack(q, kPeerKey);
    REQUIRE(stack.apply({LinkIntentKind::Open, kLink, kEndpoint}) == IntentResult::Accepted);
    Receiver receiver;
    Record broken;
    broken.traffic = TrafficKind::Stream;
    broken.channel = 1;
    broken.source = std::make_shared<BrokenSource>();
    REQUIRE(send_one(stack, broken).code == SendCode::Accepted);
    CHECK(stack.pump(kLink).source_error);
    CHECK(stack.apply({LinkIntentKind::Close, kLink, {}}) == IntentResult::Backpressured);
    receiver.drain(stack);
    CHECK(stack.apply({LinkIntentKind::Close, kLink, {}}) == IntentResult::Backpressured);
    std::array<LinkStatus, 4> statuses;
    REQUIRE(stack.poll_status(statuses) == 3);
    CHECK(stack.apply({LinkIntentKind::Close, kLink, {}}) == IntentResult::Accepted);
}

TEST_CASE("link status follows open, down, up and close") {
    Loopback stack(limits(), kPeerKey);
    REQUIRE(stack.apply({LinkIntentKind::Open, kLink, kEndpoint}) == IntentResult::Accepted);
    std::array<LinkStatus, 4> statuses;
    REQUIRE(stack.poll_status(statuses) == 2);
    CHECK(statuses[0].kind == LinkStatusKind::Candidate);
    CHECK(statuses[1].kind == LinkStatusKind::Up);
    REQUIRE(stack.set_link_up(kLink, false));
    REQUIRE(stack.poll_status(statuses) == 1);
    CHECK(statuses[0].kind == LinkStatusKind::Down);
    CHECK(send_one(stack, ordered(TrafficKind::State, 1, 16)).code == SendCode::LinkDown);
    REQUIRE(stack.set_link_up(kLink, true));
    REQUIRE(stack.poll_status(statuses) == 2);
    CHECK(stack.apply({LinkIntentKind::Close, kLink, {}}) == IntentResult::Accepted);
}

TEST_CASE("impossible limit combinations are rejected before they can strand records") {
    const auto expect = [](LimitProblem wanted, auto edit) {
        QueueLimits q = limits();
        edit(q);
        CHECK(check_limits(q) == wanted);
    };
    CHECK(check_limits(limits()) == LimitProblem::None);
    CHECK(check_limits(QueueLimits{}) != LimitProblem::None);
    CHECK(std::string(limit_problem_name(LimitProblem::DataChunks)) == "data chunk limits");
    CHECK(std::string(limit_problem_name(LimitProblem::UnitCost)) == "min_unit_cost");
    expect(LimitProblem::Links, [](QueueLimits& q) { q.max_links = 0; });
    expect(LimitProblem::StatusEvents, [](QueueLimits& q) { q.max_status_events = 1; });
    expect(LimitProblem::SendUnit, [](QueueLimits& q) { q.max_send_unit_bytes = 0; });
    expect(LimitProblem::UnitCost, [](QueueLimits& q) { q.min_unit_cost = 0; });
    expect(LimitProblem::UnitCost, [](QueueLimits& q) { q.min_unit_cost = q.max_send_unit_bytes + 1; });
    expect(LimitProblem::EventRound, [](QueueLimits& q) { q.max_events_per_round = 0; });
    expect(LimitProblem::DataRecords, [](QueueLimits& q) { q.data.records_per_link = 0; });
    expect(LimitProblem::DataRecords, [](QueueLimits& q) { q.data.records_per_channel = q.data.records_per_link + 1; });
    expect(LimitProblem::DataBytes, [](QueueLimits& q) { q.data.bytes_per_channel = kUnit - 1; });
    expect(LimitProblem::DataBytes, [](QueueLimits& q) { q.data.bytes_per_link = 2 * kMiB; });
    expect(LimitProblem::DataChunks, [](QueueLimits& q) { q.data.chunks_per_link = 0; });
    expect(LimitProblem::DataChunks, [](QueueLimits& q) { q.data.chunk_bytes_per_link = kUnit - 1; });
    expect(LimitProblem::DataChunks, [](QueueLimits& q) {
        q.data.chunk_bytes_per_link = 2 * kUnit;
        q.data.chunk_bytes_total = 2 * kUnit;
    });
    expect(LimitProblem::EventRecords, [](QueueLimits& q) { q.events.records_per_link = 0; });
    expect(LimitProblem::EventBytes, [](QueueLimits& q) { q.events.bytes_per_link = kUnit - 1; });
    expect(LimitProblem::EventChunks, [](QueueLimits& q) { q.events.chunk_bytes_total = 2 * kUnit; });
    expect(LimitProblem::DataRecords, [](QueueLimits& q) { q.data.channels_per_kind = kMaxChannelSlots / 2 + 1; });
}

TEST_CASE("queue limits and the reassembly limits derived from them accept and refuse the same channel counts") {
    QueueLimits widest = limits();
    widest.data.channels_per_kind = kMaxChannelSlots / 2;
    CHECK(check_limits(widest) == LimitProblem::None);
    CHECK(check_reassembly_limits(reassembly_limits_for(widest, kMiB, kMiB)) == ReassemblyProblem::None);
    widest.data.channels_per_kind += 1;
    CHECK(check_limits(widest) == LimitProblem::DataRecords);
    CHECK(check_reassembly_limits(reassembly_limits_for(widest, kMiB, kMiB)) == ReassemblyProblem::Channels);
}

TEST_CASE("the key index finds every entry through inserts and erases with many collisions") {
    constexpr std::size_t kSlots = 64;
    KeyIndex index(kSlots);
    std::array<std::uint64_t, kSlots> hashes{};
    for (std::size_t i = 0; i < kSlots; ++i) hashes[i] = mix_bits(i % 6);
    std::array<bool, kSlots> present{};
    std::size_t live = 0;
    std::size_t wrong = 0;
    std::uint64_t probes = 0;
    std::uint64_t state = 12345;
    for (std::size_t step = 0; step < 4000; ++step) {
        state = state * 6364136223846793005ull + 1442695040888963407ull;
        const std::size_t slot = (state >> 33) % kSlots;
        if (present[slot]) {
            index.erase(hashes[slot], slot);
            present[slot] = false;
            --live;
        } else {
            index.insert(hashes[slot], slot, probes);
            present[slot] = true;
            ++live;
        }
        for (std::size_t other = 0; other < kSlots; ++other) {
            const std::size_t found = index.find(hashes[other], [&](std::size_t candidate) { return candidate == other; }, probes);
            const std::size_t expected = present[other] ? other : KeyIndex::kNone;
            if (found != expected) ++wrong;
        }
    }
    CHECK(wrong == 0);
    CHECK(index.size() == live);
    CHECK(index.cell_count() == 128);
}

TEST_CASE("the keyed hash depends on its seed and never maps two keys of a channel to one value") {
    const KeyHasher a(7);
    const KeyHasher b(7);
    const KeyHasher c(8);
    CHECK(a(1, 2, 3) == b(1, 2, 3));
    CHECK(a(1, 2, 3) != c(1, 2, 3));
    const KeyHasher random_one;
    const KeyHasher random_two;
    CHECK(random_one(0, 0, 0) != random_two(0, 0, 0));
    std::set<std::uint64_t> seen;
    for (std::uint64_t key = 0; key < 5000; ++key) seen.insert(a(1, 9, key));
    CHECK(seen.size() == 5000);
}

TEST_CASE("a fair pool guarantees every link its share and shares the rest") {
    FairPool pool(100, 2, 100);
    CHECK(pool.guarantee() == 25);
    CHECK(pool.largest() == 75);
    CHECK(pool.allows(0, 75));
    CHECK_FALSE(pool.allows(0, 76));
    pool.move(0, 75);
    CHECK(pool.room(0) == 25);
    CHECK(pool.allows(0, 25));
    CHECK_FALSE(pool.allows(0, 26));
    pool.move(0, 25);
    CHECK(pool.room(75) == 0);
    pool.move(75, 10);
    CHECK(pool.room(25) == 50);
    CHECK(pool.room(10) == 65);
}

TEST_CASE("library sources serve chunks and declare what they keep resident") {
    const BufferHandle buffer = resident_buffer(10000, 5);
    ResidentSource whole(buffer);
    CHECK(whole.size() == 10000);
    CHECK(whole.retained_bytes(kUnit) == 10000);
    const BufferHandle chunk = whole.read_chunk(9000, kUnit);
    REQUIRE(chunk);
    CHECK(chunk->size() == 1000);
    CHECK(chunk->owner() == buffer->owner());
    CHECK(chunk->bytes().data() == buffer->bytes().data() + 9000);
    GeneratedSource generated(kMiB, [](std::uint64_t offset, std::span<std::byte> out) {
        for (std::size_t i = 0; i < out.size(); ++i) out[i] = pattern(offset + i, 3);
    });
    CHECK(generated.size() == kMiB);
    CHECK(generated.retained_bytes(kUnit) == kUnit);
    const BufferHandle made = generated.read_chunk(5000, 100);
    REQUIRE(made);
    REQUIRE(made->size() == 100);
    std::size_t wrong = 0;
    for (std::size_t i = 0; i < 100; ++i) wrong += made->bytes()[i] != pattern(5000 + i, 3);
    CHECK(wrong == 0);
    CHECK_FALSE(generated.read_chunk(kMiB, 10));
}
