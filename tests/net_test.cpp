#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <string>
#include <string_view>

#include "davinci/net/loopback.hpp"

using namespace dv::net;

namespace {

constexpr LinkId kLink = 1;
constexpr std::array<std::byte, 2> kEndpoint{std::byte{0x01}, std::byte{0x02}};
constexpr std::array<std::byte, 4> kPeerKey{std::byte{0x11}, std::byte{0x22}, std::byte{0x33}, std::byte{0x44}};

std::span<const std::byte> bytes(std::string_view value) {
    return {reinterpret_cast<const std::byte*>(value.data()), value.size()};
}

std::string text(std::span<const std::byte> value) {
    return {reinterpret_cast<const char*>(value.data()), value.size()};
}

void open_link(Loopback& stack) {
    CHECK(stack.apply({LinkIntentKind::Open, kLink, kEndpoint}) == IntentResult::Accepted);
    std::array<LinkStatus, 2> statuses;
    REQUIRE(stack.poll_status(statuses) == 2);
    CHECK(statuses[0].kind == LinkStatusKind::Candidate);
    CHECK(statuses[1].kind == LinkStatusKind::Up);
}

} // namespace

TEST_CASE("network loopback delivers ordered records once and in channel order") {
    Loopback stack({8, 32, 8, 8}, kPeerKey);
    open_link(stack);
    std::array<Record, 4> sent{
        Record{TrafficKind::State, DeliveryRule::Ordered, 7, 0, bytes("a")},
        Record{TrafficKind::State, DeliveryRule::Ordered, 8, 0, bytes("x")},
        Record{TrafficKind::State, DeliveryRule::Ordered, 7, 0, bytes("b")},
        Record{TrafficKind::State, DeliveryRule::Ordered, 8, 0, bytes("y")},
    };
    SendResult accepted = stack.send(kLink, sent);
    REQUIRE(accepted.code == SendCode::Accepted);
    CHECK(accepted.accepted_records == sent.size());

    std::array<Record, 4> received;
    std::array<std::byte, 4> payload;
    ReceiveResult result = stack.receive(kLink, received, payload);
    REQUIRE(result.code == ReceiveCode::Data);
    REQUIRE(result.records == 4);
    CHECK(text(received[0].payload) == "a");
    CHECK(text(received[1].payload) == "x");
    CHECK(text(received[2].payload) == "b");
    CHECK(text(received[3].payload) == "y");
    CHECK(stack.receive(kLink, received, payload).code == ReceiveCode::Empty);
}

TEST_CASE("network loopback leaves a record queued when the receive buffer is too small") {
    Loopback stack({2, 8, 8, 8}, kPeerKey);
    open_link(stack);
    Record sent{TrafficKind::State, DeliveryRule::Ordered, 1, 0, bytes("wide")};
    REQUIRE(stack.send(kLink, std::span<const Record>(&sent, 1)).code == SendCode::Accepted);
    Record received;
    std::array<std::byte, 2> small;
    ReceiveResult result = stack.receive(kLink, std::span<Record>(&received, 1), small);
    CHECK(result.code == ReceiveCode::BufferTooSmall);
    CHECK(result.required_bytes == 4);
    std::array<std::byte, 4> large;
    result = stack.receive(kLink, std::span<Record>(&received, 1), large);
    REQUIRE(result.code == ReceiveCode::Data);
    CHECK(text(received.payload) == "wide");
}

TEST_CASE("network loopback replaces pending latest-only records by traffic channel and key") {
    Loopback stack({1, 4, 8, 8}, kPeerKey);
    open_link(stack);
    Record old_value{TrafficKind::State, DeliveryRule::LatestOnly, 3, 9, bytes("old!")};
    std::array<Record, 2> updates{
        Record{TrafficKind::State, DeliveryRule::LatestOnly, 3, 9, bytes("new")},
        Record{TrafficKind::State, DeliveryRule::LatestOnly, 3, 9, bytes("ok")},
    };
    REQUIRE(stack.send(kLink, std::span<const Record>(&old_value, 1)).code == SendCode::Accepted);
    SendResult replaced = stack.send(kLink, updates);
    REQUIRE(replaced.code == SendCode::Accepted);
    CHECK(replaced.accepted_records == updates.size());
    CHECK(replaced.replaced_records == 2);

    std::array<Record, 2> received;
    std::array<std::byte, 4> payload;
    ReceiveResult result = stack.receive(kLink, received, payload);
    REQUIRE(result.code == ReceiveCode::Data);
    REQUIRE(result.records == 1);
    CHECK(text(received[0].payload) == "ok");
}

