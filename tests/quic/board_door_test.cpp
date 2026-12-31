#include <chrono>
#include <thread>

#include "support.hpp"

using namespace quic_test;

namespace {

template <typename Config>
void name_board(Config& config, std::uint64_t board) {
    if constexpr (requires { config.board = board; }) config.board = board;
}

} // namespace

TEST_CASE("quic: a different board with the same machine identity cannot replace a live link") {
    QuicConfig server = make_config(make_identity("door-server"), {"127.0.0.1:0"});
    QuicConfig right = make_config(make_identity("door-machine"));
    QuicConfig wrong = make_config(make_identity("door-machine"));
    name_board(server, 1);
    name_board(right, 1);
    name_board(wrong, 2);
    QuicStack listener(std::move(server)), good(std::move(right)), other(std::move(wrong));
    REQUIRE(good.key() == other.key());
    const LinkId incoming = QuicStack::reach_link(good.key(), false), outgoing = QuicStack::reach_link(listener.key(), true);
    Side at_listener(listener, incoming), at_good(good, outgoing), at_other(other, outgoing);
    REQUIRE(listener.reach(good.key(), {}, false) == IntentResult::Accepted);
    const std::vector<std::string> address{address_of(listener)};
    REQUIRE(good.reach(listener.key(), address, true) == IntentResult::Accepted);
    REQUIRE(wait_until([&] { at_listener.pump(); at_good.pump(); return at_listener.ups && at_good.ups; }, 10000));
    const auto before = good.link_stats(outgoing);
    REQUIRE(before);
    REQUIRE(other.reach(listener.key(), address, true) == IntentResult::Accepted);
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (std::chrono::steady_clock::now() < until) {
        at_listener.pump();
        at_good.pump();
        at_other.pump();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    CHECK(at_listener.downs == 0);
    CHECK(at_listener.ups == 1);
    CHECK(at_good.downs == 0);
    CHECK(at_other.last_error != LinkError::VersionMismatch);
    const auto after = good.link_stats(outgoing);
    REQUIRE(after);
    CHECK(after->connections == before->connections);
    const Record event = event_record();
    REQUIRE(good.send(outgoing, std::span<const Record>(&event, 1)).accepted_records == 1);
    CHECK(wait_until([&] { at_listener.pump(); at_good.pump(); return !at_listener.sink.event_times.empty(); }, 5000));
}
