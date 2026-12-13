#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "davinci/net/loopback.hpp"

using namespace dv::net;

namespace {

constexpr LinkId kLink = 1;
constexpr std::array<std::byte, 2> kEndpoint{std::byte{0x01}, std::byte{0x02}};
constexpr std::array<std::byte, 4> kPeerKey{std::byte{0x11}, std::byte{0x22}, std::byte{0x33}, std::byte{0x44}};

BufferHandle make_buffer(std::span<const std::byte> bytes, std::shared_ptr<BufferCopyCounter> copies = {}) {
    auto storage = std::make_shared<std::vector<std::byte>>(bytes.begin(), bytes.end());
    std::shared_ptr<const void> owner = storage;
    return std::make_shared<const Buffer>(std::move(owner), std::span<const std::byte>(storage->data(), storage->size()), std::move(copies));
}

BufferHandle make_filled(std::size_t size, std::byte value, std::shared_ptr<BufferCopyCounter> copies = {}) {
    auto storage = std::make_shared<std::vector<std::byte>>(size, value);
    std::shared_ptr<const void> owner = storage;
    return std::make_shared<const Buffer>(std::move(owner), std::span<const std::byte>(storage->data(), storage->size()), std::move(copies));
}

BufferHandle make_text(std::string_view value, std::shared_ptr<BufferCopyCounter> copies = {}) {
    return make_buffer({reinterpret_cast<const std::byte*>(value.data()), value.size()}, std::move(copies));
}

BufferSlice full(BufferHandle buffer) {
    const std::size_t size = buffer ? buffer->size() : 0;
    return {std::move(buffer), 0, size};
}

BufferSlice slice(const BufferHandle& buffer, std::size_t offset, std::size_t size) {
    return {buffer, offset, size};
}

std::string text(const BufferSlice& payload) {
    const auto bytes = payload.bytes();
    return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

void open_link(Loopback& stack, LinkId link = kLink, std::span<const std::byte> endpoint = kEndpoint) {
    REQUIRE(stack.apply({LinkIntentKind::Open, link, endpoint}) == IntentResult::Accepted);
    std::array<LinkStatus, 2> statuses;
    REQUIRE(stack.poll_status(statuses) == 2);
    CHECK(statuses[0].kind == LinkStatusKind::Candidate);
    CHECK(statuses[1].kind == LinkStatusKind::Up);
}

std::vector<RecordFragment> pump_all(Loopback& stack, LinkId link, std::size_t fragments_per_call = 64) {
    std::vector<RecordFragment> received;
    std::array<RecordFragment, 64> pieces;
    for (;;) {
        PumpResult pumped = stack.pump(link, fragments_per_call);
        ReceiveResult result = stack.receive(link, pieces);
        for (std::size_t i = 0; i < result.fragments; ++i) received.push_back(std::move(pieces[i]));
        if (!pumped.fragments && !result.fragments) break;
    }
    return received;
}

std::vector<RecordFragment> fragments_for(std::span<const RecordFragment> fragments, TrafficKind traffic, ChannelId channel, RecordKey key) {
    std::vector<RecordFragment> found;
    for (const auto& fragment : fragments)
        if (fragment.traffic == traffic && fragment.channel == channel && fragment.key == key) found.push_back(fragment);
    return found;
}

void check_complete(const std::vector<RecordFragment>& fragments, const BufferHandle& buffer, std::size_t size) {
    REQUIRE(!fragments.empty());
    std::size_t offset = 0;
    const RecordId record_id = fragments.front().id;
    for (std::size_t i = 0; i < fragments.size(); ++i) {
        const auto& fragment = fragments[i];
        CHECK(fragment.id == record_id);
        CHECK(fragment.record_size == size);
        CHECK(fragment.record_offset == offset);
        CHECK(fragment.payload.buffer == buffer);
        CHECK(fragment.payload.size == fragment.payload.bytes().size());
        CHECK(fragment.first == (i == 0));
        CHECK(fragment.last == (i + 1 == fragments.size()));
        offset += fragment.payload.size;
    }
    CHECK(offset == size);
}

} // namespace

TEST_CASE("network loopback delivers ordered shared-buffer records once") {
    Loopback stack({1, 8, 8, 32, 8}, kPeerKey);
    open_link(stack);
    auto copies = std::make_shared<BufferCopyCounter>();
    BufferHandle shared = make_text("ax1b2y", copies);
    std::array<std::byte, 1> probe;
    CHECK(slice(shared, 0, 1).copy_to(probe));
    CHECK(copies->payload_bytes_copied.load() == 1);
    copies->payload_bytes_copied.store(0);
    std::array<Record, 6> sent{
        Record{TrafficKind::State, DeliveryRule::Ordered, 7, 0, slice(shared, 0, 1)},
        Record{TrafficKind::Stream, DeliveryRule::Ordered, 5, 0, slice(shared, 1, 1)},
        Record{TrafficKind::Event, DeliveryRule::Ordered, 9, 0, slice(shared, 2, 1)},
        Record{TrafficKind::State, DeliveryRule::Ordered, 7, 0, slice(shared, 3, 1)},
        Record{TrafficKind::Event, DeliveryRule::Ordered, 9, 0, slice(shared, 4, 1)},
        Record{TrafficKind::Stream, DeliveryRule::Ordered, 5, 0, slice(shared, 5, 1)},
    };
    SendResult accepted = stack.send(kLink, sent);
    REQUIRE(accepted.code == SendCode::Accepted);
    CHECK(accepted.accepted_records == sent.size());
    auto received = pump_all(stack, kLink);
    REQUIRE(received.size() == sent.size());
    CHECK(received[0].traffic == TrafficKind::Event);
    CHECK(received[1].traffic == TrafficKind::Event);
    CHECK(received[2].traffic == TrafficKind::State);
    CHECK(received[3].traffic == TrafficKind::Stream);
    CHECK(received[4].traffic == TrafficKind::State);
    CHECK(received[5].traffic == TrafficKind::Stream);
    CHECK(text(received[0].payload) == "1");
    CHECK(text(received[1].payload) == "2");
    CHECK(text(received[2].payload) == "a");
    CHECK(text(received[3].payload) == "x");
    CHECK(text(received[4].payload) == "b");
    CHECK(text(received[5].payload) == "y");
    for (const auto& fragment : received) {
        CHECK(fragment.first);
        CHECK(fragment.last);
        CHECK(fragment.payload.buffer == shared);
    }
    CHECK(stack.receive(kLink, received).code == ReceiveCode::Empty);
    CHECK(copies->payload_bytes_copied.load() == 0);
}

TEST_CASE("network loopback accepts a record larger than the in-flight limit and returns complete fragments") {
    constexpr std::size_t kSize = 4 * 1024 * 1024;
    constexpr std::size_t kFragment = 64 * 1024;
    Loopback stack({1, 2, 4, kFragment, 8}, kPeerKey);
    open_link(stack);
    auto copies = std::make_shared<BufferCopyCounter>();
    BufferHandle large = make_filled(kSize, std::byte{0x5a}, copies);
    Record sent{TrafficKind::Stream, DeliveryRule::Ordered, 5, 0, full(large)};
    REQUIRE(sent.payload.size > kFragment);
    CHECK(stack.send(kLink, std::span<const Record>(&sent, 1)).code == SendCode::Accepted);
    REQUIRE(stack.pump(kLink, 1).fragments == 1);
    CHECK(stack.receive(kLink, std::span<RecordFragment>{}).code == ReceiveCode::BufferTooSmall);
    auto received = pump_all(stack, kLink);
    REQUIRE(received.size() == kSize / kFragment);
    check_complete(fragments_for(received, TrafficKind::Stream, 5, 0), large, kSize);
    CHECK(received.front().payload.bytes().front() == std::byte{0x5a});
    CHECK(received.back().payload.bytes().back() == std::byte{0x5a});
    CHECK(copies->payload_bytes_copied.load() == 0);
}

TEST_CASE("network loopback lets events overtake a 256 MiB record between fragments") {
    constexpr std::size_t kSize = 256 * 1024 * 1024;
    constexpr std::size_t kFragment = 1024 * 1024;
    constexpr std::size_t kEvents = 16;
    Loopback stack({1, kEvents + 2, kEvents + 2, kFragment, 32}, kPeerKey);
    open_link(stack);
    auto copies = std::make_shared<BufferCopyCounter>();
    BufferHandle large = make_filled(kSize, std::byte{0x6b}, copies);
    Record big{TrafficKind::Stream, DeliveryRule::Ordered, 3, 0, full(large)};
    REQUIRE(stack.send(kLink, std::span<const Record>(&big, 1)).code == SendCode::Accepted);
    PumpResult first = stack.pump(kLink, 1);
    REQUIRE(first.fragments == 1);
    CHECK(first.bytes == kFragment);
    std::array<RecordFragment, 1> first_piece;
    const std::string event_text = "0123456789abcdef";
    BufferHandle event_buffer = make_text(event_text, copies);
    std::array<Record, kEvents> events;
    for (std::size_t i = 0; i < kEvents; ++i)
        events[i] = {TrafficKind::Event, DeliveryRule::Ordered, 9, 0, slice(event_buffer, i, 1)};
    REQUIRE(stack.send(kLink, events).code == SendCode::Accepted);
    CHECK(stack.pump(kLink, 1).fragments == 0);
    ReceiveResult first_read = stack.receive(kLink, first_piece);
    REQUIRE(first_read.code == ReceiveCode::Data);
    CHECK(first_piece[0].traffic == TrafficKind::Stream);
    CHECK(first_piece[0].first);
    CHECK(!first_piece[0].last);
    CHECK(first_piece[0].record_offset == 0);
    for (std::size_t i = 0; i < kEvents; ++i) {
        PumpResult event_step = stack.pump(kLink, 1);
        REQUIRE(event_step.fragments == 1);
        CHECK(event_step.records_completed == 1);
        std::array<RecordFragment, 1> received_event;
        ReceiveResult received = stack.receive(kLink, received_event);
        REQUIRE(received.code == ReceiveCode::Data);
        REQUIRE(received.fragments == 1);
        CHECK(received_event[0].traffic == TrafficKind::Event);
        CHECK(received_event[0].first);
        CHECK(received_event[0].last);
        CHECK(received_event[0].payload.buffer == event_buffer);
        CHECK(text(received_event[0].payload) == event_text.substr(i, 1));
        CHECK(stack.stats(kLink).records_completed == i + 1);
    }

    std::vector<RecordFragment> big_fragments{first_piece[0]};
    for (;;) {
        PumpResult pumped = stack.pump(kLink, 64);
        std::array<RecordFragment, 64> pieces;
        ReceiveResult read = stack.receive(kLink, pieces);
        for (std::size_t i = 0; i < read.fragments; ++i)
            if (pieces[i].traffic == TrafficKind::Stream) big_fragments.push_back(std::move(pieces[i]));
        if (!pumped.fragments && !read.fragments) break;
    }
    check_complete(big_fragments, large, kSize);
    CHECK(stack.stats(kLink).fragments_sent == kSize / kFragment + kEvents);
    CHECK(copies->payload_bytes_copied.load() == 0);
}

TEST_CASE("network loopback replaces an unsent big stream record and finishes a partly sent one") {
    constexpr std::size_t kFragment = 1024;
    Loopback stack({1, 4, 4, kFragment, 8}, kPeerKey);
    open_link(stack);
    BufferHandle old_large = make_filled(8 * kFragment, std::byte{0x31});
    BufferHandle replacement = make_text("new");
    Record old_record{TrafficKind::Stream, DeliveryRule::LatestOnly, 11, 7, full(old_large)};
    Record new_record{TrafficKind::Stream, DeliveryRule::LatestOnly, 11, 7, full(replacement)};
    REQUIRE(stack.send(kLink, std::span<const Record>(&old_record, 1)).code == SendCode::Accepted);
    SendResult replaced = stack.send(kLink, std::span<const Record>(&new_record, 1));
    REQUIRE(replaced.code == SendCode::Accepted);
    CHECK(replaced.replaced_records == 1);
    auto received = pump_all(stack, kLink);
    REQUIRE(received.size() == 1);
    CHECK(received[0].payload.buffer == replacement);
    CHECK(received[0].payload.size == replacement->size());

    BufferHandle partly_sent = make_filled(3 * kFragment, std::byte{0x42});
    Record first{TrafficKind::Stream, DeliveryRule::LatestOnly, 12, 8, full(partly_sent)};
    REQUIRE(stack.send(kLink, std::span<const Record>(&first, 1)).code == SendCode::Accepted);
    REQUIRE(stack.pump(kLink, 1).fragments == 1);
    std::array<RecordFragment, 1> first_piece;
    REQUIRE(stack.receive(kLink, first_piece).fragments == 1);
    CHECK(first_piece[0].first);
    CHECK(!first_piece[0].last);
    Record newest{TrafficKind::Stream, DeliveryRule::LatestOnly, 12, 8, full(replacement)};
    SendResult appended = stack.send(kLink, std::span<const Record>(&newest, 1));
    REQUIRE(appended.code == SendCode::Accepted);
    CHECK(appended.replaced_records == 0);
    auto remainder = pump_all(stack, kLink);
    REQUIRE(remainder.size() == 3);
    CHECK(remainder[0].id == first_piece[0].id);
    CHECK(remainder[0].payload.buffer == partly_sent);
    CHECK(remainder[0].record_offset == kFragment);
    CHECK(!remainder[0].first);
    CHECK(!remainder[0].last);
    CHECK(remainder[1].id == first_piece[0].id);
    CHECK(remainder[1].payload.buffer == partly_sent);
    CHECK(remainder[1].record_offset == 2 * kFragment);
    CHECK(!remainder[1].first);
    CHECK(remainder[1].last);
    CHECK(remainder[2].id != first_piece[0].id);
    CHECK(remainder[2].payload.buffer == replacement);
    CHECK(remainder[2].first);
    CHECK(remainder[2].last);
}

TEST_CASE("network loopback applies the same Stack contract to iPad, node and device links") {
    Loopback stack({3, 8, 4, 128, 16}, kPeerKey);
    const std::array<std::array<std::byte, 1>, 3> endpoints{
        std::array<std::byte, 1>{std::byte{1}}, std::array<std::byte, 1>{std::byte{2}}, std::array<std::byte, 1>{std::byte{3}}};
    auto copies = std::make_shared<BufferCopyCounter>();
    BufferHandle payload = make_text("shared", copies);
    std::array<Record, 3> records{
        Record{TrafficKind::State, DeliveryRule::Ordered, 1, 0, full(payload)},
        Record{TrafficKind::Event, DeliveryRule::Ordered, 2, 0, full(payload)},
        Record{TrafficKind::Stream, DeliveryRule::Ordered, 3, 0, full(payload)},
    };
    for (LinkId link = 1; link <= 3; ++link) {
        open_link(stack, link, endpoints[link - 1]);
        REQUIRE(stack.send(link, records).code == SendCode::Accepted);
        auto fragments = pump_all(stack, link);
        REQUIRE(fragments.size() == records.size());
        CHECK(fragments[0].traffic == TrafficKind::Event);
        CHECK(fragments[1].traffic == TrafficKind::State);
        CHECK(fragments[2].traffic == TrafficKind::Stream);
        for (const auto& fragment : fragments) CHECK(fragment.payload.buffer == payload);
    }
    CHECK(copies->payload_bytes_copied.load() == 0);
}

TEST_CASE("network loopback never coalesces events") {
    Loopback stack({1, 4, 4, 32, 8}, kPeerKey);
    open_link(stack);
    BufferHandle first = make_text("one");
    BufferHandle second = make_text("two");
    std::array<Record, 2> events{
        Record{TrafficKind::Event, DeliveryRule::LatestOnly, 1, 7, full(first)},
        Record{TrafficKind::Event, DeliveryRule::LatestOnly, 1, 7, full(second)},
    };
    CHECK(stack.send(kLink, events).code == SendCode::InvalidRecord);
    CHECK(stack.pump(kLink, 1).fragments == 0);
    std::array<RecordFragment, 1> received;
    CHECK(stack.receive(kLink, received).code == ReceiveCode::Empty);
}

TEST_CASE("network loopback reports bounded backpressure without losing accepted records") {
    Loopback stack({1, 2, 2, 3, 8}, kPeerKey);
    open_link(stack);
    BufferHandle a = make_text("ab");
    BufferHandle b = make_text("c");
    BufferHandle c = make_text("e");
    std::array<Record, 2> sent{
        Record{TrafficKind::State, DeliveryRule::Ordered, 1, 0, full(a)},
        Record{TrafficKind::Stream, DeliveryRule::Ordered, 2, 0, full(b)},
    };
    REQUIRE(stack.send(kLink, sent).code == SendCode::Accepted);
    Record event{TrafficKind::Event, DeliveryRule::Ordered, 1, 0, full(c)};
    SendResult blocked = stack.send(kLink, std::span<const Record>(&event, 1));
    CHECK(blocked.code == SendCode::Backpressured);
    CHECK(blocked.accepted_records == 0);

    auto received = pump_all(stack, kLink);
    REQUIRE(received.size() == 2);
    CHECK(text(received[0].payload) == "ab");
    CHECK(text(received[1].payload) == "c");
    CHECK(stack.send(kLink, std::span<const Record>(&event, 1)).code == SendCode::Accepted);
    auto event_fragments = pump_all(stack, kLink);
    REQUIRE(event_fragments.size() == 1);
    CHECK(text(event_fragments[0].payload) == "e");
}

TEST_CASE("network loopback refuses non-empty records before acceptance when the fragment window is zero") {
    Loopback stack({1, 2, 2, 0, 8}, kPeerKey);
    open_link(stack);
    BufferHandle payload = make_text("x");
    Record record{TrafficKind::State, DeliveryRule::Ordered, 1, 0, full(payload)};
    SendResult blocked = stack.send(kLink, std::span<const Record>(&record, 1));
    CHECK(blocked.code == SendCode::Backpressured);
    CHECK(blocked.accepted_records == 0);
    CHECK(stack.pump(kLink, 1).fragments == 0);
    std::array<RecordFragment, 1> received;
    CHECK(stack.receive(kLink, received).code == ReceiveCode::Empty);
}

TEST_CASE("network loopback bounds the number of open links") {
    Loopback stack({1, 2, 2, 32, 8}, kPeerKey);
    open_link(stack);
    const std::array<std::byte, 1> other_endpoint{std::byte{9}};
    CHECK(stack.apply({LinkIntentKind::Open, 2, other_endpoint}) == IntentResult::Backpressured);
    std::array<LinkStatus, 1> statuses;
    CHECK(stack.poll_status(statuses) == 0);
}

TEST_CASE("network loopback bounds the number of open links") {
    Loopback stack({1, 2, 2, 32, 8}, kPeerKey);
    open_link(stack);
    const std::array<std::byte, 1> other_endpoint{std::byte{9}};
    CHECK(stack.apply({LinkIntentKind::Open, 2, other_endpoint}) == IntentResult::Backpressured);
    std::array<LinkStatus, 1> statuses;
    CHECK(stack.poll_status(statuses) == 0);
}

TEST_CASE("network loopback reports candidate, link status, error and recovery") {
    Loopback stack({1, 2, 2, 32, 8}, kPeerKey);
    CHECK(stack.apply({LinkIntentKind::Open, kLink, kEndpoint}) == IntentResult::Accepted);
    std::array<LinkStatus, 4> statuses;
    REQUIRE(stack.poll_status(statuses) == 2);
    CHECK(statuses[0].kind == LinkStatusKind::Candidate);
    REQUIRE(statuses[0].peer_key.size() == kPeerKey.size());
    CHECK(std::equal(statuses[0].peer_key.begin(), statuses[0].peer_key.end(), kPeerKey.begin()));
    CHECK(statuses[1].kind == LinkStatusKind::Up);

    BufferHandle queued_buffer = make_text("kept");
    Record queued{TrafficKind::Event, DeliveryRule::Ordered, 4, 0, full(queued_buffer)};
    REQUIRE(stack.send(kLink, std::span<const Record>(&queued, 1)).code == SendCode::Accepted);
    REQUIRE(stack.set_link_up(kLink, false));
    REQUIRE(stack.poll_status(statuses) == 1);
    CHECK(statuses[0].kind == LinkStatusKind::Down);
    CHECK(stack.pump(kLink, 1).fragments == 0);
    CHECK(stack.send(kLink, std::span<const Record>(&queued, 1)).code == SendCode::LinkDown);
    CHECK(stack.apply({LinkIntentKind::Close, kLink, {}}) == IntentResult::Backpressured);

    REQUIRE(stack.set_link_up(kLink, true));
    REQUIRE(stack.poll_status(statuses) == 2);
    CHECK(statuses[0].kind == LinkStatusKind::Candidate);
    CHECK(statuses[1].kind == LinkStatusKind::Up);
    auto received = pump_all(stack, kLink);
    REQUIRE(received.size() == 1);
    CHECK(received[0].payload.buffer == queued_buffer);
    CHECK(stack.apply({LinkIntentKind::Close, kLink, {}}) == IntentResult::Accepted);
    REQUIRE(stack.poll_status(statuses) == 1);
    CHECK(statuses[0].kind == LinkStatusKind::Down);
}

TEST_CASE("network loopback reports a key-proof error and retains status until polled") {
    Loopback stack({1, 2, 2, 8, 2}, {});
    CHECK(stack.apply({LinkIntentKind::Open, kLink, kEndpoint}) == IntentResult::Rejected);
    std::array<LinkStatus, 1> status;
    REQUIRE(stack.poll_status(status) == 1);
    CHECK(status[0].kind == LinkStatusKind::Error);
    CHECK(status[0].error == LinkError::KeyProofFailed);
}
