#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>

#include <dlfcn.h>
#include <mach/mach_time.h>
#include "davinci/net/wire.hpp"
#include "support.hpp"

using namespace quic_test;

namespace {

constexpr int kWaitMs = 180000;

struct Usage { double cpu_ms = 0, runnable_ms = 0; };
// The process's CPU time, and the time its threads were ready to run but not running.
Usage usage() {
    struct { std::uint8_t uuid[16]; std::uint64_t f[64]; } info{};
    using Fn = int (*)(int, int, void*);
    static const Fn fn = reinterpret_cast<Fn>(dlsym(RTLD_DEFAULT, "proc_pid_rusage"));
    if (!fn || fn(getpid(), 4, &info) != 0) return {};
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    const double ms = double(tb.numer) / tb.denom / 1e6;
    return {double(info.f[0] + info.f[1]) * ms, double(info.f[34]) * ms};
}
struct AtPut { std::uint64_t at, taken, iterations, server_iterations, in_flight, cwin, lost, rtt; };

bool send_one(QuicStack& stack, LinkId link, Record record, SendResult* result = nullptr) {
    const SendResult sent = stack.send(link, std::span<const Record>(&record, 1));
    if (result) *result = sent;
    return sent.accepted_records == 1;
}

// Sends events alone every 5 ms from the same polling loop that sends them under load, so the path's own delay is on record before any load, stamped alike.
void baseline_events(Pair& pair, int count) {
    int sent = 0;
    std::uint64_t next_event = now_ns();
    REQUIRE(pair.wait(
        [&] {
            if (sent < count && now_ns() >= next_event) {
                if (send_one(*pair.client, Pair::kLink, event_record(0))) ++sent;
                next_event += 5000000;
            }
            return pair.server_side->sink.event_delay_us.size() >= static_cast<std::size_t>(count);
        },
        30000));
}

std::vector<std::uint32_t> loaded_delays(const Sink& sink, std::size_t baseline) {
    if (sink.event_delay_us.size() <= baseline) return {};
    return std::vector<std::uint32_t>(sink.event_delay_us.begin() + static_cast<std::ptrdiff_t>(baseline), sink.event_delay_us.end());
}

std::vector<std::uint32_t> baseline_delays(const Sink& sink, std::size_t baseline) {
    return std::vector<std::uint32_t>(sink.event_delay_us.begin(), sink.event_delay_us.begin() + static_cast<std::ptrdiff_t>(baseline));
}

} // namespace

TEST_CASE("quic fit: sched") {
    Pair pair;
    pair.connect();
    baseline_events(pair, 200);
    constexpr std::uint64_t kBytes = 48 * kMiB;
    pair.server_side->sink.snapshot_total = 3 * kBytes / 2;
    const std::uint64_t t0 = now_ns();
    for (const Record& record : {data_record(1, 1, kBytes), data_record(2, 2, kBytes), data_record(3, 4, kBytes)})
        REQUIRE(send_one(*pair.client, Pair::kLink, record));
    int events_sent = 0;
    std::uint64_t next_event = now_ns();
    Sink& sink = pair.server_side->sink;
    std::string trace;
    std::string credit;
    std::uint64_t next_sample = now_ns();
    const bool done = pair.wait(
        [&] {
            if (now_ns() >= next_event) {
                if (send_one(*pair.client, Pair::kLink, event_record(1))) ++events_sent;
                next_event += 5000000;
            }
            if (now_ns() >= next_sample && trace.size() < 900) {
                next_sample += 100000000ull;
                char line[96];
                std::snprintf(line, sizeof(line), " %llu/%llu/%llu", static_cast<unsigned long long>(sink.channel_bytes[1] / kMiB),
                              static_cast<unsigned long long>(sink.channel_bytes[2] / kMiB), static_cast<unsigned long long>(sink.channel_bytes[3] / kMiB));
                trace += line;
                if (credit.size() < 20000) credit += "\nFIT sched credit sample: receiver " + pair.server->link_stats(pair.server_side->link)->state + " | sender " + pair.client->link_stats(Pair::kLink)->state;
            }
            return sink.channel_bytes[1] + sink.channel_bytes[2] + sink.channel_bytes[3] >= 3 * kBytes;
        },
        kWaitMs);
    const double seconds = double(now_ns() - t0) / 1e9;
    std::printf("FIT sched trace [%s] mib_a/b/c every 100ms:%s\n", profile().tag.c_str(), trace.c_str());
    std::printf("FIT sched credit [%s]:%s\n", profile().tag.c_str(), credit.c_str());
    pair.wait([] { return false; }, 400);
    const double a = double(sink.snapshot[1]);
    const double b = double(sink.snapshot[2]);
    const double c = double(sink.snapshot[3]);
    const double total = a + b + c;
    const double share_a = total > 0 ? (a / total) / (1.0 / 7.0) - 1 : 9;
    const double share_b = total > 0 ? (b / total) / (2.0 / 7.0) - 1 : 9;
    const double share_c = total > 0 ? (c / total) / (4.0 / 7.0) - 1 : 9;
    const double added99 = quantile(loaded_delays(sink, 200), 0.99) - quantile(baseline_delays(sink, 200), 0.99);
    const std::size_t delivered = sink.event_delay_us.size() - 200;
    std::printf("FIT sched [%s] share_error_pct=%.1f/%.1f/%.1f goodput_mbit=%.0f event_added_p99_us=%.0f events_sent=%d events_delivered=%zu\n",
                profile().tag.c_str(), share_a * 100, share_b * 100, share_c * 100, 3.0 * double(kBytes) * 8 / seconds / 1e6, added99, events_sent, delivered);
    CHECK(done);
    CHECK(delivered + 5 >= static_cast<std::size_t>(events_sent)); // budget fit.sched.events_lost
    CHECK(sink.corrupt == 0);
}

TEST_CASE("quic fit: overtake") {
    Pair pair;
    pair.connect();
    baseline_events(pair, 200);
    constexpr std::uint64_t kBytes = 512 * kMiB;
    const std::uint64_t t0 = now_ns();
    SendResult big;
    REQUIRE(send_one(*pair.client, Pair::kLink, data_record(1, 1, kBytes), &big));
    Sink& sink = pair.server_side->sink;
    int events_sent = 0;
    std::uint64_t next_event = now_ns();
    std::uint64_t nine_tenths_at = 0;
    const bool done = pair.wait(
        [&] {
            if (nine_tenths_at == 0 && sink.channel_bytes[1] >= kBytes / 10 * 9) nine_tenths_at = now_ns(); // Before the send: an event sent after the end never counts.
            if (now_ns() >= next_event) {
                if (send_one(*pair.client, Pair::kLink, event_record(1))) ++events_sent;
                next_event += 1000000;
            }
            return sink.done.count(big.first_id) != 0;
        },
        kWaitMs);
    pair.wait([] { return false; }, 400);
    const std::uint64_t done_at = sink.done_ns.count(big.first_id) ? sink.done_ns[big.first_id] : now_ns();
    const std::uint64_t margin = std::max<std::uint64_t>(50000000, std::uint64_t(quantile(loaded_delays(sink, 200), 0.99)) * 4000);
    int must = 0;
    int late = 0;
    int must_timed = 0;
    int late_timed = 0;
    for (const auto& event : sink.event_times) {
        if (event.first >= t0 && event.first < nine_tenths_at) {
            ++must;
            if (event.second > done_at) ++late;
        }
        if (event.first >= t0 && event.first + margin < done_at) {
            ++must_timed;
            if (event.second > done_at) ++late_timed;
        }
    }
    const auto sender = pair.client->link_stats(Pair::kLink);
    REQUIRE(sender.has_value());
    std::printf("FIT overtake [%s] events_before_nine_tenths=%d late=%d events_before_end_less_margin=%d late_timed=%d event_p50_us=%.0f event_p99_us=%.0f events_sent=%d "
                "data_ahead_of_event_max_bytes=%llu\n",
                profile().tag.c_str(), must, late, must_timed, late_timed, quantile(loaded_delays(sink, 200), 0.5), quantile(loaded_delays(sink, 200), 0.99), events_sent,
                static_cast<unsigned long long>(sender->data_ahead_of_event_max_bytes));
    CHECK(done);
    CHECK(must >= 20);
    CHECK(late == 0); // budget fit.overtake.late_by_progress
    CHECK(sender->data_ahead_of_event_max_bytes <= 1500); // budget fit.overtake.data_ahead
    CHECK(sink.corrupt == 0);
}

