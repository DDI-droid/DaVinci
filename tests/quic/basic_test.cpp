#include "support.hpp"

#include <chrono>
#include <cstdio>

using namespace quic_test;

namespace {

std::vector<Record> events(std::size_t count) {
    std::vector<Record> records;
    for (std::size_t i = 0; i < count; ++i) records.push_back(event_record());
    return records;
}

SendResult send_all(QuicStack& stack, LinkId link, const std::vector<Record>& records) { return stack.send(link, std::span<const Record>(records)); }

void no_redial(QuicConfig& config) { config.reconnect_min_ms = config.reconnect_max_ms = 60000; }

// A dialer and a listener that can be killed and started again.
struct Restart {
    Pair pair{as_shipped, as_shipped};
    UdpRelay relay{address_of(*pair.server)};

    Restart() {
        pair.dial_address = relay.address();
        pair.connect();
    }

    // Ends the listener as a killed process ends, its goodbye never heard, and starts one with this identity on the same port.
    void listener(const std::string& identity) {
        QuicConfig config = make_config(make_identity(identity), {address_of(*pair.server)});
        as_shipped(config);
        relay.block(true);
        pair.server_side.reset();
        pair.server.reset();
        pair.server = std::make_unique<QuicStack>(std::move(config));
        REQUIRE(pair.server->error().empty());
        pair.server_side = std::make_unique<Side>(*pair.server);
        relay.block(false);
    }

    void send_event() {
        const Record event = event_record();
        pair.client->send(Pair::kLink, std::span<const Record>(&event, 1));
    }

    // The stranger knows nobody, so what it sends are resets, the answer to a connection it does not know.
    void outlives_resets_of(const QuicStack& stranger) {
        REQUIRE(pair.wait(
            [&] {
                send_event();
                return stranger.totals().segments_sent > 0;
            },
            10000));
        CHECK_FALSE(pair.wait(
            [&] {
                send_event();
                return pair.client_side->downs > 0;
            },
            2000));
    }
};

bool server_holds(Pair& pair, std::uint64_t connections) {
    return pair.wait(
        [&] {
            const QuicTotals totals = pair.server->totals();
            return totals.connections == connections && totals.retired_links == 0;
        },
        int(10000 * kSlowdown));
}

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
    REQUIRE(pair.wait(
        [&] {
            return pair.server_side->sink.done.count(up_result.first_id) && pair.client_side->sink.done.count(down_result.first_id) &&
                   pair.server_side->sink.event_delay_us.size() == 100 && pair.client_side->sink.event_delay_us.size() == 100;
        },
        30000));
    CHECK(pair.server_side->sink.corrupt == 0);
    CHECK(pair.client_side->sink.corrupt == 0);
    CHECK(pair.server_side->sink.done[up_result.first_id] == 1);
    CHECK(pair.client_side->sink.done[down_result.first_id] == 1);
    CHECK(pair.server_side->sink.aborts.empty());
    CHECK(pair.client_side->sink.aborts.empty());
}

// After 4,096 records a frame's header can take the last 9 bytes of a packet; a record that grows by a byte each time brings that about.
TEST_CASE("quic: a record whose turn comes with no room left in the packet for its data still arrives") {
    constexpr std::size_t kEarlier = 4200, kPacket = 1500;
    Pair pair;
    pair.connect();
    const Sink& sink = pair.server_side->sink;
    const Record small = data_record(1, 1, 16);
    std::size_t sent = 0;
    REQUIRE(pair.wait(
        [&] {
            while (sent < kEarlier && pair.client->send(Pair::kLink, std::span<const Record>(&small, 1)).accepted_records) ++sent;
            return sink.done.size() == kEarlier;
        },
        60000));
    for (std::size_t more = 0; more < kPacket; ++more) {
        CAPTURE(more);
        REQUIRE(send_all(*pair.client, Pair::kLink, {data_record(1, 1, 20 * kKiB + more), data_record(2, 1, 20 * kKiB)}).accepted_records == 2);
        REQUIRE(pair.wait([&] { return sink.done.size() == kEarlier + 2 * (more + 1); }, int(2000 * kSlowdown)));
    }
    CHECK(sink.corrupt == 0);
}

