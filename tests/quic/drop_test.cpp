// The network goes away for a moment and comes back: what one side goes on sending flows again at once, on the same connection.
#include <cstdio>

#include "support.hpp"

using namespace quic_test;

namespace {

enum class Direction { ToMain, FromMain };

Direction either_direction() {
    Direction direction = Direction::ToMain;
    SUBCASE("from the iPad to the main node") {}
    SUBCASE("from the main node to the iPad") { direction = Direction::FromMain; }
    return direction;
}

// How long after the network is back an event sent since then arrives; events keep their order, so all the earlier ones are there too.
double flows_again_ms(Direction direction, int drop_ms) {
    Pair pair(as_shipped, as_shipped);
    UdpRelay relay(address_of(*pair.server));
    pair.dial_address = relay.address();
    pair.connect();
    const bool to_main = direction == Direction::ToMain;
    QuicStack& sender = to_main ? *pair.client : *pair.server;
    const LinkId link = to_main ? Pair::kLink : pair.server_side->link;
    const Sink& arrived = to_main ? pair.server_side->sink : pair.client_side->sink;
    const auto send_until = [&](auto&& done, int at_most_ms) {
        return pair.wait(
            [&] {
                const Record event = event_record();
                sender.send(link, std::span<const Record>(&event, 1));
                return done();
            },
            at_most_ms);
    };
    const auto arrived_since = [&](std::uint64_t since_ns) { return !arrived.event_times.empty() && arrived.event_times.back().first >= since_ns; };
    const auto never = [] { return false; };

    send_until(never, 200);
    REQUIRE(arrived_since(0));
    relay.block(true);
    send_until(never, drop_ms);
    relay.block(false);
    const std::uint64_t back_ns = now_ns();
    REQUIRE(send_until([&] { return arrived_since(back_ns); }, 20000));
    const double after_ms = double(arrived.event_times.back().second - back_ns) / 1e6;
    std::printf("DROP %s, %d ms without network: traffic flows again after %.0f ms\n", to_main ? "to the main node" : "from the main node", drop_ms, after_ms);
    const auto stats = pair.client->link_stats(Pair::kLink);
    REQUIRE(stats.has_value());
    CHECK(stats->connections == 1);
    return after_ms;
}

} // namespace

TEST_CASE("quic: after half a second without network, what one side goes on sending flows again within a second") {
    CHECK(flows_again_ms(either_direction(), 500) < 1000);
}

// A resend is due at least every sixteenth of the idle timeout, 1.9 s.
TEST_CASE("quic: after three seconds without network, what one side goes on sending flows again within two seconds") {
    CHECK(flows_again_ms(either_direction(), 3000) < 2000);
}