// A record whose source fails before any of it went out ends its own stream with a reset frame, between intact records of its channel.
TEST_CASE("quic fit: reset in band") {
    Pair pair;
    pair.connect();
    SendResult first;
    SendResult failing;
    SendResult after;
    REQUIRE(send_one(*pair.client, Pair::kLink, data_record(1, 1, 2 * kMiB), &first));
    REQUIRE(send_one(*pair.client, Pair::kLink, data_record(1, 1, 6 * kMiB, 0), &failing));
    REQUIRE(send_one(*pair.client, Pair::kLink, data_record(1, 1, 2 * kMiB), &after));
    Sink& sink = pair.server_side->sink;
    const bool done = pair.wait(
        [&] {
            const auto stats = pair.client->link_stats(Pair::kLink);
            return sink.done.count(after.first_id) != 0 && stats && stats->held_records == 0;
        },
        60000);
    const auto stats = pair.client->link_stats(Pair::kLink);
    REQUIRE(stats.has_value());
    std::printf("FIT reset_inband [%s] record_before_complete=%d resets_handed_up=%llu record_after_intact=%d resets_in_band=%llu streams_opened=%llu\n",
                profile().tag.c_str(), int(sink.done[first.first_id] == 1), static_cast<unsigned long long>(pair.server_side->reassembler.stats().resets),
                int(sink.done[after.first_id] == 1), static_cast<unsigned long long>(stats->resets_in_band), static_cast<unsigned long long>(stats->streams_opened));
    CHECK(done);
    CHECK(sink.done[first.first_id] == 1);
    CHECK(sink.done[after.first_id] == 1);
    CHECK(sink.done.count(failing.first_id) == 0);
    CHECK(pair.server_side->reassembler.stats().resets >= 1);
    CHECK(sink.corrupt == 0);
    CHECK(stats->resets_in_band >= 1);
    CHECK(stats->resets_by_stream == 0);
    CHECK(stats->streams_opened >= 3);
    CHECK(pair.client_side->record_failures >= 1);
}

TEST_CASE("quic fit: reset stream") {
    Pair pair;
    pair.connect();
    SendResult failing;
    REQUIRE(send_one(*pair.client, Pair::kLink, data_record(2, 1, 6 * kMiB, kMiB), &failing));
    Sink& sink = pair.server_side->sink;
    const bool acknowledged = pair.wait(
        [&] {
            const auto stats = pair.client->link_stats(Pair::kLink);
            return stats && stats->held_records == 0 && pair.server_side->reassembler.stats().resets >= 1;
        },
        60000);
    SendResult after;
    REQUIRE(send_one(*pair.client, Pair::kLink, data_record(2, 1, 2 * kMiB), &after));
    const bool done = pair.wait([&] { return sink.done.count(after.first_id) != 0; }, 60000);
    const auto stats = pair.client->link_stats(Pair::kLink);
    REQUIRE(stats.has_value());
    std::printf("FIT reset_stream [%s] reset_reported=%d aborted_after_a_start=%d next_record_intact=%d resets_by_stream=%llu streams_opened=%llu\n", profile().tag.c_str(),
                int(pair.server_side->reassembler.stats().resets >= 1), int(pair.server_side->has_aborted(failing.first_id, AbortReason::Reset)), int(sink.done[after.first_id] == 1),
                static_cast<unsigned long long>(stats->resets_by_stream), static_cast<unsigned long long>(stats->streams_opened));
    CHECK(acknowledged);
    CHECK(done);
    CHECK(sink.done.count(failing.first_id) == 0);
    CHECK(sink.done[after.first_id] == 1);
    CHECK(sink.corrupt == 0);
    CHECK(stats->resets_by_stream == 1);
    CHECK(stats->resets_in_band == 0);
    CHECK(stats->streams_opened >= 2);
}

// An empty record has no bytes to wait for room with, yet it waits for the record before it to leave the channel, like any other.
TEST_CASE("quic fit: an empty record goes on a stream of its own, not on the stream of the record before it") {
    Pair pair;
    pair.connect();
    SendResult before;
    SendResult empty;
    SendResult after;
    REQUIRE(send_one(*pair.client, Pair::kLink, data_record(1, 1, kMiB), &before));
    REQUIRE(send_one(*pair.client, Pair::kLink, data_record(1, 1, 0), &empty));
    REQUIRE(send_one(*pair.client, Pair::kLink, data_record(1, 1, kMiB), &after));
    Sink& sink = pair.server_side->sink;
    const bool done = pair.wait([&] { return sink.done.count(after.first_id) != 0 && pair.client->link_stats(Pair::kLink)->held_records == 0; }, 30000);
    const auto stats = pair.client->link_stats(Pair::kLink);
    REQUIRE(stats.has_value());
    const std::uint64_t framing = stats->record_stream_bytes - 2 * kMiB;
    std::printf("FIT empty_record [%s] streams_opened=%llu before=%d empty=%d after=%d framing_bytes=%llu\n", profile().tag.c_str(),
                static_cast<unsigned long long>(stats->streams_opened), sink.done.count(before.first_id) ? sink.done[before.first_id] : 0,
                sink.done.count(empty.first_id) ? sink.done[empty.first_id] : 0, sink.done.count(after.first_id) ? sink.done[after.first_id] : 0,
                static_cast<unsigned long long>(framing));
    CHECK(done);
    CHECK(sink.done[before.first_id] == 1);
    CHECK(sink.done[empty.first_id] == 1);
    CHECK(sink.done[after.first_id] == 1);
    CHECK(stats->streams_opened == 3); // One per record.
    CHECK(framing <= 3 * (wire::kMaxPreface + wire::kMaxFrameHeader)); // A preface and one header per record's stream, none per unit.
    CHECK(sink.corrupt == 0);
}

TEST_CASE("quic fit: max streams") {
    const auto narrow = [](QuicConfig& config) { config.limits.data.channels_per_kind = 1; };
    Pair pair(narrow, narrow);
    pair.connect();
    int cycles = 0;
    const std::uint64_t t0 = now_ns();
    for (; cycles < 80; ++cycles) {
        REQUIRE(send_one(*pair.client, Pair::kLink, data_record(3, 1, 20000, 8000)));
        const bool released = pair.wait(
            [&] {
                const auto stats = pair.client->link_stats(Pair::kLink);
                return stats && stats->held_records == 0;
            },
            10000);
        if (!released) break;
    }
    const auto stats = pair.client->link_stats(Pair::kLink);
    REQUIRE(stats.has_value());
    std::printf("FIT max_streams [%s] sequential_streams_opened=%llu cycles_completed=%d elapsed_ms=%.0f\n", profile().tag.c_str(),
                static_cast<unsigned long long>(stats->streams_opened), cycles, double(now_ns() - t0) / 1e6);
    CHECK(cycles == 80);
    CHECK(stats->streams_opened >= 80);
    CHECK(pair.client_side->record_failures >= 80);
}

TEST_CASE("quic fit: a latest-only value replaced in flight has its stream cancelled and only the newer one arrives") {
    Pair pair;
    pair.connect();
    const LinkId back = pair.server_side->link;
    Sink& sink = pair.server_side->sink;
    SendResult older;
    REQUIRE(send_one(*pair.client, Pair::kLink, latest_record(1, 5, 4 * kMiB), &older));
    REQUIRE(wait_until(
        [&] {
            pair.client_side->pump();
            return pair.server->link_stats(back)->inbound_bytes > 0;
        },
        10000));
    SendResult newer;
    REQUIRE(send_one(*pair.client, Pair::kLink, latest_record(1, 5, 4 * kMiB), &newer));
    const bool done = pair.wait([&] { return sink.done.count(newer.first_id) != 0 && pair.client->link_stats(Pair::kLink)->held_records == 0; }, 60000);
    const auto stats = pair.client->link_stats(Pair::kLink);
    REQUIRE(stats.has_value());
    std::printf("FIT latest_cancel [%s] replaced=%llu resets_by_stream=%llu older_delivered=%d newer_delivered=%d\n", profile().tag.c_str(),
                static_cast<unsigned long long>(newer.replaced_records), static_cast<unsigned long long>(stats->resets_by_stream), int(sink.done.count(older.first_id)),
                int(sink.done.count(newer.first_id) ? sink.done[newer.first_id] : 0));
    CHECK(done);
    CHECK(newer.replaced_records == 1);
    CHECK(stats->resets_by_stream >= 1);
    CHECK(sink.done.count(older.first_id) == 0);
    CHECK(sink.done[newer.first_id] == 1);
    CHECK(sink.corrupt == 0);
}

