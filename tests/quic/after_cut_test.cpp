#include <chrono>

#include "support.hpp"

using namespace quic_test;

TEST_CASE("quic: small records flow both ways after seven seconds without network") {
    Pair pair(as_shipped, as_shipped);
    UdpRelay relay(address_of(*pair.server));
    pair.dial_address = relay.address();
    pair.connect();
    const auto send_both = [&] {
        const Record up = event_record(), down = event_record();
        CHECK(pair.client->send(Pair::kLink, std::span<const Record>(&up, 1)).accepted_records == 1);
        CHECK(pair.server->send(pair.server_side->link, std::span<const Record>(&down, 1)).accepted_records == 1);
    };
    send_both();
    REQUIRE(pair.wait([&] { return !pair.server_side->sink.event_times.empty() && !pair.client_side->sink.event_times.empty(); }, 5000));
    relay.block(true);
    REQUIRE(relay.refuse(true));
    auto next = std::chrono::steady_clock::now();
    const auto end = next + std::chrono::seconds(7);
    pair.wait([&] {
        const auto now = std::chrono::steady_clock::now();
        if (now >= next) {
            send_both();
            next += std::chrono::seconds(1);
        }
        return now >= end;
    }, 7100);
    REQUIRE(relay.refuse(false));
    relay.block(false);
    const auto back = now_ns();
    send_both();
    const auto arrived = [back](const Sink& sink) { return !sink.event_times.empty() && sink.event_times.back().first >= back; };
    pair.wait([&] { return arrived(pair.server_side->sink) && arrived(pair.client_side->sink); }, 5000);
    CHECK(arrived(pair.server_side->sink));
    CHECK(arrived(pair.client_side->sink));
}