TEST_CASE("network loopback prioritizes events over queued state and rejects replaceable events") {
    Loopback stack({4, 128, 8, 8}, kPeerKey);
    open_link(stack);
    std::array<std::byte, 64> large_state;
    large_state.fill(std::byte{0x53});
    Record state{TrafficKind::State, DeliveryRule::Ordered, 1, 0, large_state};
    Record event{TrafficKind::Event, DeliveryRule::Ordered, 1, 0, bytes("e")};
    REQUIRE(stack.send(kLink, std::span<const Record>(&state, 1)).code == SendCode::Accepted);
    REQUIRE(stack.send(kLink, std::span<const Record>(&event, 1)).code == SendCode::Accepted);

    Record received;
    std::array<std::byte, 1> event_payload;
    ReceiveResult result = stack.receive(kLink, std::span<Record>(&received, 1), event_payload);
    REQUIRE(result.code == ReceiveCode::Data);
    CHECK(received.traffic == TrafficKind::Event);
    CHECK(text(received.payload) == "e");

    std::array<std::byte, 64> state_payload;
    result = stack.receive(kLink, std::span<Record>(&received, 1), state_payload);
    REQUIRE(result.code == ReceiveCode::Data);
    CHECK(received.traffic == TrafficKind::State);
    CHECK(received.payload.size() == large_state.size());
    CHECK(std::memcmp(received.payload.data(), large_state.data(), large_state.size()) == 0);

    Record replaceable_event{TrafficKind::Event, DeliveryRule::LatestOnly, 1, 1, bytes("x")};
    CHECK(stack.send(kLink, std::span<const Record>(&replaceable_event, 1)).code == SendCode::InvalidRecord);
    CHECK(stack.receive(kLink, std::span<Record>(&received, 1), state_payload).code == ReceiveCode::Empty);
}

TEST_CASE("network loopback reports bounded backpressure without accepting any part of a batch") {
    Loopback stack({2, 3, 4, 8}, kPeerKey);
    open_link(stack);
    std::array<Record, 2> sent{
        Record{TrafficKind::State, DeliveryRule::Ordered, 1, 0, bytes("ab")},
        Record{TrafficKind::Stream, DeliveryRule::Ordered, 2, 0, bytes("c")},
    };
    REQUIRE(stack.send(kLink, sent).code == SendCode::Accepted);
    Record event{TrafficKind::Event, DeliveryRule::Ordered, 1, 0, bytes("e")};
    SendResult blocked = stack.send(kLink, std::span<const Record>(&event, 1));
    CHECK(blocked.code == SendCode::Backpressured);
    CHECK(blocked.accepted_records == 0);

    std::array<Record, 2> received;
    std::array<std::byte, 3> payload;
    ReceiveResult result = stack.receive(kLink, received, payload);
    REQUIRE(result.code == ReceiveCode::Data);
    REQUIRE(result.records == 2);
    CHECK(text(received[0].payload) == "ab");
    CHECK(text(received[1].payload) == "c");
    CHECK(stack.send(kLink, std::span<const Record>(&event, 1)).code == SendCode::Accepted);
    result = stack.receive(kLink, received, payload);
    REQUIRE(result.code == ReceiveCode::Data);
    REQUIRE(result.records == 1);
    CHECK(text(received[0].payload) == "e");
}

TEST_CASE("network loopback refuses a batch above its configured record limit") {
    Loopback stack({2, 4, 1, 8}, kPeerKey);
    open_link(stack);
    std::array<Record, 2> batch{
        Record{TrafficKind::State, DeliveryRule::Ordered, 1, 0, bytes("a")},
        Record{TrafficKind::State, DeliveryRule::Ordered, 1, 0, bytes("b")},
    };
    SendResult result = stack.send(kLink, batch);
    CHECK(result.code == SendCode::Backpressured);
    CHECK(result.accepted_records == 0);
    std::array<Record, 2> received;
    std::array<std::byte, 2> payload;
    CHECK(stack.receive(kLink, received, payload).code == ReceiveCode::Empty);
}