TEST_CASE("quic fit: datagram") {
    Pair pair;
    pair.connect();
    std::uint64_t sent = 0;
    for (int i = 0; i < 4000; ++i) {
        for (int k = 0; k < 3; ++k) {
            Record record = latest_record(1, sent % 8, 1000);
            if (pair.client->send(Pair::kLink, std::span<const Record>(&record, 1)).accepted_records == 1) ++sent;
        }
        pair.pump();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    pair.wait([] { return false; }, 1500 + 4 * profile().rtt_ms);
    Sink& sink = pair.server_side->sink;
    const auto before = pair.client->link_stats(Pair::kLink);
    REQUIRE(before.has_value());
    SendResult oversize;
    REQUIRE(send_one(*pair.client, Pair::kLink, latest_record(2, 77, 5000), &oversize));
    const bool stream_path = pair.wait([&] { return sink.done.count(oversize.first_id) != 0; }, 30000);
    const auto after = pair.client->link_stats(Pair::kLink);
    REQUIRE(after.has_value());
    std::printf("FIT datagram [%s] sent=%llu applied=%llu datagrams_sent=%llu acked=%llu lost=%llu spurious_packet_losses=%llu oversize_by_stream=%d\n",
                profile().tag.c_str(), static_cast<unsigned long long>(sent), static_cast<unsigned long long>(sink.standalone),
                static_cast<unsigned long long>(before->datagrams_sent), static_cast<unsigned long long>(before->datagrams_acked),
                static_cast<unsigned long long>(before->datagrams_lost), static_cast<unsigned long long>(before->spurious_losses), int(stream_path));
    CHECK(before->datagrams_sent > 0);
    CHECK(sink.standalone > 0);
    CHECK(sink.standalone_regressions == 0);
    CHECK(sink.corrupt == 0);
    CHECK(stream_path);
    CHECK(after->datagrams_sent == before->datagrams_sent);
    if (profile().tag == "plain" || profile().tag == "rtt20") CHECK(before->datagrams_lost <= before->spurious_losses); // Only spurious losses, which a 1 ms acknowledgement delay allows.
}

// A small latest-only value outranks the records' streams in every packet, so beside a bulk record it waits at most for the packet being built.
TEST_CASE("quic fit: small latest-only values at 60 Hz pass a bulk record on the same link, and a replaced one is never sent") {
    Pair pair;
    pair.connect();
    Sink& sink = pair.server_side->sink;
    SendResult bulk;
    REQUIRE(send_one(*pair.client, Pair::kLink, data_record(1, 1, 16ull * 1024 * kMiB), &bulk));
    REQUIRE(pair.wait([&] { return sink.channel_bytes[1] >= 8 * kMiB; }, kWaitMs));
    constexpr std::size_t kValues = 120;
    std::vector<RecordId> ids;
    std::vector<std::uint64_t> sent_ns;
    std::vector<AtPut> puts;
    const Usage used = usage();
    const std::uint64_t began = now_ns();
    std::vector<std::uint64_t> datagrams_when_replaced; // The sender's datagram count just after the value's successor was accepted.
    std::uint64_t next = now_ns();
    pair.wait(
        [&] {
            if (ids.size() < kValues && now_ns() >= next) {
                const std::uint64_t at = now_ns();
                next = at + 16666667; // From the send itself, so a slow pump never sends two at once.
                SendResult result;
                if (send_one(*pair.client, Pair::kLink, latest_record(2, 1, 96), &result)) {
                    if (!ids.empty()) datagrams_when_replaced.push_back(pair.client->link_stats(Pair::kLink)->datagrams_sent);
                    ids.push_back(result.first_id);
                    sent_ns.push_back(at);
                    const auto s = pair.client->link_stats(Pair::kLink);
                    puts.push_back({at, s->datagrams_sent, pair.client->totals().loop_iterations, pair.server->totals().loop_iterations, s->in_flight_bytes, s->cwin_bytes, s->lost_packets, s->rtt_us});
                }
            }
            return ids.size() >= kValues;
        },
        kWaitMs);
    const bool bulk_in_flight = sink.done.count(bulk.first_id) == 0;
    const Usage after = usage();
    const double wall = double(now_ns() - began) / 1e6;
    int starved = 0, congested = 0, other = 0;
    double gap = 0;
    for (std::size_t i = 1; i < puts.size(); ++i) {
        gap = std::max(gap, double(puts[i].at - puts[i - 1].at) / 1e6);
        if (i + 1 >= puts.size() || puts[i + 1].taken > puts[i].taken) continue;
        const std::uint64_t ran = puts[i + 1].iterations - puts[i].iterations;
        const bool full = puts[i + 1].in_flight + 1500 > puts[i + 1].cwin;
        (ran <= 1 ? starved : full ? congested : other)++;
        std::printf("MISS %zu window_ms=%.1f loop_ran=%llu peer_loop_ran=%llu in_flight=%llu cwin=%llu lost=%llu rtt_us=%llu\n", i, double(puts[i + 1].at - puts[i].at) / 1e6, (unsigned long long)ran,
                    (unsigned long long)(puts[i + 1].server_iterations - puts[i].server_iterations), (unsigned long long)puts[i + 1].in_flight, (unsigned long long)puts[i + 1].cwin,
                    (unsigned long long)(puts[i + 1].lost - puts[i].lost), (unsigned long long)puts[i + 1].rtt);
    }
    std::printf("MISSES starved=%d congested=%d other=%d wall_ms=%.0f cpu_ms=%.0f waiting_for_a_core_ms=%.0f max_put_gap_ms=%.1f lost=%llu\n", starved, congested, other, wall, after.cpu_ms - used.cpu_ms,
                after.runnable_ms - used.runnable_ms, gap, (unsigned long long)(puts.back().lost - puts.front().lost));
    pair.wait([] { return false; }, 200 + 4 * profile().rtt_ms);
    std::map<RecordId, std::size_t> place; // Among the values handed up, from one.
    for (std::size_t i = 0; i < sink.standalone_ids.size(); ++i) place[sink.standalone_ids[i]] = i + 1;
    std::size_t handed = 0;
    std::size_t stale = 0;
    std::vector<std::uint32_t> delays_us;
    for (std::size_t i = 0; i < ids.size(); ++i) {
        const auto found = place.find(ids[i]);
        if (found == place.end()) continue;
        ++handed;
        const auto done = sink.done_ns.find(ids[i]);
        if (done != sink.done_ns.end()) delays_us.push_back(static_cast<std::uint32_t>((done->second - sent_ns[i]) / 1000));
        if (i < datagrams_when_replaced.size() && found->second > datagrams_when_replaced[i]) ++stale; // Handed up as the k-th, so at least the k-th datagram sent.
    }
    const auto sender = pair.client->link_stats(Pair::kLink);
    REQUIRE(sender.has_value());
    std::printf("FIT small_values [%s] values=%zu handed_up=%zu sent_after_replaced=%zu delay_p50_us=%.0f delay_p99_us=%.0f delay_max_us=%.0f "
                "data_ahead_of_datagram_max_bytes=%llu datagrams_sent=%llu datagrams_dropped=%llu bulk_mib=%llu\n",
                profile().tag.c_str(), ids.size(), handed, stale, quantile(delays_us, 0.5), quantile(delays_us, 0.99), quantile(delays_us, 1.0),
                static_cast<unsigned long long>(sender->data_ahead_of_datagram_max_bytes), static_cast<unsigned long long>(sender->datagrams_sent),
                static_cast<unsigned long long>(sender->datagrams_dropped), static_cast<unsigned long long>(sink.channel_bytes[1] / kMiB));
    CHECK(ids.size() == kValues);
    CHECK(bulk_in_flight);
    CHECK(sender->data_ahead_of_datagram_max_bytes <= 1500); // budget fit.small_values.data_ahead
    CHECK(stale == 0); // budget fit.small_values.sent_after_replaced
    CHECK(handed * 10 >= kValues * 9); // budget fit.small_values.handed_up
    CHECK(sink.standalone_regressions == 0);
    CHECK(sink.corrupt == 0);
}

TEST_CASE("quic fit: resume") {
    Pair pair;
    pair.connect();
    constexpr std::uint64_t kSize = 6 * kMiB;
    std::vector<RecordId> ids;
    for (int round = 0; round < 4; ++round) {
        for (ChannelId channel = 1; channel <= 3; ++channel) {
            SendResult result;
            REQUIRE(send_one(*pair.client, Pair::kLink, data_record(channel, 1, kSize), &result));
            ids.push_back(result.first_id);
        }
    }
    std::vector<RecordId> event_ids;
    std::uint64_t next_event = now_ns();
    auto tick_events = [&] {
        if (now_ns() >= next_event) {
            SendResult result;
            if (send_one(*pair.client, Pair::kLink, event_record(1), &result)) event_ids.push_back(result.first_id);
            next_event += 20000000;
        }
    };
    Sink& sink = pair.server_side->sink;
    const std::uint64_t total = 12 * kSize;
    auto handed = [&] { return sink.channel_bytes[1] + sink.channel_bytes[2] + sink.channel_bytes[3]; };
    pair.wait(
        [&] {
            tick_events();
            return handed() >= total * 4 / 10;
        },
        60000);
    const std::uint64_t at_kill = handed();
    const auto before = pair.client->link_stats(Pair::kLink);
    REQUIRE(before.has_value());
    REQUIRE(QuicStackTesting::break_connection(*pair.server, pair.server_side->link));
    REQUIRE(QuicStackTesting::send_stale_resume(*pair.server, pair.server_side->link));
    const bool lost = pair.wait(
        [&] {
            tick_events();
            return pair.client_side->downs >= 1;
        },
        10000);
    const bool done = pair.wait(
        [&] {
            tick_events();
            for (RecordId id : ids)
                if (sink.done.count(id) == 0) return false;
            return true;
        },
        120000);
    pair.wait([] { return false; }, 1500);
    int exactly_once = 0;
    for (RecordId id : ids) exactly_once += sink.done.count(id) && sink.done[id] == 1 ? 1 : 0;
    int events_once = 0;
    for (RecordId id : event_ids) events_once += sink.done.count(id) && sink.done[id] == 1 ? 1 : 0;
    const auto after = pair.client->link_stats(Pair::kLink);
    REQUIRE(after.has_value());
    const std::uint64_t resent = after->bytes_sent - before->bytes_sent;
    std::printf("FIT resume [%s] killed_at_mib=%.1f records_exactly_once=%d/12 events_exactly_once=%d/%zu bytes_sent_after_kill_mib=%.1f remaining_mib=%.1f "
                "stale_resume_ignored=%llu resumes_applied=%llu reassembler_rejected=%llu aborted=%llu\n",
                profile().tag.c_str(), double(at_kill) / 1048576.0, exactly_once, events_once, event_ids.size(), double(resent) / 1048576.0,
                double(total - at_kill) / 1048576.0, static_cast<unsigned long long>(after->resumes_stale), static_cast<unsigned long long>(after->resumes_applied),
                static_cast<unsigned long long>(pair.server_side->reassembler.stats().rejected),
                static_cast<unsigned long long>(pair.server_side->reassembler.stats().aborted));
    CHECK(lost);
    CHECK(done);
    CHECK(exactly_once == 12);
    CHECK(events_once == static_cast<int>(event_ids.size()));
    CHECK(sink.corrupt == 0);
    CHECK(pair.server_side->reassembler.stats().rejected == 0);
    CHECK(pair.server_side->reassembler.stats().aborted == 0);
    CHECK(after->resumes_stale == 1);
    CHECK(after->resumes_applied == 1);
    CHECK(after->connections == 2);
    CHECK(resent <= (total - at_kill) * 11 / 10 + 8 * kMiB); // budget fit.resume.resent
}

TEST_CASE("quic fit: socket") {
    std::atomic<int> seen{0};
    Pair pair([&](QuicConfig& config) { config.on_probe_packet = [&](const std::string&, std::span<const std::byte>) { ++seen; }; });
    pair.connect();
    const std::string server_address = address_of(*pair.server);
    const std::uint16_t server_port = static_cast<std::uint16_t>(std::stoi(server_address.substr(server_address.rfind(':') + 1)));

    const int mock = ::socket(AF_INET, SOCK_DGRAM, 0);
    REQUIRE(mock >= 0);
    sockaddr_in mock_address{};
    mock_address.sin_family = AF_INET;
    ::inet_pton(AF_INET, profile().client_host.c_str(), &mock_address.sin_addr);
    REQUIRE(::bind(mock, reinterpret_cast<sockaddr*>(&mock_address), sizeof(mock_address)) == 0);
    socklen_t length = sizeof(mock_address);
    ::getsockname(mock, reinterpret_cast<sockaddr*>(&mock_address), &length);
    timeval timeout{1, 0};
    ::setsockopt(mock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));

    const std::string mock_text = profile().client_host + ":" + std::to_string(ntohs(mock_address.sin_port));
    const std::vector<std::byte> probe = bytes_of("dv-probe");
    char buffer[64];
    sockaddr_in from{};
    socklen_t from_length = sizeof(from);
    ssize_t received = -1;
    int attempts = 0;
    while (received <= 0 && attempts < (profile().lossy ? 5 : 1)) { // The lossy path drops 1% of packets, the probe among them.
        REQUIRE(pair.server->send_probe(mock_text, probe));
        ++attempts;
        from_length = sizeof(from);
        received = ::recvfrom(mock, buffer, sizeof(buffer), 0, reinterpret_cast<sockaddr*>(&from), &from_length);
    }
    const bool from_quic_port = received > 0 && ntohs(from.sin_port) == server_port;

    sockaddr_in server_address_in{};
    server_address_in.sin_family = AF_INET;
    ::inet_pton(AF_INET, profile().server_host.c_str(), &server_address_in.sin_addr);
    server_address_in.sin_port = htons(server_port);
    std::uint8_t stun[32] = {0x01, 0x01, 0x00, 0x0c, 0x21, 0x12, 0xA4, 0x42};
    constexpr int kReplies = 200;
    for (int i = 0; i < kReplies; ++i) ::sendto(mock, stun, sizeof(stun), 0, reinterpret_cast<sockaddr*>(&server_address_in), sizeof(server_address_in));
    const int wanted = profile().tag == "plain" || profile().tag == "rtt20" ? kReplies : kReplies * 90 / 100;
    const bool all_seen = pair.wait([&] { return seen.load() >= wanted; }, 5000);
    ::close(mock);

    REQUIRE(send_one(*pair.client, Pair::kLink, event_record(1)));
    const bool healthy = pair.wait([&] { return pair.server_side->sink.event_delay_us.size() == 1; }, 10000);
    std::printf("FIT socket [%s] probe_sent_from_quic_port=%d probe_attempts=%d stun_style_packets_received_on_quic_port=%d/%d quic_connection_healthy=%d\n",
                profile().tag.c_str(), int(from_quic_port), attempts, seen.load(), kReplies, int(healthy));
    CHECK(from_quic_port);
    CHECK(all_seen);
    CHECK(healthy);
    CHECK(pair.server_side->downs == 0);
}

