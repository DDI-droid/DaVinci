#include "net_test_support.hpp"

#include <limits>

using namespace net_test;

namespace {

LaneRooms open_rooms() {
    LaneRooms rooms;
    rooms[kDataLane] = LaneRoom{true, std::numeric_limits<std::size_t>::max()};
    rooms[kEventLane] = LaneRoom{true, std::numeric_limits<std::size_t>::max()};
    return rooms;
}

RecordFragment fragment_of(RecordId id, ChannelId channel, std::uint32_t slot, std::uint64_t offset, std::uint64_t amount, std::uint64_t size) {
    RecordFragment fragment;
    fragment.id = id;
    fragment.traffic = TrafficKind::State;
    fragment.channel = channel;
    fragment.record_offset = offset;
    fragment.record_size = size;
    fragment.payload = PatternSource(size, channel).read_chunk(offset, static_cast<std::size_t>(amount));
    fragment.first = offset == 0;
    fragment.last = offset + amount == size;
    fragment.channel_slot = slot;
    return fragment;
}

} // namespace

TEST_CASE("net contract: a held record is found by its id until it is released") {
    const QueueLimits q = limits();
    SendPools pools(q);
    LinkSender sender(q, pools);
    const Admission data = sender.admit(ordered(TrafficKind::State, 1, kUnit));
    const Admission event = sender.admit(ordered(TrafficKind::Event, 0, 64));
    REQUIRE(data.code == SendCode::Accepted);
    REQUIRE(event.code == SendCode::Accepted);
    CHECK(sender.find(data.id) != kNoSlot);
    CHECK(sender.find(event.id) != kNoSlot);
    CHECK(sender.find(data.id + 1000) == kNoSlot);

    SendUnit unit;
    REQUIRE(sender.pick(open_rooms(), unit) == PickKind::Unit);
    CHECK(unit.fragment.id == event.id);
    CHECK(sender.find(unit.fragment.id) == unit.slot);
    REQUIRE(sender.delivered(unit.slot, unit.fragment.id, 0, 64, true));
    CHECK(sender.find(event.id) == kNoSlot);
    CHECK(sender.find(data.id) != kNoSlot);

    REQUIRE(sender.pick(open_rooms(), unit) == PickKind::Unit);
    REQUIRE(sender.delivered(unit.slot, data.id, 0, kUnit, true));
    CHECK(sender.find(data.id) == kNoSlot);
    CHECK(sender.records() == 0);
}

TEST_CASE("net contract: a channel without room is skipped while the others share the rest") {
    const QueueLimits q = limits();
    SendPools pools(q);
    LinkSender sender(q, pools);
    REQUIRE(sender.admit(ordered(TrafficKind::State, 1, 3 * kUnit)).code == SendCode::Accepted);
    REQUIRE(sender.admit(ordered(TrafficKind::State, 2, 3 * kUnit)).code == SendCode::Accepted);
    std::vector<std::uint32_t> room(sender.channel_slots(), std::numeric_limits<std::uint32_t>::max());

    SendUnit unit;
    REQUIRE(sender.pick(open_rooms(), room, unit) == PickKind::Unit);
    const std::uint32_t first_slot = unit.fragment.channel_slot;
    const ChannelId first_channel = unit.fragment.channel;
    room[first_slot] = 0;
    for (int i = 0; i < 3; ++i) {
        REQUIRE(sender.pick(open_rooms(), room, unit) == PickKind::Unit);
        CHECK(unit.fragment.channel != first_channel);
        CHECK(unit.fragment.channel_slot != first_slot);
    }
    CHECK(sender.pick(open_rooms(), room, unit) == PickKind::Blocked);

    room[first_slot] = std::numeric_limits<std::uint32_t>::max();
    for (int i = 0; i < 2; ++i) {
        REQUIRE(sender.pick(open_rooms(), room, unit) == PickKind::Unit);
        CHECK(unit.fragment.channel == first_channel);
    }
    CHECK(sender.pick(open_rooms(), room, unit) == PickKind::Idle);
}

