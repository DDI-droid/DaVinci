#include <cstdio>

#include "support.hpp"

using namespace quic_test;

namespace {

std::vector<Record> events(std::size_t count) {
    std::vector<Record> records;
    for (std::size_t i = 0; i < count; ++i) records.push_back(event_record());
    return records;
}

SendResult send_all(QuicStack& stack, LinkId link, const std::vector<Record>& records) { return stack.send(link, std::span<const Record>(records)); }

} // namespace

TEST_CASE("quic: a dialer and a listener connect and each learns the other's key") {
    Pair pair;
    pair.connect();
    CHECK(QuicStack::is_inbound(pair.server_side->link));
    CHECK(pair.client_side->link == Pair::kLink);
    CHECK_FALSE(pair.server_side->peer_key.empty());
    CHECK_FALSE(pair.client_side->peer_key.empty());
    CHECK(pair.server_side->errors == 0);
    CHECK(pair.client_side->errors == 0);
    const auto client_stats = pair.client->link_stats(Pair::kLink);
    REQUIRE(client_stats.has_value());
    CHECK(client_stats->own_epoch != 0);
    CHECK(client_stats->connections == 1);
}

TEST_CASE("quic: events and big records cross in both directions on one connection") {
    Pair pair;
    pair.connect();
    const LinkId back = pair.server_side->link;
    std::vector<Record> forward_events = events(100);
    std::vector<Record> backward_events = events(100);
    REQUIRE(send_all(*pair.client, Pair::kLink, forward_events).accepted_records == 100);
    REQUIRE(send_all(*pair.server, back, backward_events).accepted_records == 100);
    Record up = data_record(3, 1, 4 * kMiB);
    Record down = data_record(5, 1, 2 * kMiB);
    const SendResult up_result = pair.client->send(Pair::kLink, std::span<const Record>(&up, 1));
    const SendResult down_result = pair.server->send(back, std::span<const Record>(&down, 1));
    REQUIRE(up_result.code == SendCode::Accepted);
    REQUIRE(down_result.code == SendCode::Accepted);
    const bool all = pair.wait(
        [&] {
            return pair.server_side->sink.done.count(up_result.first_id) && pair.client_side->sink.done.count(down_result.first_id) &&
                   pair.server_side->sink.event_delay_us.size() == 100 && pair.client_side->sink.event_delay_us.size() == 100;
        },
        30000);
    const auto client_stats = pair.client->link_stats(Pair::kLink);
    const auto server_stats = pair.server->link_stats(back);
    std::printf("DIAG up_done=%d down_done=%d server_events=%zu client_events=%zu client_held=%llu server_held=%llu client_streams=%llu server_streams=%llu\n",
                int(pair.server_side->sink.done.count(up_result.first_id)), int(pair.client_side->sink.done.count(down_result.first_id)),
                pair.server_side->sink.event_delay_us.size(), pair.client_side->sink.event_delay_us.size(),
                static_cast<unsigned long long>(client_stats->held_records), static_cast<unsigned long long>(server_stats->held_records),
                static_cast<unsigned long long>(client_stats->streams_opened), static_cast<unsigned long long>(server_stats->streams_opened));
    REQUIRE(all);
    CHECK(pair.server_side->sink.corrupt == 0);
    CHECK(pair.client_side->sink.corrupt == 0);
    CHECK(pair.server_side->sink.done[up_result.first_id] == 1);
    CHECK(pair.client_side->sink.done[down_result.first_id] == 1);
    CHECK(pair.server_side->sink.aborts.empty());
    CHECK(pair.client_side->sink.aborts.empty());
}

TEST_CASE("quic: intents report the contract's errors") {
    Pair pair;
    const std::vector<std::byte> bad = bytes_of("not an address");
    CHECK(pair.client->apply(LinkIntent{LinkIntentKind::Open, 7, std::span<const std::byte>(bad)}) == IntentResult::Rejected);
    CHECK(pair.client->apply(LinkIntent{LinkIntentKind::Close, 99, {}}) == IntentResult::Rejected);
    Record record = data_record(1, 1, 100);
    CHECK(pair.client->send(99, std::span<const Record>(&record, 1)).code == SendCode::UnknownLink);
    std::array<LinkStatus, 8> statuses;
    const std::size_t count = pair.client->poll_status(statuses);
    REQUIRE(count == 2);
    CHECK(statuses[0].kind == LinkStatusKind::Error);
    CHECK(statuses[0].error == LinkError::InvalidIntent);
    CHECK(statuses[1].error == LinkError::UnknownLink);

    pair.connect();
    const std::vector<std::byte> other = bytes_of("127.0.0.1:9");
    CHECK(pair.client->apply(LinkIntent{LinkIntentKind::Open, Pair::kLink, std::span<const std::byte>(other)}) == IntentResult::Rejected);
    pair.pump();
    CHECK(pair.client_side->last_error == LinkError::EndpointChanged);
}

TEST_CASE("quic: a close waits for the records and then ends the link") {
    Pair pair;
    pair.connect();
    Record record = data_record(2, 1, 3 * kMiB);
    const SendResult sent = pair.client->send(Pair::kLink, std::span<const Record>(&record, 1));
    REQUIRE(sent.code == SendCode::Accepted);
    CHECK(pair.client->apply(LinkIntent{LinkIntentKind::Close, Pair::kLink, {}}) == IntentResult::Backpressured);
    REQUIRE(pair.wait([&] { return pair.server_side->sink.done.count(sent.first_id) != 0; }, 20000));
    REQUIRE(pair.wait([&] { return pair.client->apply(LinkIntent{LinkIntentKind::Close, Pair::kLink, {}}) == IntentResult::Accepted; }, 10000));
    REQUIRE(pair.wait([&] { return pair.client_side->downs >= 1 && pair.server_side->downs >= 1; }, 10000));
    CHECK(pair.client->send(Pair::kLink, std::span<const Record>(&record, 1)).code == SendCode::UnknownLink);
}