TEST_CASE("network loopback rejects a multi-record batch atomically when full") {
    Loopback stack({2, 3, 4, 8}, kPeerKey);
    open_link(stack);
    Record first{TrafficKind::State, DeliveryRule::Ordered, 1, 0, bytes("a")};
    REQUIRE(stack.send(kLink, std::span<const Record>(&first, 1)).code == SendCode::Accepted);
    std::array<Record, 2> batch{
        Record{TrafficKind::Event, DeliveryRule::Ordered, 1, 0, bytes("b")},
        Record{TrafficKind::Event, DeliveryRule::Ordered, 1, 0, bytes("c")},
    };
    SendResult blocked = stack.send(kLink, batch);
    CHECK(blocked.code == SendCode::Backpressured);
    CHECK(blocked.accepted_records == 0);
    std::array<Record, 2> received;
    std::array<std::byte, 3> payload;
    ReceiveResult result = stack.receive(kLink, received, payload);
    REQUIRE(result.code == ReceiveCode::Data);
    REQUIRE(result.records == 1);
    CHECK(text(received[0].payload) == "a");
    CHECK(stack.send(kLink, batch).code == SendCode::Accepted);
    result = stack.receive(kLink, received, payload);
    REQUIRE(result.code == ReceiveCode::Data);
    REQUIRE(result.records == 2);
    CHECK(text(received[0].payload) == "b");
    CHECK(text(received[1].payload) == "c");
}

TEST_CASE("network loopback reports candidate, link status, errors and recovery without losing accepted records") {
    Loopback stack({4, 32, 8, 8}, kPeerKey);
    CHECK(stack.apply({LinkIntentKind::Open, kLink, kEndpoint}) == IntentResult::Accepted);
    std::array<LinkStatus, 4> statuses;
    REQUIRE(stack.poll_status(statuses) == 2);
    CHECK(statuses[0].kind == LinkStatusKind::Candidate);
    REQUIRE(statuses[0].peer_key.size() == kPeerKey.size());
    CHECK(std::equal(statuses[0].peer_key.begin(), statuses[0].peer_key.end(), kPeerKey.begin()));
    CHECK(statuses[1].kind == LinkStatusKind::Up);

    Record queued{TrafficKind::Event, DeliveryRule::Ordered, 4, 0, bytes("kept")};
    REQUIRE(stack.send(kLink, std::span<const Record>(&queued, 1)).code == SendCode::Accepted);
    REQUIRE(stack.set_link_up(kLink, false));
    REQUIRE(stack.poll_status(statuses) == 1);
    CHECK(statuses[0].kind == LinkStatusKind::Down);
    CHECK(stack.receive(kLink, std::span<Record>(&queued, 1), std::span<std::byte>{}).code == ReceiveCode::LinkDown);
    CHECK(stack.send(kLink, std::span<const Record>(&queued, 1)).code == SendCode::LinkDown);
    CHECK(stack.apply({LinkIntentKind::Close, kLink, {}}) == IntentResult::Backpressured);

    REQUIRE(stack.set_link_up(kLink, true));
    REQUIRE(stack.poll_status(statuses) == 2);
    CHECK(statuses[0].kind == LinkStatusKind::Candidate);
    CHECK(statuses[1].kind == LinkStatusKind::Up);
    std::array<Record, 1> received;
    std::array<std::byte, 4> payload;
    ReceiveResult result = stack.receive(kLink, received, payload);
    REQUIRE(result.code == ReceiveCode::Data);
    REQUIRE(result.records == 1);
    CHECK(text(received[0].payload) == "kept");
    CHECK(stack.receive(kLink, received, payload).code == ReceiveCode::Empty);
    CHECK(stack.apply({LinkIntentKind::Close, kLink, {}}) == IntentResult::Accepted);
    REQUIRE(stack.poll_status(statuses) == 1);
    CHECK(statuses[0].kind == LinkStatusKind::Down);
}

TEST_CASE("network loopback reports a key-proof error and retains status until polled") {
    Loopback stack({2, 8, 4, 2}, {});
    CHECK(stack.apply({LinkIntentKind::Open, kLink, kEndpoint}) == IntentResult::Rejected);
    std::array<LinkStatus, 1> status;
    REQUIRE(stack.poll_status(status) == 1);
    CHECK(status[0].kind == LinkStatusKind::Error);
    CHECK(status[0].error == LinkError::KeyProofFailed);
}