TEST_CASE("net contract: a channel with room for less than its unit is not picked") {
    const QueueLimits q = limits();
    SendPools pools(q);
    LinkSender sender(q, pools);
    REQUIRE(sender.admit(ordered(TrafficKind::State, 1, kUnit)).code == SendCode::Accepted);
    std::vector<std::uint32_t> room(sender.channel_slots(), static_cast<std::uint32_t>(kUnit - 1));
    SendUnit unit;
    CHECK(sender.pick(open_rooms(), room, unit) == PickKind::Blocked);
    room.assign(room.size(), static_cast<std::uint32_t>(kUnit));
    CHECK(sender.pick(open_rooms(), room, unit) == PickKind::Unit);
}

TEST_CASE("net contract: events still go first when every data channel is blocked") {
    const QueueLimits q = limits();
    SendPools pools(q);
    LinkSender sender(q, pools);
    REQUIRE(sender.admit(ordered(TrafficKind::State, 1, kUnit)).code == SendCode::Accepted);
    const Admission event = sender.admit(ordered(TrafficKind::Event, 0, 64));
    std::vector<std::uint32_t> room(sender.channel_slots(), 0);
    SendUnit unit;
    REQUIRE(sender.pick(open_rooms(), room, unit) == PickKind::Unit);
    CHECK(unit.fragment.id == event.id);
    CHECK(sender.pick(open_rooms(), room, unit) == PickKind::Blocked);
}

TEST_CASE("net reassembly: a standalone record completes without touching the open record of its slot") {
    Receiver receiver;
    receiver.reassembler.accept(fragment_of(1, 7, 0, 0, kKiB, 2 * kKiB), receiver.sink);
    REQUIRE(receiver.reassembler.open_records() == 1);

    RecordFragment alone = fragment_of(2, 8, 0, 0, 100, 100);
    alone.standalone = true;
    alone.delivery = DeliveryRule::LatestOnly;
    alone.key = 3;
    receiver.reassembler.accept(alone, receiver.sink);
    REQUIRE(receiver.sink.done.size() == 1);
    CHECK(receiver.sink.done[0].id == 2);
    CHECK(receiver.sink.cancelled.empty());
    CHECK(receiver.reassembler.open_records() == 1);

    receiver.reassembler.accept(fragment_of(1, 7, 0, kKiB, kKiB, 2 * kKiB), receiver.sink);
    REQUIRE(receiver.sink.done.size() == 2);
    CHECK(receiver.sink.done[1].id == 1);
    CHECK(receiver.sink.corrupt == 0);
    CHECK(receiver.reassembler.open_records() == 0);
}

TEST_CASE("net reassembly: a standalone record that is not whole is rejected") {
    Receiver receiver;
    RecordFragment part = fragment_of(2, 8, 0, 0, 50, 100);
    part.standalone = true;
    receiver.reassembler.accept(part, receiver.sink);
    RecordFragment shifted = fragment_of(3, 8, 0, 50, 50, 100);
    shifted.standalone = true;
    receiver.reassembler.accept(shifted, receiver.sink);
    CHECK(receiver.sink.done.empty());
    CHECK(receiver.reassembler.stats().rejected == 2);
    CHECK(receiver.reassembler.open_records() == 0);
}

TEST_CASE("net contract: progress advances a record where the receiver left off and finishes it") {
    const QueueLimits q = limits();
    SendPools pools(q);
    LinkSender sender(q, pools);
    const Admission data = sender.admit(ordered(TrafficKind::State, 1, 3 * kUnit));
    SendUnit unit;
    for (int i = 0; i < 3; ++i) REQUIRE(sender.pick(open_rooms(), unit) == PickKind::Unit);
    CHECK_FALSE(sender.progress(data.id + 50, kUnit, false, false));
    CHECK(sender.progress(data.id, kUnit, false, false));
    CHECK(sender.records() == 1);
    CHECK(sender.progress(data.id, 2 * kUnit, true, false));
    CHECK(sender.records() == 0);
    CHECK_FALSE(sender.progress(data.id, kUnit, true, false));
}