TEST_CASE("quic fit: batching never waits") {
    Pair pair;
    pair.connect();
    Sink& sink = pair.server_side->sink;
    std::atomic<bool> reading{true};
    std::thread reader([&] {
        while (reading.load()) {
            pair.server_side->pump();
            std::this_thread::sleep_for(std::chrono::microseconds(20));
        }
    });
    for (int i = 0; i < 40; ++i) {
        REQUIRE(send_one(*pair.client, Pair::kLink, event_record(0)));
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(profile().rtt_ms * 4 + 200));
    reading = false;
    reader.join();
    REQUIRE(sink.event_delay_us.size() >= 40);
    const double trickle99 = quantile(sink.event_delay_us, profile().lossy ? 0.5 : 0.99);
    const double limit = double(profile().rtt_ms) * 500 + (profile().lossy ? 6000 : 3000);

    pair.wait([] { return false; }, 300);
    const auto before = pair.client->link_stats(Pair::kLink);
    REQUIRE(before.has_value());
    constexpr std::size_t kBurst = 2000;
    std::vector<Record> burst;
    for (std::size_t i = 0; i < kBurst; ++i) burst.push_back(event_record(1));
    REQUIRE(pair.client->send(Pair::kLink, std::span<const Record>(burst)).accepted_records == kBurst);
    REQUIRE(pair.wait([&] { return sink.event_delay_us.size() >= 40 + kBurst; }, 20000));
    const auto after = pair.client->link_stats(Pair::kLink);
    REQUIRE(after.has_value());
    const double packets_per_event = double(after->packets_sent - before->packets_sent) / double(kBurst);
    std::printf("FIT batching [%s] trickle_%s_us=%.0f trickle_limit_us=%.0f burst_events=%zu packets_per_event=%.3f\n", profile().tag.c_str(),
                profile().lossy ? "p50" : "p99", trickle99, limit, kBurst, packets_per_event);
    CHECK(packets_per_event < 0.15); // budget fit.batching.packets_per_event
    CHECK(sink.corrupt == 0);
}