TEST_CASE("quic: several stacks handshake and carry records at once, each on its own network thread, again after their connections break") {
    constexpr int kPairs = 8;
    std::vector<std::unique_ptr<Pair>> pairs;
    for (int i = 0; i < kPairs; ++i) pairs.push_back(std::make_unique<Pair>());
    for (auto& p : pairs) {
        const std::vector<std::byte> endpoint = bytes_of(address_of(*p->server));
        REQUIRE(p->client->apply(LinkIntent{LinkIntentKind::Open, Pair::kLink, std::span<const std::byte>(endpoint)}) == IntentResult::Accepted);
    }
    auto all = [&](auto&& done) {
        return wait_until(
            [&] {
                bool ok = true;
                for (auto& p : pairs) {
                    p->pump();
                    ok = done(*p) && ok;
                }
                return ok;
            },
            int(30000 * kSlowdown));
    };
    for (int round = 1; round <= 3; ++round) {
        REQUIRE(all([&](Pair& p) {
            const auto stats = p.client->link_stats(Pair::kLink);
            return stats && stats->connections >= std::uint64_t(round) && p.client_side->ups >= 1 && p.server_side->ups >= 1;
        }));
        std::vector<RecordId> sent;
        for (auto& p : pairs) {
            const std::vector<Record> forward = events(20);
            REQUIRE(send_all(*p->client, Pair::kLink, forward).accepted_records == 20);
            Record data = data_record(3, 1, 256 * kKiB);
            const SendResult result = p->client->send(Pair::kLink, std::span<const Record>(&data, 1));
            REQUIRE(result.code == SendCode::Accepted);
            sent.push_back(result.first_id);
        }
        REQUIRE(all([&](Pair& p) { return p.server_side->sink.event_delay_us.size() == size_t(20 * round); }));
        for (size_t i = 0; i < pairs.size(); ++i) {
            REQUIRE(pairs[i]->wait([&] { return pairs[i]->server_side->sink.done.count(sent[i]) != 0; }, int(30000 * kSlowdown)));
            CHECK(pairs[i]->server_side->sink.corrupt == 0);
        }
        if (round < 3)
            for (auto& p : pairs) REQUIRE(QuicStackTesting::break_connection(*p->server, p->server_side->link));
    }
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

// picoquic deletes a listener's connection itself, after the link is freed; under the address sanitizer a report it then makes about the link aborts the run.
TEST_CASE("quic: an inbound link the upper stack ends is freed safely before picoquic deletes its connection") {
    LinkIntentKind how = LinkIntentKind::Close;
    SUBCASE("closed") { how = LinkIntentKind::Close; }
    SUBCASE("abandoned") { how = LinkIntentKind::Abandon; }
    Pair pair({}, no_redial);
    pair.connect();
    const LinkId inbound = pair.server_side->link;
    REQUIRE(server_holds(pair, 1));
    REQUIRE(pair.wait([&] { return pair.server->apply(LinkIntent{how, inbound, {}}) == IntentResult::Accepted; }, 5000));
    REQUIRE(pair.wait([&] { return pair.client_side->downs >= 1; }, int(10000 * kSlowdown)));
    CHECK(server_holds(pair, 0));
    CHECK_FALSE(pair.server->link_stats(inbound).has_value());
}

TEST_CASE("quic: a peer that dials again with the same key replaces its inbound connection, and the old one is closed") {
    Pair pair({}, no_redial);
    pair.connect();
    REQUIRE(server_holds(pair, 1));
    QuicStack again(make_config(make_identity("client")));
    REQUIRE(again.error().empty());
    Side again_side(again, Pair::kLink);
    const std::vector<std::byte> endpoint = bytes_of(address_of(*pair.server));
    REQUIRE(again.apply(LinkIntent{LinkIntentKind::Open, Pair::kLink, std::span<const std::byte>(endpoint)}) == IntentResult::Accepted);
    // Keep-alives hold an unclosed connection up for good; 10 s is under the 15 s idle timeout, so only a close ends it.
    REQUIRE(pair.wait(
        [&] {
            again_side.pump();
            return again_side.ups >= 1 && pair.server_side->ups >= 2 && pair.client_side->downs >= 1;
        },
        10000));
    CHECK(server_holds(pair, 1));
    Record record = data_record(2, 1, 64 * kKiB);
    const SendResult sent = again.send(Pair::kLink, std::span<const Record>(&record, 1));
    REQUIRE(sent.code == SendCode::Accepted);
    CHECK(pair.wait(
        [&] {
            again_side.pump();
            return pair.server_side->sink.done.count(sent.first_id) != 0;
        },
        10000));
}

TEST_CASE("quic: a listener killed and at once started again on the same port with the same key has its dialer back within three seconds if it sends, else soon after its next keep-alive") {
    bool sends = true;
    int within_ms = int(3000 * kSlowdown);
    SUBCASE("the dialer sends") {}
    SUBCASE("the dialer has nothing to send") {
        sends = false;
        within_ms += int(QuicConfig{}.idle_timeout_ms / 3);
    }
    Restart restart;
    restart.listener("server");
    const auto started = std::chrono::steady_clock::now();
    std::string ended; // Kept at the Down: a redial that is refused writes its own.
    REQUIRE(restart.pair.wait(
        [&] {
            if (sends) restart.send_event();
            if (ended.empty() && restart.pair.client_side->downs > 0) ended = restart.pair.client->link_stats(Pair::kLink)->last_close;
            return restart.pair.client_side->ups >= 2;
        },
        60000));
    const double away_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    std::printf("RECONNECT %s: connected again %.0f ms after the listener started again; what ended the connection: %s\n", sends ? "sending" : "silent", away_ms, ended.c_str());
    CHECK(away_ms < within_ms);
    CHECK(ended.find("remote=0x41e") != std::string::npos); // picoquic's code for a stateless reset.
}

TEST_CASE("quic: a listener started on the same port with another key cannot end the connection its dialer had") {
    Restart restart;
    restart.listener("stranger");
    restart.outlives_resets_of(*restart.pair.server);
}

TEST_CASE("quic: a listener with the same key on another port, as another board has, cannot end the connection a dialer has to this one") {
    Restart restart;
    const QuicStack other(make_config(make_identity("server"), {profile().server_host + ":0"}));
    REQUIRE(other.error().empty());
    restart.relay.point_at(address_of(other));
    restart.outlives_resets_of(other);
}