namespace {

class FixedQuery final : public ResumeQuery {
public:
    std::map<RecordId, std::uint64_t> handed;

    std::uint64_t handed_up(RecordId id, bool, std::uint32_t) override {
        const auto found = handed.find(id);
        return found == handed.end() ? 0 : found->second;
    }
};

} // namespace

TEST_CASE("net contract: a resume sets each record's offset from the receiver's account and finishes what it took") {
    const QueueLimits q = limits();
    SendPools pools(q);
    LinkSender sender(q, pools);
    const Admission first = sender.admit(ordered(TrafficKind::State, 1, 3 * kUnit));
    const Admission second = sender.admit(ordered(TrafficKind::State, 2, 2 * kUnit));
    const Admission event = sender.admit(ordered(TrafficKind::Event, 0, 64));
    SendUnit unit;
    for (int i = 0; i < 6; ++i) REQUIRE(sender.pick(open_rooms(), unit) == PickKind::Unit);
    REQUIRE(sender.pick(open_rooms(), unit) == PickKind::Idle);

    FixedQuery query;
    query.handed[first.id] = 2 * kUnit;
    query.handed[second.id] = ResumeQuery::kFinished;
    sender.resume(query);
    CHECK(sender.records() == 2);
    CHECK(sender.find(second.id) == kNoSlot);

    REQUIRE(sender.pick(open_rooms(), unit) == PickKind::Unit);
    CHECK(unit.fragment.id == event.id);
    CHECK(unit.fragment.record_offset == 0);
    REQUIRE(sender.pick(open_rooms(), unit) == PickKind::Unit);
    CHECK(unit.fragment.id == first.id);
    CHECK(unit.fragment.record_offset == 2 * kUnit);
    CHECK_FALSE(unit.fragment.first);
    CHECK(unit.fragment.last);
    CHECK(sender.pick(open_rooms(), unit) == PickKind::Idle);
}

TEST_CASE("net contract: a latest-only record sent but not handed up is queued again until the receiver reports it") {
    const QueueLimits q = limits();
    SendPools pools(q);
    LinkSender sender(q, pools);
    const Admission first = sender.admit(latest(TrafficKind::State, 1, 7, 100));
    REQUIRE(first.code == SendCode::Accepted);
    SendUnit unit;
    REQUIRE(sender.pick(open_rooms(), unit) == PickKind::Unit);
    CHECK(unit.fragment.id == first.id);
    CHECK(sender.pick(open_rooms(), unit) == PickKind::Idle);

    CHECK(sender.requeue(first.id));
    CHECK_FALSE(sender.requeue(first.id));
    REQUIRE(sender.pick(open_rooms(), unit) == PickKind::Unit);
    CHECK(unit.fragment.id == first.id);
    CHECK(unit.fragment.first);
    CHECK(unit.fragment.last);
    CHECK(sender.find(first.id) != kNoSlot);

    REQUIRE(sender.progress(first.id, 100, true, false));
    CHECK(sender.find(first.id) == kNoSlot);
    CHECK_FALSE(sender.requeue(first.id));
}

TEST_CASE("net contract: a newer record for the key replaces the one a lost packet would have requeued") {
    const QueueLimits q = limits();
    SendPools pools(q);
    LinkSender sender(q, pools);
    const Admission old_value = sender.admit(latest(TrafficKind::State, 1, 7, 100));
    SendUnit unit;
    REQUIRE(sender.pick(open_rooms(), unit) == PickKind::Unit);
    const Admission new_value = sender.admit(latest(TrafficKind::State, 1, 7, 100));
    REQUIRE(new_value.code == SendCode::Accepted);
    CHECK(new_value.replaced);
    CHECK_FALSE(sender.requeue(old_value.id));
    REQUIRE(sender.pick(open_rooms(), unit) == PickKind::Unit);
    CHECK(unit.fragment.id == new_value.id);
}
