// How a side that dials finds its peer at whichever address works: by probes, which a stack that listens answers whoever asks.
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "davinci/net/quic/udp.hpp"
#include "support.hpp"

namespace quic_test {
namespace {

using Clock = std::chrono::steady_clock;

// A stack that listens and one that dials it by its key; a listener paired with the dialer reaches it too, as a main node does its machines.
struct Reaching {
    QuicStack listener;
    QuicStack dialer;
    const LinkId link;
    Side dialer_side;
    Side listener_side;

    Reaching(QuicConfig listening, QuicConfig dialing, bool paired)
        : listener(std::move(listening)),
          dialer(std::move(dialing)),
          link(QuicStack::reach_link(listener.key(), true)),
          dialer_side(dialer, link),
          listener_side(listener, QuicStack::reach_link(dialer.key(), false)) {
        if (paired) REQUIRE(listener.reach(dialer.key(), std::span<const std::string>(), false) == IntentResult::Accepted);
    }
    void dial(const std::vector<std::string>& at) { REQUIRE(dialer.reach(listener.key(), at, true) == IntentResult::Accepted); }
};

TEST_CASE("quic reach: a stack that listens answers the probe of a machine it does not know with the start of its own key, in as many bytes, and keeps nothing of it; an answer gets none") {
    QuicStack listener(make_config(make_identity("reach-listener"), {"127.0.0.1:0"}));
    sockaddr_storage to{};
    REQUIRE(quic::parse_address(address_of(listener), to));
    const int asker = ::socket(AF_INET, SOCK_DGRAM, 0);
    REQUIRE(asker >= 0);
    const timeval patience{2, 0};
    ::setsockopt(asker, SOL_SOCKET, SO_RCVTIMEO, &patience, sizeof(patience));
    std::array<std::uint8_t, 20> probe{0x00, 0x01, 0x00, 0x00, 0x21, 0x12, 0xA4, 0x42};
    std::array<std::uint8_t, 64> answer{};
    const auto ask = [&] {
        REQUIRE(::sendto(asker, probe.data(), probe.size(), 0, reinterpret_cast<const sockaddr*>(&to), sizeof(sockaddr_in)) == ssize_t(probe.size()));
        return ::recv(asker, answer.data(), answer.size(), 0);
    };
    CHECK(ask() == ssize_t(probe.size()));
    CHECK(answer[0] == 0x01);
    std::string named;
    for (std::size_t i = 8; i < probe.size(); ++i) {
        char hex[3];
        std::snprintf(hex, sizeof(hex), "%02x", answer[i]);
        named += hex;
    }
    CHECK(named == listener.key().substr(0, named.size()));
    probe[0] = 0x01;
    CHECK(ask() < 0);
    ::close(asker);
    CHECK(listener.totals().connections == 0);
    LinkStatus status;
    CHECK(listener.poll_status(std::span<LinkStatus>(&status, 1)) == 0);
}

TEST_CASE("quic reach: a dialer comes up at once though the listener has just answered a machine that is gone") {
    Pair pair([](QuicConfig& config) { config.own_thread = false; });
    const std::string at = address_of(*pair.server);
    sockaddr_storage to{};
    REQUIRE(quic::parse_address(at, to));
    const int gone = ::socket(AF_INET, SOCK_DGRAM, 0);
    REQUIRE(gone >= 0);
    const std::array<std::uint8_t, 20> probe{0x00, 0x01, 0x00, 0x00, 0x21, 0x12, 0xA4, 0x42};
    REQUIRE(::sendto(gone, probe.data(), probe.size(), 0, reinterpret_cast<const sockaddr*>(&to), sizeof(sockaddr_in)) == ssize_t(probe.size()));
    ::close(gone);
    const std::vector<std::byte> endpoint = bytes_of(at);
    REQUIRE(pair.client->apply(LinkIntent{LinkIntentKind::Open, Pair::kLink, std::span<const std::byte>(endpoint)}) == IntentResult::Accepted);
    REQUIRE(wait_until([&] { return pair.client->totals().segments_sent > 0; }, int(10000 * kSlowdown)));
    // Now the listener reads both in one go, and its answer to the first is refused before it answers the second.
    const auto began = Clock::now();
    REQUIRE(pair.wait(
        [&] {
            pair.server->step(std::chrono::microseconds(0));
            return pair.client_side->ups >= 1;
        },
        int(10000 * kSlowdown)));
    const double ms = std::chrono::duration<double, std::milli>(Clock::now() - began).count();
    MESSAGE("up after " << ms << " ms");
    CHECK(ms < 200 * kSlowdown);
}

TEST_CASE("quic reach: a peer far away that answers at two addresses is dialed at the first it is heard from until that attempt ends, so it comes up") {
    for (const bool paired : {true, false}) {
        CAPTURE(paired);
        QuicConfig listening = make_config(make_identity("reach-listener"), {"127.0.0.1:0"});
        listening.own_thread = false;
        Reaching r(std::move(listening), make_config(make_identity("reach-dialer")), paired);
        UdpRelay one(address_of(r.listener)), other(address_of(r.listener));
        r.dial({one.address(), other.address()});
        // The listener looks at the network this seldom, so every answer of its takes as long as over a slow round trip.
        constexpr auto kRound = std::chrono::milliseconds(150);
        auto next = Clock::now();
        const bool came_up = wait_until(
            [&] {
                if (Clock::now() >= next) {
                    next = Clock::now() + kRound;
                    for (int i = 0; i < 2; ++i) r.listener.step(std::chrono::microseconds(0));
                    r.listener_side.pump();
                }
                r.dialer_side.pump();
                return r.dialer_side.ups >= 1;
            },
            int(10000 * kSlowdown));
        const auto stats = r.dialer.link_stats(r.link);
        REQUIRE(stats);
        INFO(stats->path_history);
        CHECK(came_up);
    }
}

TEST_CASE("quic reach: a dialer whose peer turns it away waits longer after each attempt, though the peer goes on answering its probes") {
    // The last one's peer takes longer to check the dialer's key than an attempt waits, so every other attempt ends before it is turned away.
    for (const std::pair<bool, bool>& how : {std::pair{true, false}, std::pair{false, false}, std::pair{false, true}}) {
        const bool paired = how.first, slow_key = how.second;
        CAPTURE(paired);
        CAPTURE(slow_key);
        QuicConfig newer = make_config(make_identity("reach-dialer"));
        newer.network_version = kNetworkVersion + 1;
        QuicConfig listening = make_config(make_identity("reach-listener"), {"127.0.0.1:0"});
        if (slow_key) {
            listening.accept_peer = [](std::span<const std::byte>) {
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
                return true;
            };
        }
        Reaching r(std::move(listening), std::move(newer), paired);
        r.dial({address_of(r.listener)});
        std::string last_close, ends;
        int attempts = 0, turned_away = 0;
        const auto start = Clock::now();
        for (const auto until = start + std::chrono::seconds(3); Clock::now() < until; std::this_thread::sleep_for(std::chrono::milliseconds(1))) {
            r.dialer_side.pump();
            r.listener_side.pump();
            const auto stats = r.dialer.link_stats(r.link);
            REQUIRE(stats);
            // Each attempt's end is told with its own packet counts.
            if (stats->last_close == last_close) continue;
            last_close = stats->last_close;
            ++attempts;
            turned_away += stats->last_failure.find("key hook") == std::string::npos;
            const auto at = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start);
            ends += "\n" + std::to_string(at.count()) + " ms: " + last_close;
        }
        MESSAGE("attempts in three seconds: " << attempts << ", turned away: " << turned_away);
        INFO("how each attempt ended:" << ends);
        CHECK(r.dialer_side.last_error == LinkError::VersionMismatch);
        CHECK(turned_away >= 3);
        CHECK(turned_away <= 12);
    }
}

TEST_CASE("quic reach: a dialer that was turned away, then paused, goes to where it hears its peer once it is back, though the address before is silent") {
    QuicConfig newer = make_config(make_identity("reach-listener"), {"127.0.0.1:0"});
    newer.network_version = kNetworkVersion + 1;
    const QuicStack before(std::move(newer));
    UdpRelay old(address_of(before));
    QuicStack dialer(make_config(make_identity("reach-dialer")));
    Side side(dialer, QuicStack::reach_link(before.key(), true));
    REQUIRE(dialer.reach(before.key(), std::vector<std::string>{old.address()}, true) == IntentResult::Accepted);
    REQUIRE(wait_until(
        [&] {
            side.pump();
            return side.last_error == LinkError::VersionMismatch;
        },
        int(5000 * kSlowdown)));
    dialer.pause();
    old.block(true);

    const QuicStack now(make_config(make_identity("reach-listener"), {"127.0.0.1:0"}));
    REQUIRE(dialer.reach(now.key(), std::vector<std::string>{old.address(), address_of(now)}, true) == IntentResult::Accepted);
    dialer.unpause();
    // Less than the handshake time that a dial to the silent address takes.
    CHECK(wait_until(
        [&] {
            side.pump();
            return side.ups == 1;
        },
        2000));
}

} // namespace
} // namespace quic_test