TEST_CASE("quic fit: credit follows what the receiver takes") {
    Pair pair;
    pair.connect();
    SendResult sent;
    REQUIRE(send_one(*pair.client, Pair::kLink, data_record(1, 1, 256 * kMiB), &sent));
    const std::uint64_t until = now_ns() + 2000000000ull;
    while (now_ns() < until) {
        pair.client_side->pump();
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    const auto receiver = pair.server->link_stats(pair.server_side->link);
    const auto sender = pair.client->link_stats(Pair::kLink);
    REQUIRE(receiver.has_value());
    REQUIRE(sender.has_value());
    std::printf("FIT credit [%s] receiver_holds_mib=%.1f sender_bytes_sent_mib=%.1f record_mib=256\n", profile().tag.c_str(),
                double(receiver->inbound_bytes) / 1048576.0, double(sender->bytes_sent) / 1048576.0);
    CHECK(receiver->inbound_bytes <= 10 * kMiB); // budget fit.credit.receiver_holds
    CHECK(sender->bytes_sent <= 20 * kMiB); // budget fit.credit.sender_sent
    CHECK(pair.wait([&] { return pair.server_side->sink.done.count(sent.first_id) != 0; }, kWaitMs));
    CHECK(pair.server_side->sink.corrupt == 0);
}

// Each record the sender holds may fill its stream's first window before the reader takes anything, so a record stream's first window is the budget over records_per_link.
TEST_CASE("quic fit: a stopped reader holds at most the link's credit budget whatever records_per_link is") {
    constexpr std::size_t kRecords = 256;
    constexpr ChannelId kChannels = 8;
    const auto deep = [](QuicConfig& config) {
        config.limits.data.records_per_link = kRecords;
        config.limits.data.records_total = 2 * kRecords;
        config.limits.data.records_per_channel = kRecords / kChannels;
    };
    const std::uint64_t budget = limits().data.chunk_bytes_per_link / 2;
    std::uint64_t record_size = 0;
    SUBCASE("records just under the window an even share of the slots gives") { record_size = budget / (4 * sender_channel_slots(limits())) - 6 * kKiB; }
    SUBCASE("records just under the budget over records_per_link") { record_size = budget / kRecords - 2 * kKiB; }
    Pair pair(deep, deep);
    pair.connect();
    const LinkId back = pair.server_side->link;
    std::vector<Record> batch;
    for (std::size_t i = 0; i < kRecords; ++i) batch.push_back(data_record(1 + i % kChannels, 1, record_size));
    REQUIRE(pair.client->send(Pair::kLink, std::span<const Record>(batch)).accepted_records == kRecords);
    std::uint64_t peak = 0;
    std::uint64_t last = 0;
    std::uint64_t still_since = now_ns();
    const bool settled = wait_until(
        [&] {
            pair.client_side->pump();
            const std::uint64_t held = pair.server->link_stats(back)->inbound_bytes;
            peak = std::max(peak, held);
            if (held != last) {
                last = held;
                still_since = now_ns();
            }
            return held > 0 && now_ns() - still_since > 1000000000ull;
        },
        60000);
    const auto receiver = pair.server->link_stats(back);
    REQUIRE(receiver.has_value());
    std::printf("FIT stopped_reader [%s] record_kib=%llu records=%zu peak_held_mib=%.2f budget_mib=%.0f streams_open=%llu\n", profile().tag.c_str(),
                static_cast<unsigned long long>(record_size / kKiB), kRecords, double(peak) / double(kMiB), double(budget) / double(kMiB),
                static_cast<unsigned long long>(receiver->rx_streams_open));
    CHECK(settled);
    CHECK(peak <= budget); // budget fit.stopped_reader.held
    CHECK(pair.wait([&] { return pair.server_side->sink.done.size() >= kRecords; }, kWaitMs));
    CHECK(pair.server_side->sink.corrupt == 0);
}

TEST_CASE("quic fit: a finished record's stream gives its credit back, so an idle channel holds none") {
    Pair pair;
    pair.connect();
    const LinkId back = pair.server_side->link;
    Sink& sink = pair.server_side->sink;
    SendResult first;
    SendResult second;
    REQUIRE(send_one(*pair.client, Pair::kLink, data_record(1, 1, 4 * kMiB), &first));
    REQUIRE(send_one(*pair.client, Pair::kLink, data_record(2, 1, 4 * kMiB), &second));
    std::uint64_t busy_held = 0;
    REQUIRE(pair.wait(
        [&] {
            if (const auto receiver = pair.server->link_stats(back)) busy_held = std::max(busy_held, receiver->credit_held_bytes);
            return sink.done.count(first.first_id) != 0 && sink.done.count(second.first_id) != 0;
        },
        kWaitMs));
    const bool returned = pair.wait(
        [&] {
            const auto receiver = pair.server->link_stats(back);
            return receiver && receiver->credit_held_bytes == 0 && receiver->rx_streams_open <= 2;
        },
        5000);
    const auto receiver = pair.server->link_stats(back);
    REQUIRE(receiver.has_value());
    std::printf("FIT idle_credit [%s] held_while_busy_kib=%llu held_idle=%llu rx_streams_open=%llu\n", profile().tag.c_str(),
                static_cast<unsigned long long>(busy_held / 1024), static_cast<unsigned long long>(receiver->credit_held_bytes),
                static_cast<unsigned long long>(receiver->rx_streams_open));
    CHECK(busy_held > 0);
    CHECK(returned);
    CHECK(sink.corrupt == 0);
}

TEST_CASE("quic fit: memory stays bounded while a record far larger than it streams through") {
    Pair pair;
    pair.connect();
    SendResult sent;
    REQUIRE(send_one(*pair.client, Pair::kLink, data_record(1, 1, 512 * kMiB), &sent));
    long peak = 0;
    const long start = resident_kib();
    const bool done = pair.wait(
        [&] {
            peak = std::max(peak, resident_kib());
            return pair.server_side->sink.done.count(sent.first_id) != 0;
        },
        kWaitMs);
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
    constexpr long kLimitKiB = 1024 * 1024;
#else
    constexpr long kLimitKiB = 192 * 1024;
#endif
    std::printf("FIT memory [%s] record_mib=512 peak_growth_mib=%.1f\n", profile().tag.c_str(), double(peak - start) / 1024.0);
    CHECK(done);
    CHECK(peak - start < kLimitKiB); // budget fit.memory.peak_growth
    CHECK(pair.server_side->sink.corrupt == 0);
}

TEST_CASE("quic fit: 65,536 records wait on streams of their own for a reader that has stopped, and memory stays bounded") {
    constexpr std::size_t kStreams = 65536;
    constexpr ChannelId kChannels = 8;
    const auto many = [](QuicConfig& config) {
        config.limits.data.records_per_link = kStreams + 64;
        config.limits.data.records_total = 2 * (kStreams + 64);
        config.limits.data.records_per_channel = kStreams + 64;
        config.limits.data.bytes_per_channel = 8 * kMiB;
    };
    Pair pair(many, many);
    pair.connect();
    const LinkId back = pair.server_side->link;
    Sink& sink = pair.server_side->sink;
    const long start = resident_kib();
    const std::uint64_t t0 = now_ns();
    std::vector<RecordId> ids;
    std::vector<Record> batch;
    while (ids.size() < kStreams) {
        batch.clear();
        for (std::size_t i = 0; i < 256 && ids.size() + batch.size() < kStreams; ++i) batch.push_back(data_record(1 + (ids.size() + i) % kChannels, 1, 64));
        const SendResult sent = pair.client->send(Pair::kLink, std::span<const Record>(batch));
        REQUIRE(sent.accepted_records == batch.size());
        for (std::size_t i = 0; i < sent.accepted_records; ++i) ids.push_back(sent.first_id + i);
        pair.client_side->pump();
    }
    long peak = start;
    std::uint64_t open = 0;
    const bool arrived = wait_until(
        [&] {
            pair.client_side->pump();
            open = pair.server->link_stats(back)->rx_streams_open;
            peak = std::max(peak, resident_kib());
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            return open >= kStreams;
        },
        120000);
    const double arrive_s = double(now_ns() - t0) / 1e9;
    const auto held = pair.server->link_stats(back);
    const bool read = pair.wait([&] { return sink.done.size() >= kStreams; }, 120000);
    const auto after = pair.server->link_stats(back);
    std::printf("FIT streams_memory [%s] streams_open=%llu growth_mib=%.1f bytes_per_stream=%.0f receiver_held_kib=%.0f arrive_s=%.1f all_read=%d open_after=%llu\n",
                profile().tag.c_str(), static_cast<unsigned long long>(open), double(peak - start) / 1024.0, double(peak - start) * 1024.0 / double(kStreams),
                double(held->inbound_bytes) / 1024.0, arrive_s, int(read), static_cast<unsigned long long>(after->rx_streams_open));
    CHECK(arrived);
    CHECK(read);
    CHECK(peak - start < 256 * 1024); // budget fit.streams.memory_growth
    CHECK(after->rx_streams_open <= 2);
    CHECK(sink.corrupt == 0);
}

TEST_CASE("quic fit: a connection runs with the agreed transport settings") {
    const auto probed = [](QuicConfig& config) { config.probe = true; };
    Pair pair(probed, probed);
    pair.connect();
    SendResult sent;
    REQUIRE(send_one(*pair.client, Pair::kLink, data_record(1, 1, kMiB), &sent));
    REQUIRE(pair.wait([&] { return pair.server_side->sink.done.count(sent.first_id) != 0; }, kWaitMs));
    const auto probe = QuicStackTesting::probe(*pair.client, Pair::kLink);
    REQUIRE(probe.has_value());
    std::printf("FIT settings [%s] congestion=%s options=%s max_ack_delay_us=%llu peer_max_ack_delay_us=%llu max_streams_uni=%llu reset_stream_at=%d pmtud_required=%d "
                "train=%d datagram_priority=%llu events_dscp=%d data_dscp=%d\n",
                profile().tag.c_str(), probe->congestion.c_str(), probe->congestion_options.c_str(), static_cast<unsigned long long>(probe->max_ack_delay_us),
                static_cast<unsigned long long>(probe->peer_max_ack_delay_us), static_cast<unsigned long long>(probe->max_streams_uni), int(probe->reset_stream_at),
                int(probe->pmtud_required), int(probe->packet_train_mode), static_cast<unsigned long long>(probe->datagram_priority), int(QuicConfig{}.events_dscp),
                int(QuicConfig{}.data_dscp));
    CHECK(probe->congestion == "bbr"); // D3
    CHECK(probe->congestion_options == "R");
    CHECK(probe->max_ack_delay_us == 1000);
    CHECK(probe->peer_max_ack_delay_us == 1000);
    CHECK(probe->max_streams_uni == 65536); // D1
    CHECK(probe->reset_stream_at);
    CHECK(probe->pmtud_required);
    CHECK(probe->packet_train_mode);
    CHECK(probe->datagram_priority == 7); // Between events (2) and the records' streams (8).
    CHECK(QuicConfig{}.events_dscp == 0); // D2 off: events go unmarked like everything else.
    CHECK(QuicConfig{}.data_dscp == 0);
}

TEST_CASE("quic fit: with event marking turned on, only the connection that has an event staged is marked, and the others keep their trains") {
    constexpr LinkId kBulk = 1;
    constexpr LinkId kEvents = 2;
    QuicStack bulk_server(make_config(make_identity("bulk"), {"127.0.0.1:0"}));
    QuicStack event_server(make_config(make_identity("events"), {"127.0.0.1:0"}));
    QuicConfig config = make_config(make_identity("client"));
    config.events_dscp = 46;
    QuicStack client(std::move(config));
    REQUIRE(bulk_server.error().empty());
    REQUIRE(event_server.error().empty());
    REQUIRE(client.error().empty());
    Side bulk_side(bulk_server);
    Side event_side(event_server);
    Side client_side(client, kBulk);
    const std::vector<std::byte> bulk_endpoint = bytes_of(address_of(bulk_server));
    const std::vector<std::byte> event_endpoint = bytes_of(address_of(event_server));
    REQUIRE(client.apply(LinkIntent{LinkIntentKind::Open, kBulk, std::span<const std::byte>(bulk_endpoint)}) == IntentResult::Accepted);
    REQUIRE(client.apply(LinkIntent{LinkIntentKind::Open, kEvents, std::span<const std::byte>(event_endpoint)}) == IntentResult::Accepted);
    const auto pump_all = [&] {
        bulk_side.pump();
        event_side.pump();
        client_side.pump();
    };
    REQUIRE(wait_until(
        [&] {
            pump_all();
            return bulk_side.ups >= 1 && event_side.ups >= 1;
        },
        kWaitMs));
    SendResult bulk;
    REQUIRE(send_one(client, kBulk, data_record(1, 1, 16ull * 1024 * kMiB), &bulk));
    REQUIRE(wait_until(
        [&] {
            pump_all();
            return bulk_side.sink.channel_bytes[1] >= 8 * kMiB;
        },
        kWaitMs));
    constexpr std::size_t kEventsSent = 400;
    std::size_t sent = 0;
    std::uint64_t next = now_ns();
    wait_until(
        [&] {
            pump_all();
            if (sent < kEventsSent && now_ns() >= next) {
                Record event = event_record(1);
                if (client.send(kEvents, std::span<const Record>(&event, 1)).code == SendCode::Accepted) ++sent;
                next = now_ns() + 2500000;
            }
            return sent >= kEventsSent && event_side.sink.event_delay_us.size() >= kEventsSent;
        },
        kWaitMs);
    const auto bulk_stats = client.link_stats(kBulk);
    const auto event_stats = client.link_stats(kEvents);
    REQUIRE(bulk_stats.has_value());
    REQUIRE(event_stats.has_value());
    const bool gso = client.totals().gso;
    std::printf("FIT marking [%s] events=%zu/%zu bulk_mib=%llu bulk_packets=%llu bulk_sends=%llu bulk_marked=%llu event_packets=%llu event_marked=%llu gso=%d\n",
                profile().tag.c_str(), event_side.sink.event_delay_us.size(), sent, static_cast<unsigned long long>(bulk_side.sink.channel_bytes[1] / kMiB),
                static_cast<unsigned long long>(bulk_stats->packets_sent), static_cast<unsigned long long>(bulk_stats->sends),
                static_cast<unsigned long long>(bulk_stats->marked_packets), static_cast<unsigned long long>(event_stats->packets_sent),
                static_cast<unsigned long long>(event_stats->marked_packets), int(gso));
    CHECK(sent == kEventsSent);
    CHECK(event_side.sink.event_delay_us.size() == kEventsSent);
    CHECK(bulk_side.sink.done.count(bulk.first_id) == 0); // The bulk was still in flight throughout.
    CHECK(bulk_stats->marked_packets == 0);
    CHECK(event_stats->marked_packets > 0);
    if (gso) CHECK(bulk_stats->packets_sent > bulk_stats->sends); // Trains: more than one packet a send.
    CHECK(bulk_side.sink.corrupt == 0);
}

TEST_CASE("quic fit: progress goes at most once per picoquic acknowledgement delay: a quarter round trip, at most 10 ms, at least 1 ms") {
    Pair pair;
    pair.connect();
    constexpr int kRecords = 2000;
    Sink& sink = pair.server_side->sink;
    const std::uint64_t t0 = now_ns();
    std::uint64_t next_send = t0;
    int sent = 0;
    const std::uint64_t deadline = t0 + std::uint64_t(kWaitMs) * 1000000;
    while (sink.done.size() < static_cast<std::size_t>(kRecords) && now_ns() < deadline) {
        while (sent < kRecords && now_ns() >= next_send && send_one(*pair.client, Pair::kLink, data_record(1 + sent % 4, 1, 256))) {
            ++sent;
            next_send += 250000; // Four records a millisecond, so on a short path the 1 ms floor is what binds.
        }
        pair.pump();
        std::this_thread::sleep_for(std::chrono::microseconds(100)); // The reader takes many times a millisecond, as a busy one does.
    }
    REQUIRE(sink.done.size() >= static_cast<std::size_t>(kRecords));
    const double span_ms = double(now_ns() - t0) / 1e6;
    const auto receiver = pair.server->link_stats(pair.server_side->link);
    REQUIRE(receiver.has_value());
    const std::uint64_t messages = receiver->progress_messages;
    const double paced_ms = std::max(std::min(profile().rtt_ms / 4.0, 10.0), 1.0); // The path's round trip is at least the profile's delay; 1 ms is picoquic's min_ack_delay.
    const double paced_bound = span_ms / (0.8 * paced_ms) + 2;
    std::printf("FIT progress_paced [%s] records=%d span_ms=%.0f progress_messages=%llu rtt_us=%llu paced_ms=%.2f bound=%.0f\n", profile().tag.c_str(), kRecords,
                span_ms, static_cast<unsigned long long>(messages), static_cast<unsigned long long>(receiver->rtt_us), paced_ms, paced_bound);
    CHECK(messages >= 1);
    CHECK(messages <= paced_bound); // budget fit.progress.paced
    CHECK(sink.corrupt == 0);
}

TEST_CASE("quic fit: cubic is selectable and carries the same traffic") {
    const auto cubic = [](QuicConfig& config) { config.congestion = CongestionControl::Cubic; };
    Pair pair(cubic, cubic);
    pair.connect();
    SendResult sent;
    REQUIRE(send_one(*pair.client, Pair::kLink, data_record(1, 1, 16 * kMiB), &sent));
    CHECK(pair.wait([&] { return pair.server_side->sink.done.count(sent.first_id) != 0; }, kWaitMs));
    CHECK(pair.server_side->sink.corrupt == 0);
}

TEST_CASE("quic fit: events and another channel pass a channel that has no peer credit") {
    Pair pair;
    pair.connect();
    const LinkId back = pair.server_side->link;
    Sink& sink = pair.server_side->sink;
    SendResult stuck;
    REQUIRE(send_one(*pair.client, Pair::kLink, data_record(1, 1, 64 * kMiB), &stuck));
    const auto level = [&] { return pair.server->link_stats(back)->inbound_bytes; };
    std::uint64_t stalled_level = 0;
    std::uint64_t changed_at = now_ns();
    REQUIRE(wait_until(
        [&] {
            pair.client_side->pump();
            const std::uint64_t now_level = level();
            if (now_level != stalled_level) {
                stalled_level = now_level;
                changed_at = now_ns();
            }
            return stalled_level > 0 && now_ns() - changed_at > 700000000ull;
        },
        30000));

    const auto arrival_ms = [&](std::uint64_t target) {
        const std::uint64_t begun = now_ns();
        const bool arrived = wait_until(
            [&] {
                pair.client_side->pump();
                return level() >= target;
            },
            8000);
        return arrived ? double(now_ns() - begun) / 1e6 : 1e9;
    };
    std::vector<Record> events;
    for (int i = 0; i < 5; ++i) events.push_back(event_record(1));
    REQUIRE(pair.client->send(Pair::kLink, std::span<const Record>(events)).accepted_records == 5);
    const double events_ms = arrival_ms(stalled_level + 5 * 64);
    SendResult second;
    REQUIRE(send_one(*pair.client, Pair::kLink, data_record(2, 1, 32 * kKiB), &second));
    const double second_ms = arrival_ms(stalled_level + 5 * 64 + 32 * kKiB);
    const double limit_ms = profile().rtt_ms / 2.0 + (profile().lossy ? profile().rtt_ms + 10.0 : 10.0) * kSlowdown;
    std::printf("FIT stalled [%s] bytes_held_while_stalled=%llu events_ms=%.1f second_channel_ms=%.1f limit_ms=%.1f\n", profile().tag.c_str(),
                static_cast<unsigned long long>(stalled_level), events_ms, second_ms, limit_ms);

    CHECK(pair.wait([&] { return sink.done.count(stuck.first_id) != 0 && sink.done.count(second.first_id) != 0 && sink.event_delay_us.size() >= 5; }, kWaitMs));
    CHECK(sink.corrupt == 0);
}

TEST_CASE("quic fit: a slow reader on six channels is held back and the connection stays up") {
    Pair pair;
    pair.connect();
    const LinkId back = pair.server_side->link;
    Sink& sink = pair.server_side->sink;
    std::vector<SendResult> sent(6);
    for (int i = 0; i < 6; ++i) REQUIRE(send_one(*pair.client, Pair::kLink, data_record(ChannelId(i + 1), 1, 16 * kMiB), &sent[i]));
    const std::uint64_t until = now_ns() + 3000000000ull;
    std::uint64_t peak = 0;
    while (now_ns() < until) {
        pair.client_side->pump();
        peak = std::max(peak, pair.server->link_stats(back)->inbound_bytes);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    const auto held = pair.server->link_stats(back);
    std::printf("FIT slow_reader [%s] peak_held_mib=%.1f ring_mib=%.1f server_connections=%llu\n", profile().tag.c_str(), double(peak) / 1048576.0,
                double(limits().data.chunk_bytes_per_link) / 1048576.0, static_cast<unsigned long long>(held->connections));
    CHECK(held->connections == 1);
    CHECK(peak <= limits().data.chunk_bytes_per_link); // budget fit.slow_reader.peak_held
    CHECK(pair.wait(
        [&] {
            for (const SendResult& result : sent)
                if (sink.done.count(result.first_id) == 0) return false;
            return true;
        },
        kWaitMs));
    const auto client_link = pair.client->link_stats(Pair::kLink);
    const auto server_link = pair.server->link_stats(back);
    std::printf("FIT slow_reader_errors [%s] client errors=%d last_error=%d ups_before_error=%d ups=%d downs=%d connections=%llu last_failure='%s' last_close='%s' "
                "last_violation='%s' warning='%s' | server errors=%d last_error=%d ups_before_error=%d connections=%llu last_close='%s' last_violation='%s' warning='%s'\n",
                profile().tag.c_str(), pair.client_side->errors, int(pair.client_side->last_error), pair.client_side->ups_before_error, pair.client_side->ups,
                pair.client_side->downs, static_cast<unsigned long long>(client_link->connections), client_link->last_failure.c_str(), client_link->last_close.c_str(),
                client_link->last_violation.c_str(), pair.client->warning().c_str(), pair.server_side->errors, int(pair.server_side->last_error),
                pair.server_side->ups_before_error, static_cast<unsigned long long>(server_link->connections), server_link->last_close.c_str(),
                server_link->last_violation.c_str(), pair.server->warning().c_str());
    const QuicTotals client_totals = pair.client->totals();
    const QuicTotals server_totals = pair.server->totals();
    std::printf("FIT slow_reader_totals [%s] client segments_sent=%llu datagrams_received=%llu socket_errors=%llu keys_undecided=%llu | server segments_sent=%llu "
                "datagrams_received=%llu socket_errors=%llu keys_undecided=%llu\n",
                profile().tag.c_str(), static_cast<unsigned long long>(client_totals.segments_sent), static_cast<unsigned long long>(client_totals.datagrams_received),
                static_cast<unsigned long long>(client_totals.socket_errors), static_cast<unsigned long long>(client_totals.keys_undecided),
                static_cast<unsigned long long>(server_totals.segments_sent), static_cast<unsigned long long>(server_totals.datagrams_received),
                static_cast<unsigned long long>(server_totals.socket_errors), static_cast<unsigned long long>(server_totals.keys_undecided));
    CHECK(pair.server_side->errors == 0);
    CHECK(pair.client_side->errors == 0);
    CHECK(client_link->connections == 1);
    CHECK(sink.corrupt == 0);
}

TEST_CASE("quic fit: the newest value of a latest-only key survives a lost datagram") {
    Pair pair;
    UdpRelay relay(address_of(*pair.server));
    pair.dial_address = relay.address();
    pair.connect();
    pair.wait([] { return false; }, 300);
    relay.drop_next(UdpRelay::From::Client, 150, 600);
    SendResult sent;
    REQUIRE(send_one(*pair.client, Pair::kLink, latest_record(3, 9, 200), &sent));
    Sink& sink = pair.server_side->sink;
    const bool arrived = pair.wait([&] { return sink.standalone >= 1; }, 10000);
    const auto stats = pair.client->link_stats(Pair::kLink);
    std::printf("FIT lost_datagram [%s] dropped=%d lost_by_transport=%llu arrived=%d\n", profile().tag.c_str(), relay.dropped(),
                static_cast<unsigned long long>(stats->datagrams_lost), int(arrived));
    CHECK(relay.dropped() == 1);
    CHECK(stats->datagrams_lost >= 1);
    CHECK(arrived);
    CHECK(pair.wait([&] { return pair.client->link_stats(Pair::kLink)->held_records == 0; }, 5000));
    CHECK(sink.standalone == 1);
}

TEST_CASE("quic fit: a latest-only value that arrived is not lost when the connection ends before it was read") {
    Pair pair;
    pair.connect();
    const LinkId back = pair.server_side->link;
    Sink& sink = pair.server_side->sink;
    SendResult sent;
    REQUIRE(send_one(*pair.client, Pair::kLink, latest_record(3, 9, 300), &sent));
    REQUIRE(wait_until(
        [&] {
            pair.client_side->pump();
            return pair.server->link_stats(back)->inbound_bytes > 0;
        },
        5000));
    wait_until(
        [&] {
            pair.client_side->pump();
            return false;
        },
        300);
    REQUIRE(QuicStackTesting::break_connection(*pair.server, back));
    REQUIRE(wait_until(
        [&] {
            pair.client_side->pump();
            return pair.client->link_stats(Pair::kLink)->connections >= 2 && pair.server->link_stats(back)->connections >= 2;
        },
        20000));
    const bool arrived = pair.wait([&] { return sink.standalone >= 1; }, 8000);
    pair.wait([] { return false; }, 500);
    std::printf("FIT datagram_across_connections [%s] arrived=%d delivered_times=%llu\n", profile().tag.c_str(), int(arrived), static_cast<unsigned long long>(sink.standalone));
    CHECK(arrived);
    CHECK(sink.standalone == 1);
}

TEST_CASE("quic fit: latest-only values the receiver has no room for are refused and arrive once it reads") {
    Pair pair([](QuicConfig& config) { config.limits.data.chunk_bytes_per_link = 128 * kKiB; });
    pair.connect();
    const LinkId back = pair.server_side->link;
    Sink& sink = pair.server_side->sink;
    std::vector<Record> values;
    for (RecordKey key = 1; key <= 64; ++key) values.push_back(latest_record(1 + (key - 1) / 16, key, 1000));
    REQUIRE(pair.client->send(Pair::kLink, std::span<const Record>(values)).accepted_records == 64);
    REQUIRE(wait_until(
        [&] {
            pair.client_side->pump();
            return pair.server->link_stats(back)->datagrams_refused > 0;
        },
        5000));
    const auto held = pair.server->link_stats(back);
    CHECK(held->inbound_bytes <= 128 * kKiB / 4 + 64 * 1128); // budget fit.datagram_refusal.held
    const bool all = pair.wait([&] { return sink.last_standalone.size() == 64; }, 20000);
    std::printf("FIT datagram_refusal [%s] refused=%llu requeued=%llu keys_delivered=%zu\n", profile().tag.c_str(),
                static_cast<unsigned long long>(pair.server->link_stats(back)->datagrams_refused),
                static_cast<unsigned long long>(pair.client->link_stats(Pair::kLink)->datagrams_requeued), sink.last_standalone.size());
    CHECK(all);
    CHECK(pair.wait([&] { return pair.client->link_stats(Pair::kLink)->held_records == 0; }, 10000));
    CHECK(sink.standalone_regressions == 0);
}

TEST_CASE("quic fit: a source that reads slowly is counted and reported and the stack carries on") {
    Pair pair;
    pair.connect();
    SendResult sent;
    REQUIRE(send_one(*pair.client, Pair::kLink, slow_data_record(1, 192 * kKiB, 3), &sent));
    std::vector<std::uint32_t> send_call_us;
    REQUIRE(pair.wait(
        [&] {
            const std::uint64_t begun = now_ns();
            send_one(*pair.client, Pair::kLink, event_record(1));
            send_call_us.push_back(static_cast<std::uint32_t>((now_ns() - begun) / 1000));
            return pair.server_side->sink.done.count(sent.first_id) != 0;
        },
        60000));
    const auto stats = pair.client->link_stats(Pair::kLink);
    REQUIRE(stats.has_value());
    const double send_p50_us = quantile(send_call_us, 0.5);
    std::printf("FIT slow_source [%s] slow_reads=%llu slowest_us=%llu send_calls=%zu send_call_p50_us=%.0f\n", profile().tag.c_str(),
                static_cast<unsigned long long>(stats->slow_source_reads), static_cast<unsigned long long>(stats->slow_source_max_us), send_call_us.size(), send_p50_us);
    CHECK(stats->slow_source_reads > 20);
    CHECK(stats->slow_source_max_us >= 2500);
    CHECK(pair.client->warning().find("source") != std::string::npos);
    CHECK(pair.server_side->sink.corrupt == 0);
}

TEST_CASE("quic fit: without segmentation offload the traffic is the same") {
    const auto plain = [](QuicConfig& config) {
        config.gso = false;
        config.gro = false;
    };
    Pair pair(plain, plain);
    pair.connect();
    Record record = data_record(1, 1, 8 * kMiB);
    const SendResult sent = pair.client->send(Pair::kLink, std::span<const Record>(&record, 1));
    REQUIRE(pair.wait([&] { return pair.server_side->sink.done.count(sent.first_id) != 0; }, 60000));
    const QuicTotals totals = pair.client->totals();
    std::printf("FIT gso_off [%s] gso_calls=%llu segments=%llu send_calls=%llu corrupt=%llu\n", profile().tag.c_str(), static_cast<unsigned long long>(totals.gso_calls),
                static_cast<unsigned long long>(totals.segments_sent), static_cast<unsigned long long>(totals.send_calls),
                static_cast<unsigned long long>(pair.server_side->sink.corrupt));
    CHECK(totals.gso_calls == 0);
    CHECK_FALSE(totals.gso);
    CHECK(totals.segments_sent > 1000);
    CHECK(pair.server_side->sink.corrupt == 0);
}

TEST_CASE("quic fit: a loop that times its waits through a timer descriptor carries the same traffic") {
    const auto timer = [](QuicConfig& config) { config.epoll_pwait2 = false; };
    Pair pair(timer, timer);
    pair.connect();
    Record record = data_record(1, 1, 4 * kMiB);
    const SendResult sent = pair.client->send(Pair::kLink, std::span<const Record>(&record, 1));
    std::vector<Record> events;
    for (int i = 0; i < 20; ++i) events.push_back(event_record());
    REQUIRE(pair.client->send(Pair::kLink, std::span<const Record>(events)).accepted_records == 20);
    REQUIRE(pair.wait([&] { return pair.server_side->sink.done.count(sent.first_id) != 0 && pair.server_side->sink.event_delay_us.size() == 20; }, 60000));
    CHECK(pair.server_side->sink.corrupt == 0);
    CHECK(pair.client->totals().loop_iterations > 10);
}

TEST_CASE("quic fit: a send buffer that fills stalls the sender until the device drains and no packet is lost for it") {
    if (profile().tag != "squeezed") {
        MESSAGE("this proof needs the squeezed device queue the profile runner sets up");
        return;
    }
    const auto small_buffers = [](QuicConfig& config) { config.socket_buffer_bytes = 16 * kKiB; };
    Pair pair(small_buffers, small_buffers);
    pair.connect();
    Record record = data_record(1, 1, 8 * kMiB);
    const SendResult sent = pair.client->send(Pair::kLink, std::span<const Record>(&record, 1));
    REQUIRE(pair.wait([&] { return pair.server_side->sink.done.count(sent.first_id) != 0; }, 120000));
    const QuicTotals totals = pair.client->totals();
    std::printf("FIT stalled_send [%s] send_would_block=%llu corrupt=%llu\n", profile().tag.c_str(), static_cast<unsigned long long>(totals.send_would_block),
                static_cast<unsigned long long>(pair.server_side->sink.corrupt));
    CHECK(totals.send_would_block > 0);
    CHECK(totals.send_would_block < 60000); // budget fit.stalled_send.would_block
    CHECK(pair.server_side->sink.corrupt == 0);
}

TEST_CASE("quic fit: an event flood leaves the data its share of the link") {
    if (profile().tag != "squeezed") {
        MESSAGE("this proof needs the rate-limited device queue the profile runner sets up");
        return;
    }
    Pair pair;
    pair.connect();
    Sink& sink = pair.server_side->sink;
    REQUIRE(send_one(*pair.client, Pair::kLink, data_record(1, 1, 256 * kMiB)));
    pair.wait([] { return false; }, 1000);
    const std::uint64_t data_before = sink.channel_bytes[1];
    const std::size_t events_before = sink.event_delay_us.size();
    constexpr double kSeconds = 3.0;
    const std::uint64_t started = now_ns();
    std::vector<Record> batch;
    while (double(now_ns() - started) / 1e9 < kSeconds) {
        batch.clear();
        for (int i = 0; i < 256; ++i) batch.push_back(event_record(1));
        pair.client->send(Pair::kLink, std::span<const Record>(batch));
        pair.pump();
        std::this_thread::sleep_for(std::chrono::microseconds(100)); // Still far over the link's 50,000 events a second, but the test thread does not hold the stack's lock without a break.
    }
    const double data_mbit = double(sink.channel_bytes[1] - data_before) * 8 / kSeconds / 1e6;
    const std::size_t events = sink.event_delay_us.size() - events_before;
    const auto stats = pair.client->link_stats(Pair::kLink);
    std::printf("FIT event_flood [%s] events=%zu event_mbit=%.1f data_mbit=%.1f held_records=%llu in_flight=%llu event_units=%llu data_units=%llu\n",
                profile().tag.c_str(), events, double(events) * 64 * 8 / kSeconds / 1e6, data_mbit, static_cast<unsigned long long>(stats->held_records),
                static_cast<unsigned long long>(stats->in_flight_bytes), static_cast<unsigned long long>(stats->event_units), static_cast<unsigned long long>(stats->data_units));
    std::printf("FIT event_flood_state [%s] client: %s | server: %s\n", profile().tag.c_str(), stats->state.c_str(), pair.server->link_stats(pair.server_side->link)->state.c_str());
    CHECK(stats->held_records > 1000);
    CHECK(sink.corrupt == 0);
}

TEST_CASE("quic fit: a source that fails again and again leaves no streams behind on either side") {
    Pair pair;
    pair.connect();
    constexpr int kFailures = 60;
    for (int i = 0; i < kFailures; ++i) {
        SendResult failing;
        REQUIRE(send_one(*pair.client, Pair::kLink, data_record(2, 1, 256 * kKiB, 8 * kKiB), &failing));
        const auto reset_handed_up = [&] { return pair.server_side->reassembler.stats().resets >= static_cast<std::uint64_t>(i + 1); };
        if (!pair.wait(reset_handed_up, 15000)) {
            const auto sender = pair.client->link_stats(Pair::kLink);
            const auto receiver = pair.server->link_stats(pair.server_side->link);
            std::printf("FIT stream_churn_stuck [%s] failure=%d resets_handed_up=%llu sender: %s violation='%s' | receiver: %s violation='%s'\n", profile().tag.c_str(), i,
                        static_cast<unsigned long long>(pair.server_side->reassembler.stats().resets), sender ? sender->state.c_str() : "",
                        sender ? sender->last_violation.c_str() : "", receiver ? receiver->state.c_str() : "", receiver ? receiver->last_violation.c_str() : "");
        }
        REQUIRE(reset_handed_up());
    }
    SendResult after;
    REQUIRE(send_one(*pair.client, Pair::kLink, data_record(2, 1, kMiB), &after));
    REQUIRE(pair.wait([&] { return pair.server_side->sink.done.count(after.first_id) != 0; }, 30000));
    const auto sender = pair.client->link_stats(Pair::kLink);
    const auto receiver = pair.server->link_stats(pair.server_side->link);
    REQUIRE(sender.has_value());
    REQUIRE(receiver.has_value());
    std::printf("FIT stream_churn [%s] failures=%d sender_streams_open=%llu receiver_streams_open=%llu streams_opened=%llu\n", profile().tag.c_str(), kFailures,
                static_cast<unsigned long long>(sender->tx_streams_open), static_cast<unsigned long long>(receiver->rx_streams_open),
                static_cast<unsigned long long>(sender->streams_opened));
    CHECK(sender->resets_in_band + sender->resets_by_stream >= static_cast<std::uint64_t>(kFailures));
    CHECK(sender->tx_streams_open <= 6); // budget fit.stream_churn.sender_open
    CHECK(receiver->rx_streams_open <= 6); // budget fit.stream_churn.receiver_open
    CHECK(pair.server_side->sink.corrupt == 0);
}

TEST_CASE("quic fit: a stream's credit grows with the path's bandwidth-delay product") {
    if (profile().rtt_ms == 0) {
        MESSAGE("this proof needs a path with a round trip, which the profile runner sets up");
        return;
    }
    Pair pair;
    pair.connect();
    constexpr std::uint64_t kBytes = 64 * kMiB;
    const std::uint64_t t0 = now_ns();
    SendResult sent;
    REQUIRE(send_one(*pair.client, Pair::kLink, data_record(1, 1, kBytes), &sent));
    REQUIRE(pair.wait([&] { return pair.server_side->sink.done.count(sent.first_id) != 0; }, kWaitMs));
    const double seconds = double(now_ns() - t0) / 1e9;
    const double goodput = double(kBytes) * 8 / seconds / 1e6;
    const double slots = double(sender_channel_slots(limits()));
    const double initial = std::min<double>(double(kMiB), double(limits().data.chunk_bytes_per_link) / 2.0 / (4.0 * slots));
    const double fixed_window_mbit = initial * 8 / (double(profile().rtt_ms) / 1000.0) / 1e6;
    std::printf("FIT window_growth [%s] goodput_mbit=%.0f initial_window_kib=%.0f rate_a_fixed_window_would_allow_mbit=%.0f\n", profile().tag.c_str(), goodput, initial / 1024.0,
                fixed_window_mbit);
    CHECK(pair.server_side->sink.corrupt == 0);
}
