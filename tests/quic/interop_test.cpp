#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>

#include "support.hpp"

using namespace quic_test;

namespace {

constexpr std::size_t kEvents = 200;
constexpr std::uint64_t kRecordBytes = 8 * kMiB;
constexpr int kValues = 300;

bool read_file(const std::string& path, std::string& text) {
    std::ifstream in(path);
    if (!in) return false;
    std::stringstream whole;
    whole << in.rdbuf();
    text = whole.str();
    return !text.empty();
}

// Written whole under another name and renamed, so the other process never reads half of it.
void write_file(const std::string& path, const std::string& text) {
    const std::string partial = path + ".partial";
    {
        std::ofstream out(partial);
        out << text;
    }
    REQUIRE(std::rename(partial.c_str(), path.c_str()) == 0);
}

} // namespace

// The iPad's build and a node-side stack, in two processes on one machine, as CI runners cannot reach one another: CI starts this case twice, once in the macOS build as the node (it listens) and once in the iOS simulator build as the iPad (it dials), and they meet in DV_QUIC_INTEROP_DIR.
TEST_CASE("quic interop: the iPad's build and a node exchange events, records and latest-only datagrams both ways") {
    const char* role_text = std::getenv("DV_QUIC_INTEROP_ROLE");
    const char* folder_text = std::getenv("DV_QUIC_INTEROP_DIR");
    if (role_text == nullptr || folder_text == nullptr) {
        MESSAGE("runs when CI starts both sides with DV_QUIC_INTEROP_ROLE (node or ipad) and DV_QUIC_INTEROP_DIR");
        return;
    }
    const std::string role = role_text;
    const std::string folder = folder_text;
    const bool node = role == "node";
    REQUIRE((node || role == "ipad"));
    const std::string other = node ? "ipad" : "node";
    QuicStack stack(make_config(make_identity(role), node ? std::vector<std::string>{profile().server_host + ":0"} : std::vector<std::string>{}));
    REQUIRE(stack.error().empty());
    Side side(stack, node ? 0 : 1);
    const auto pump_until = [&](auto&& done, int timeout_ms) {
        return wait_until(
            [&] {
                side.pump();
                return done();
            },
            timeout_ms);
    };
    if (node) {
        write_file(folder + "/node.address", address_of(stack));
    } else {
        std::string address;
        REQUIRE(wait_until([&] { return read_file(folder + "/node.address", address); }, 120000));
        const std::vector<std::byte> endpoint = bytes_of(address);
        REQUIRE(stack.apply(LinkIntent{LinkIntentKind::Open, 1, std::span<const std::byte>(endpoint)}) == IntentResult::Accepted);
    }
    REQUIRE(pump_until([&] { return side.ups >= 1; }, 120000));
    const LinkId link = side.link;

    std::vector<Record> events;
    for (std::size_t i = 0; i < kEvents; ++i) events.push_back(event_record());
    REQUIRE(stack.send(link, std::span<const Record>(events)).accepted_records == kEvents);
    Record record = data_record(node ? 3 : 4, 1, kRecordBytes);
    const SendResult sent_record = stack.send(link, std::span<const Record>(&record, 1));
    REQUIRE(sent_record.code == SendCode::Accepted);
    int values_sent = 0;
    for (int i = 0; i < kValues; ++i) {
        Record value = latest_record(1, static_cast<RecordKey>(i % 8), 1000);
        if (stack.send(link, std::span<const Record>(&value, 1)).accepted_records == 1) ++values_sent;
        side.pump();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    Sink& sink = side.sink;
    const ChannelId peer_channel = node ? 4 : 3;
    const bool received = pump_until(
        [&] { return sink.event_delay_us.size() >= kEvents && sink.channel_bytes[peer_channel] >= kRecordBytes && sink.standalone > 0; },
        120000);
    write_file(folder + "/" + role + ".received", received ? "yes" : "no");
    std::string peer_received;
    const bool peer_done = pump_until([&] { return read_file(folder + "/" + other + ".received", peer_received); }, 180000); // Kept up until the peer has it all.
    const auto stats = stack.link_stats(link);
    REQUIRE(stats.has_value());
    std::printf("INTEROP [%s] events_received=%zu/%zu record_mib=%.1f values_sent=%d values_applied=%llu datagrams_sent=%llu corrupt=%llu regressions=%llu "
                "peer_key_bytes=%zu peer_received=%s\n",
                role.c_str(), sink.event_delay_us.size(), kEvents, double(sink.channel_bytes[peer_channel]) / double(kMiB), values_sent,
                static_cast<unsigned long long>(sink.standalone), static_cast<unsigned long long>(stats->datagrams_sent),
                static_cast<unsigned long long>(sink.corrupt), static_cast<unsigned long long>(sink.standalone_regressions), side.peer_key.size(),
                peer_received.c_str());
    CHECK(received);
    CHECK(sink.event_delay_us.size() == kEvents);
    CHECK(sink.channel_bytes[peer_channel] == kRecordBytes);
    CHECK(sink.standalone > 0);
    CHECK(stats->datagrams_sent > 0);
    CHECK(sink.corrupt == 0);
    CHECK(sink.standalone_regressions == 0);
    CHECK_FALSE(side.peer_key.empty());
    CHECK(side.errors == 0);
    CHECK(peer_done);
    CHECK(peer_received == "yes");
}
