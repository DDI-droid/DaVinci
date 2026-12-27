#include <sys/resource.h>
#include <time.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <filesystem>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "davinci/net/quic/quic_stack.hpp"
#include "davinci/net/quic/quic_testing.hpp"
#include "davinci/net/reassembly.hpp"

namespace {

using namespace dv::net;
using Clock = std::chrono::steady_clock;

constexpr std::size_t kMiB = 1024 * 1024;
constexpr std::size_t kUnit = 1200;
constexpr std::size_t kPeriod = 4 * kMiB;
constexpr LinkId kLink = 1;
constexpr std::uint64_t kLookEveryNs = 10000000; // The bench reads the link's counters at about an upper stack's frame rate, not at every tick.

std::atomic<bool> g_stop{false};

std::uint64_t now_ns() { return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count()); }

double cpu_seconds() {
    rusage usage{};
    ::getrusage(RUSAGE_SELF, &usage);
    return double(usage.ru_utime.tv_sec + usage.ru_stime.tv_sec) + double(usage.ru_utime.tv_usec + usage.ru_stime.tv_usec) / 1e6;
}

// Times the process was made to wait for a CPU, a sign the runner is short of them.
long involuntary_switches() {
    rusage usage{};
    ::getrusage(RUSAGE_SELF, &usage);
    return usage.ru_nivcsw;
}

double system_seconds() {
    rusage usage{};
    ::getrusage(RUSAGE_SELF, &usage);
    return double(usage.ru_stime.tv_sec) + double(usage.ru_stime.tv_usec) / 1e6;
}

std::uint64_t thread_cpu_ns() {
    timespec now{};
    ::clock_gettime(CLOCK_THREAD_CPUTIME_ID, &now);
    return static_cast<std::uint64_t>(now.tv_sec) * 1000000000ull + static_cast<std::uint64_t>(now.tv_nsec);
}

// The longest of some spans of time and when it ended, with a count of those of 5 ms or more.
struct Longest {
    std::uint64_t ns = 0;
    std::uint64_t ended_ns = 0;
    std::uint64_t over_5ms = 0;

    void note(std::uint64_t span_ns, std::uint64_t ended) {
        if (span_ns >= 5000000) ++over_5ms;
        if (span_ns <= ns) return;
        ns = span_ns;
        ended_ns = ended;
    }
};

constexpr std::uint64_t kSliceNs = 250000000; // The timelines' step.

double quantile(std::vector<std::uint32_t> values, double q) {
    if (values.empty()) return -1;
    std::sort(values.begin(), values.end());
    std::size_t index = static_cast<std::size_t>(q * double(values.size()));
    if (index >= values.size()) index = values.size() - 1;
    return double(values[index]);
}

struct Args {
    std::map<std::string, std::string> values;

    std::string get(const std::string& key, const std::string& fallback = "") const {
        const auto found = values.find(key);
        return found == values.end() ? fallback : found->second;
    }
    double number(const std::string& key, double fallback) const {
        const auto found = values.find(key);
        return found == values.end() ? fallback : std::atof(found->second.c_str());
    }
};

// Every option some role reads.
const std::set<std::string> kOptions = {
    "role", "host", "port", "listen", "cert", "key", "verify", "peers", "scenario", "run-s", "connect-s", "cap-s", "signal-dir", "series",
    "stamp-events", "probe", "cc", "cc-options", "train", "bypass", "gso", "gro", "first-window-mib", "handshake-ms", "event-hz", "baseline-s",
    "bulk-mib", "second-mib", "total-bytes", "break-at", "attempts", "attempt-s", "events-dscp", "data-dscp"};

Args parse(int argc, char** argv) {
    Args args;
    for (int i = 1; i < argc; i += 2) {
        const std::string option = argv[i];
        if (option.rfind("--", 0) != 0 || !kOptions.contains(option.substr(2)) || i + 1 == argc) {
            std::fprintf(stderr, "quic_bench: %s is no option, or has no value\n", argv[i]);
            std::exit(2);
        }
        args.values[option.substr(2)] = argv[i + 1];
    }
    return args;
}

// One shared buffer whose bytes repeat every four MiB, served as views so that a record of any size costs no memory.
class RepeatSource final : public RecordSource {
public:
    RepeatSource(std::uint64_t size, std::shared_ptr<std::vector<std::byte>> buffer) : size_(size), buffer_(std::move(buffer)) {}

    std::uint64_t size() const noexcept override { return size_; }

    BufferHandle read_chunk(std::uint64_t offset, std::size_t max_bytes) const override {
        if (offset >= size_ || max_bytes == 0) return {};
        const std::size_t amount = static_cast<std::size_t>(std::min<std::uint64_t>(size_ - offset, max_bytes));
        std::shared_ptr<const void> owner = buffer_;
        return std::make_shared<const Buffer>(std::move(owner), std::span<const std::byte>(buffer_->data() + offset % kPeriod, amount));
    }

private:
    std::uint64_t size_;
    std::shared_ptr<std::vector<std::byte>> buffer_;
};

std::shared_ptr<std::vector<std::byte>> make_pattern() {
    auto buffer = std::make_shared<std::vector<std::byte>>(kPeriod + 64 * 1024);
    for (std::size_t i = 0; i < buffer->size(); ++i) (*buffer)[i] = static_cast<std::byte>(((i % kPeriod) * 131 + 7) & 0xFF);
    return buffer;
}

class TimedEvent final : public RecordSource {
public:
    explicit TimedEvent(std::uint8_t phase) : bytes_(std::make_shared<std::vector<std::byte>>(64)) {
        const std::uint64_t now = now_ns();
        std::memcpy(bytes_->data(), &now, sizeof(now));
        (*bytes_)[8] = static_cast<std::byte>(phase);
    }
    std::uint64_t size() const noexcept override { return 64; }
    BufferHandle read_chunk(std::uint64_t offset, std::size_t max_bytes) const override {
        if (offset >= 64 || max_bytes == 0) return {};
        const std::size_t amount = static_cast<std::size_t>(std::min<std::uint64_t>(64 - offset, max_bytes));
        std::shared_ptr<const void> owner = bytes_;
        return std::make_shared<const Buffer>(std::move(owner), std::span<const std::byte>(bytes_->data() + offset, amount));
    }

private:
    std::shared_ptr<std::vector<std::byte>> bytes_;
};

Record event_record(std::uint8_t phase) {
    Record record;
    record.traffic = TrafficKind::Event;
    record.source = std::make_shared<TimedEvent>(phase);
    return record;
}

Record bulk_record(ChannelId channel, std::uint64_t size, const std::shared_ptr<std::vector<std::byte>>& pattern) {
    Record record;
    record.traffic = TrafficKind::Stream;
    record.channel = channel;
    record.source = std::make_shared<RepeatSource>(size, pattern);
    return record;
}

QueueLimits bench_limits() {
    QueueLimits q;
    q.max_links = 10;
    q.max_send_unit_bytes = kUnit;
    q.min_unit_cost = 256;
    q.max_events_per_round = 4;
    q.max_status_events = 64;
    q.data.records_per_link = 64;
    q.data.records_total = 128;
    q.data.records_per_channel = 32;
    q.data.channels_per_kind = 8;
    q.data.bytes_per_channel = 8 * kMiB;
    q.data.bytes_per_link = 64 * kMiB;
    q.data.bytes_total = 256 * kMiB;
    q.data.chunks_per_link = 1024;
    q.data.chunk_bytes_per_link = 256 * kMiB;
    q.data.chunk_bytes_total = 1024 * kMiB;
    q.events.records_per_link = 8192;
    q.events.records_total = 16384;
    q.events.bytes_per_link = 4 * kMiB;
    q.events.bytes_total = 16 * kMiB;
    q.events.chunks_per_link = 1024;
    q.events.chunk_bytes_per_link = 16 * kMiB;
    q.events.chunk_bytes_total = 64 * kMiB;
    return q;
}

QuicConfig make_config(const Args& args) {
    QuicConfig config;
    config.limits = bench_limits();
    config.identity.certificate_file = args.get("cert");
    config.identity.key_file = args.get("key");
    config.accept_peer = [](std::span<const std::byte>) { return true; };
    config.stream_window_bytes = 64 * kMiB;
    config.connection_window_bytes = 128 * kMiB;
    config.handshake_timeout_ms = static_cast<std::uint32_t>(args.number("handshake-ms", 4000));
    config.reconnect_min_ms = 50;
    config.reconnect_max_ms = 500;
    const std::string cc = args.get("cc", "bbr");
    config.congestion = cc == "cubic" ? CongestionControl::Cubic : cc == "c4" ? CongestionControl::C4 : CongestionControl::Bbr;
    config.bypass_priority_limit = static_cast<std::uint8_t>(args.number("bypass", 0));
    config.events_dscp = static_cast<std::uint8_t>(args.number("events-dscp", config.events_dscp));
    config.data_dscp = static_cast<std::uint8_t>(args.number("data-dscp", 0));
    config.gso = args.get("gso", "on") != "off";
    config.gro = args.get("gro", "on") != "off";
    config.probe = args.get("probe", "off") == "on";
    config.stamp_events = args.get("stamp-events", "off") == "on";
    config.packet_train_mode = args.get("train", "on") != "off";
    config.congestion_options = args.get("cc-options", "");
    config.first_window_bytes = static_cast<std::size_t>(args.number("first-window-mib", 0) * double(kMiB));
    if (args.values.count("listen")) config.listen = {args.get("listen")};
    return config;
}

// What the upper stack on one side sees: statuses, and every record through a reassembler into counters.
class Endpoint final : public ReassemblySink {
public:
    Endpoint(QuicStack& owner_stack, bool verify_content) : stack(owner_stack), verify(verify_content), reassembler(reassembly_limits_for(bench_limits(), 16 * kMiB, 64 * kMiB)) {}

    void pump() {
        std::array<LinkStatus, 16> statuses;
        for (;;) {
            const std::size_t count = stack.poll_status(statuses);
            for (std::size_t i = 0; i < count; ++i) status(statuses[i]);
            if (count < statuses.size()) break;
        }
        read();
    }

    void status(const LinkStatus& update) {
        if (update.kind == LinkStatusKind::Candidate && link == 0) link = update.link;
        if (update.kind == LinkStatusKind::Up) ++ups;
        if (update.kind == LinkStatusKind::Down) ++downs;
        if (update.kind == LinkStatusKind::Error) {
            ++errors;
            last_error = update.error;
            if (error_ns == 0) error_ns = now_ns();
        }
    }

    void read() {
        if (link == 0) return;
        for (int round = 0; round < 8; ++round) {
            const std::uint64_t begun = now_ns();
            const ReceiveResult result = receive_records(stack, link, scratch, reassembler, *this);
            const std::uint64_t ended = now_ns();
            calls.note(ended - begun, ended);
            slice_call_ns = std::max(slice_call_ns, ended - begun);
            if (!result.fragments) break;
            progressed = true;
        }
    }

    void chunk(const RecordFragment& fragment) override {
        const std::size_t size = fragment.payload ? fragment.payload->size() : 0;
        if (fragment.traffic == TrafficKind::Event) {
            if (fragment.record_offset == 0 && size >= 9) {
                std::uint64_t sent = 0;
                std::memcpy(&sent, fragment.payload->bytes().data(), sizeof(sent));
                const std::uint8_t phase = static_cast<std::uint8_t>(fragment.payload->bytes()[8]);
                const std::uint32_t delay = static_cast<std::uint32_t>((now_ns() - sent) / 1000);
                if (phase == 0) {
                    baseline_us.push_back(delay);
                    baseline_sent.emplace_back(fragment.id, sent);
                } else if (phase == 1) {
                    loaded_us.push_back(delay);
                    loaded_sent_ns.push_back(sent);
                    loaded_ids.push_back(fragment.id);
                } else if (phase == 3) {
                    second_us.push_back(delay);
                }
            }
            return;
        }
        const std::uint64_t arrived = now_ns();
        if (bulk_first_ns == 0) {
            bulk_first_ns = arrived;
            cpu_first = cpu_seconds();
            first_record = fragment.id;
        }
        if (fragment.id == first_record) {
            first_record_bytes += size;
            first_record_last_ns = arrived;
            add_to_bin(first_bins, arrived - bulk_first_ns, size);
        } else {
            if (later_first_ns == 0) later_first_ns = arrived;
            add_to_bin(later_bins, arrived - later_first_ns, size);
        }
        bulk_bytes += size;
        bulk_last_ns = arrived;
        if (verify) {
            const std::byte* bytes = fragment.payload->bytes().data();
            for (std::size_t i = 0; i < size; ++i)
                if (bytes[i] != static_cast<std::byte>((((fragment.record_offset + i) % kPeriod) * 131 + 7) & 0xFF)) ++corrupt;
        }
    }

    void completed(const RecordFragment& last, std::span<const BufferHandle>, bool) override {
        ++done[last.id];
        if (last.traffic != TrafficKind::Event && bulk_done_ns == 0) {
            bulk_done_ns = now_ns();
            cpu_done = cpu_seconds();
            bulk_bytes_first = bulk_bytes;
        }
    }

    void aborted(TrafficKind, ChannelId, RecordId, AbortReason) override { ++aborts; }

    // Bulk bytes received per 10 ms from a burst's first byte, for the first 15 s, so the ramp to the path's rate can be read off.
    static constexpr std::uint64_t kBinNs = 10000000;
    static constexpr std::size_t kBins = 1500;
    static void add_to_bin(std::vector<std::uint32_t>& bins, std::uint64_t since_ns, std::size_t size) {
        const std::size_t index = static_cast<std::size_t>(since_ns / kBinNs);
        if (index >= kBins) return;
        if (bins.size() <= index) bins.resize(index + 1, 0);
        bins[index] += static_cast<std::uint32_t>(size);
    }

    QuicStack& stack;
    bool verify;
    Reassembler reassembler;
    std::array<RecordFragment, 64> scratch;
    LinkId link = 0;
    int ups = 0;
    int downs = 0;
    int errors = 0;
    LinkError last_error = LinkError::None;
    std::uint64_t error_ns = 0;
    bool progressed = false;
    std::vector<std::uint32_t> baseline_us;
    std::vector<std::pair<RecordId, std::uint64_t>> baseline_sent;
    std::vector<std::uint32_t> loaded_us;
    std::vector<std::uint32_t> second_us;
    std::uint64_t bulk_bytes_first = 0;
    std::vector<std::uint64_t> loaded_sent_ns;
    std::vector<RecordId> loaded_ids;
    std::map<RecordId, int> done;
    std::uint64_t bulk_bytes = 0;
    std::uint64_t bulk_first_ns = 0;
    std::uint64_t bulk_done_ns = 0;
    std::uint64_t bulk_last_ns = 0;
    double cpu_first = 0;
    double cpu_done = 0;
    std::uint64_t corrupt = 0;
    std::uint64_t aborts = 0;
    RecordId first_record = 0;
    std::uint64_t first_record_bytes = 0;
    std::uint64_t first_record_last_ns = 0;
    std::uint64_t later_first_ns = 0;
    std::vector<std::uint32_t> first_bins;
    std::vector<std::uint32_t> later_bins;
    Longest calls; // Each receive call with its reassembly, lock waits included.
    std::uint64_t slice_call_ns = 0;
};

std::string bins_json(const std::vector<std::uint32_t>& bins) {
    std::string text = "[";
    for (std::size_t i = 0; i < bins.size(); ++i) text += (i ? "," : "") + std::to_string(bins[i]);
    return text + "]";
}

void sleep_us(int microseconds) { std::this_thread::sleep_for(std::chrono::microseconds(microseconds)); }

// Bench only: the link's probe every 50 ms, kept in memory and written out as CSV when the run ends.
class ProbeSeries {
public:
    static constexpr std::uint64_t kEveryNs = 50000000;

    ProbeSeries(QuicStack& owner, std::string file) : stack_(owner), file_(std::move(file)) {}

    void sample(LinkId link) {
        if (file_.empty() || link == 0) return;
        const std::uint64_t now = now_ns();
        if (now < next_ns_) return;
        next_ns_ = next_ns_ == 0 || now >= next_ns_ + kEveryNs ? now + kEveryNs : next_ns_ + kEveryNs;
        const auto probe = QuicStackTesting::probe(stack_, link);
        if (probe) rows_.push_back({now, *probe});
    }

    void write() const {
        if (file_.empty()) return;
        std::FILE* out = std::fopen(file_.c_str(), "w");
        if (out == nullptr) return;
        std::fprintf(out, "t_ns");
        for (const auto& field : fields(QuicProbe{})) std::fprintf(out, ",%s", field.first);
        for (const Row& row : rows_) {
            std::fprintf(out, "\n%llu", (unsigned long long)row.t_ns);
            for (const auto& field : fields(row.probe)) std::fprintf(out, ",%llu", (unsigned long long)field.second);
        }
        std::fprintf(out, "\n");
        std::fclose(out);
    }

    void print_last() const {
        std::printf("\"probe\":{");
        if (!rows_.empty()) {
            bool first = true;
            for (const auto& field : fields(rows_.back().probe)) {
                std::printf("%s\"%s\":%llu", first ? "" : ",", field.first, (unsigned long long)field.second);
                first = false;
            }
        }
        std::printf("},");
    }

private:
    struct Row {
        std::uint64_t t_ns;
        QuicProbe probe;
    };

    static std::vector<std::pair<const char*, std::uint64_t>> fields(const QuicProbe& probe) {
        return {
            {"at_us", std::uint64_t(probe.at_us)},
            {"in_transit", std::uint64_t(probe.in_transit)},
            {"cwin", std::uint64_t(probe.cwin)},
            {"pacing_rate", std::uint64_t(probe.pacing_rate)},
            {"rtt_us", std::uint64_t(probe.rtt_us)},
            {"cc_state", std::uint64_t(probe.cc_state)},
            {"cc_bw", std::uint64_t(probe.cc_bw)},
            {"stream_sent", std::uint64_t(probe.stream_sent)},
            {"stream_limit", std::uint64_t(probe.stream_limit)},
            {"stream_headroom_min", std::uint64_t(probe.stream_headroom_min)},
            {"connection_sent", std::uint64_t(probe.connection_sent)},
            {"connection_limit", std::uint64_t(probe.connection_limit)},
            {"credit_us", std::uint64_t(probe.credit_us)},
            {"connection_credit_us", std::uint64_t(probe.connection_credit_us)},
            {"cwin_us", std::uint64_t(probe.cwin_us)},
            {"open_us", std::uint64_t(probe.open_us)},
            {"idle_us", std::uint64_t(probe.idle_us)},
            {"stalled_us", std::uint64_t(probe.stalled_us)},
            {"acks", std::uint64_t(probe.acks)},
            {"acks_app_limited", std::uint64_t(probe.acks_app_limited)},
            {"acked_bytes", std::uint64_t(probe.acked_bytes)},
            {"packets_sent", std::uint64_t(probe.packets_sent)},
            {"packets_received", std::uint64_t(probe.packets_received)},
            {"trains", std::uint64_t(probe.trains)},
            {"trains_short", std::uint64_t(probe.trains_short)},
            {"trains_cwin", std::uint64_t(probe.trains_cwin)},
            {"trains_pacing", std::uint64_t(probe.trains_pacing)},
            {"trains_other", std::uint64_t(probe.trains_other)},
            {"ack_gap", std::uint64_t(probe.ack_gap)},
            {"ack_delay_us", std::uint64_t(probe.ack_delay_us)},
            {"ack_frequency", std::uint64_t(probe.ack_frequency)},
            {"rx_received", std::uint64_t(probe.rx_received)},
            {"rx_consumed", std::uint64_t(probe.rx_consumed)},
            {"rx_granted", std::uint64_t(probe.rx_granted)},
            {"rx_window", std::uint64_t(probe.rx_window)},
            {"rx_sharing", std::uint64_t(probe.rx_sharing)},
            {"grants", std::uint64_t(probe.grants)},
            {"doublings_held", std::uint64_t(probe.doublings_held)},
            {"doublings_quick", std::uint64_t(probe.doublings_quick)},
        };
    }

    QuicStack& stack_;
    std::string file_;
    std::uint64_t next_ns_ = 0;
    std::vector<Row> rows_;
};

// A link's events while its bulk ran, by send time: the first 30% of the bulk's span is the start, the rest is steady.
struct EventWindows {
    std::vector<std::uint32_t> during;
    std::vector<std::uint32_t> steady;
    std::vector<std::uint32_t> start;
    std::uint64_t steady_from = 0;
    std::uint64_t window_end = 0;
};

EventWindows event_windows(const Endpoint& endpoint) {
    EventWindows windows;
    const std::uint64_t bulk_end_ns = endpoint.bulk_done_ns > endpoint.bulk_first_ns ? endpoint.bulk_done_ns : endpoint.bulk_last_ns;
    // A first burst that never finished ends its windows where the client stopped sending its events.
    const std::uint64_t loaded_until = endpoint.loaded_sent_ns.empty() ? 0 : *std::max_element(endpoint.loaded_sent_ns.begin(), endpoint.loaded_sent_ns.end());
    windows.window_end = endpoint.bulk_done_ns > endpoint.bulk_first_ns ? bulk_end_ns : std::min(bulk_end_ns, std::max(loaded_until, endpoint.bulk_first_ns));
    windows.steady_from = endpoint.bulk_first_ns + (windows.window_end - endpoint.bulk_first_ns) * 3 / 10;
    for (std::size_t i = 0; i < endpoint.loaded_us.size() && windows.window_end > endpoint.bulk_first_ns; ++i) {
        if (endpoint.loaded_sent_ns[i] > windows.window_end) continue;
        windows.during.push_back(endpoint.loaded_us[i]);
        if (endpoint.loaded_sent_ns[i] >= windows.steady_from) windows.steady.push_back(endpoint.loaded_us[i]);
        else windows.start.push_back(endpoint.loaded_us[i]);
    }
    if (bulk_end_ns <= endpoint.bulk_first_ns) windows.during = endpoint.loaded_us;
    return windows;
}

// The steady events' delays split at the stamp the receiving network thread put on each: before it (sender, network, picoquic) and after it (handing up).
struct DelaySplit {
    std::vector<std::uint32_t> before_us;
    std::vector<std::uint32_t> after_us;
    std::map<std::uint64_t, std::uint32_t> before_by_sent; // Microseconds before the stamp, by send time.
    std::vector<std::uint32_t> idle_before_us; // The same for the events ahead of the bulk.
    double tail_before_us = -1; // Means over the events at or past the steady p99.
    double tail_after_us = -1;
};

DelaySplit split_at_stamps(const Endpoint& endpoint, const EventWindows& windows, const std::vector<EventStamp>& stamps) {
    std::map<RecordId, std::uint64_t> taken;
    for (const EventStamp& stamp : stamps) taken.emplace(stamp.id, stamp.taken_ns);
    DelaySplit split;
    for (const auto& [id, sent] : endpoint.baseline_sent)
        if (const auto found = taken.find(id); found != taken.end() && found->second >= sent)
            split.idle_before_us.push_back(static_cast<std::uint32_t>((found->second - sent) / 1000));
    const double p99 = quantile(windows.steady, 0.99);
    double tail_before = 0;
    double tail_after = 0;
    std::size_t tail = 0;
    for (std::size_t i = 0; i < endpoint.loaded_us.size(); ++i) {
        const std::uint64_t sent = endpoint.loaded_sent_ns[i];
        if (sent < windows.steady_from || sent > windows.window_end) continue;
        const auto found = taken.find(endpoint.loaded_ids[i]);
        if (found == taken.end() || found->second < sent) continue;
        const std::uint32_t before = std::min(static_cast<std::uint32_t>((found->second - sent) / 1000), endpoint.loaded_us[i]);
        const std::uint32_t after = endpoint.loaded_us[i] - before;
        split.before_us.push_back(before);
        split.after_us.push_back(after);
        split.before_by_sent[sent] = before;
        if (double(endpoint.loaded_us[i]) >= p99) {
            tail_before += before;
            tail_after += after;
            ++tail;
        }
    }
    if (tail > 0) {
        split.tail_before_us = tail_before / double(tail);
        split.tail_after_us = tail_after / double(tail);
    }
    return split;
}

void print_stats(const char* name, const std::optional<QuicLinkStats>& stats) {
    if (!stats) {
        std::printf("\"%s\":{}", name);
        return;
    }
    std::printf("\"%s\":{\"packets_sent\":%llu,\"packets_received\":%llu,\"bytes_sent\":%llu,\"event_units\":%llu,\"data_units\":%llu,\"datagrams_sent\":%llu,"
                "\"connections\":%llu,\"resumes_applied\":%llu,\"resumes_stale\":%llu,\"streams_opened\":%llu,"
                "\"in_flight\":%llu,\"rtt_min_us\":%llu,\"rtt_us\":%llu,\"cwin\":%llu,\"pending_peak\":%llu,\"held_records\":%llu,\"lost\":%llu,\"spurious\":%llu,"
                "\"local_path\":\"%s\",\"peer_path\":\"%s\",\"path_switches\":%llu,\"network_changes\":%llu,\"migrations\":%llu,\"paths_deleted\":%llu,"
                "\"last_failure\":\"%s\",\"last_close\":\"%s\",\"data_ahead_of_event_max\":%llu,\"progress_messages\":%llu,\"path_history\":\"%s\"}",
                name, (unsigned long long)stats->packets_sent, (unsigned long long)stats->packets_received, (unsigned long long)stats->bytes_sent,
                (unsigned long long)stats->event_units, (unsigned long long)stats->data_units, (unsigned long long)stats->datagrams_sent,
                (unsigned long long)stats->connections, (unsigned long long)stats->resumes_applied, (unsigned long long)stats->resumes_stale,
                (unsigned long long)stats->streams_opened, (unsigned long long)stats->in_flight_bytes, (unsigned long long)stats->rtt_min_us,
                (unsigned long long)stats->rtt_us, (unsigned long long)stats->cwin_bytes, (unsigned long long)stats->pending_peak_bytes,
                (unsigned long long)stats->held_records, (unsigned long long)stats->lost_packets, (unsigned long long)stats->spurious_losses, stats->local_path.c_str(),
                stats->peer_path.c_str(), (unsigned long long)stats->path_switches, (unsigned long long)stats->network_changes, (unsigned long long)stats->migrations,
                (unsigned long long)stats->paths_deleted, stats->last_failure.c_str(), stats->last_close.c_str(), (unsigned long long)stats->data_ahead_of_event_max_bytes,
                (unsigned long long)stats->progress_messages, stats->path_history.c_str());
}

// The picoquic settings the link's connection ran with, as the transport read them, and the socket buffers the kernel granted.
void print_settings(QuicStack& stack, LinkId link) {
    const auto probe = QuicStackTesting::probe(stack, link);
    const auto totals = stack.totals();
    if (!probe) {
        std::printf("\"settings\":{},");
        return;
    }
    std::printf("\"settings\":{\"cc\":\"%s\",\"cc_options\":\"%s\",\"train\":%d,\"max_ack_delay_us\":%llu,\"pmtud\":\"%s\",\"socket_receive_buffer\":%llu,"
                "\"socket_send_buffer\":%llu,\"gso\":%d},",
                probe->congestion.c_str(), probe->congestion_options.c_str(), int(probe->packet_train_mode), (unsigned long long)probe->max_ack_delay_us,
                probe->pmtud_required ? "required" : "default", (unsigned long long)totals.socket_receive_buffer, (unsigned long long)totals.socket_send_buffer,
                int(totals.gso));
}

int run_server(const Args& args) {
    QuicConfig config = make_config(args);
    QuicStack stack(std::move(config));
    if (!stack.error().empty()) {
        std::fprintf(stderr, "server cannot start: %s\n", stack.error().c_str());
        return 2;
    }
    Endpoint endpoint(stack, args.get("verify", "off") == "on");
    const double break_at = args.number("break-at", 0);
    const double total_bytes = args.number("total-bytes", 0);
    bool broken = false;
    std::uint64_t break_ns = 0;
    std::uint64_t first_after_break_ns = 0;
    std::uint64_t bytes_at_break = 0;
    std::uint64_t bytes_at_down = 0; // Bytes the old connection handed up after the break call stop counting at its Down.
    std::uint64_t down_ns = 0;
    std::uint64_t first_new_ns = 0;
    const double cpu_start = cpu_seconds();
    const std::uint64_t wall_start = now_ns();
    const double run_s = args.number("run-s", 600);
    std::fprintf(stderr, "listening %s\n", stack.local_addresses().front().c_str());
    std::fflush(stderr);
    ProbeSeries series(stack, args.get("series"));
    while (!g_stop.load() && double(now_ns() - wall_start) / 1e9 < run_s) {
        endpoint.progressed = false;
        endpoint.pump();
        series.sample(endpoint.link);
        if (break_at > 0 && !broken && endpoint.link != 0 && double(endpoint.bulk_bytes) >= break_at * total_bytes) {
            if (QuicStackTesting::break_connection(stack, endpoint.link)) {
                broken = true;
                break_ns = now_ns();
                bytes_at_break = endpoint.bulk_bytes;
            }
        }
        if (broken && down_ns == 0 && endpoint.downs >= 1) {
            down_ns = now_ns();
            bytes_at_down = endpoint.bulk_bytes;
        }
        if (down_ns != 0 && first_new_ns == 0 && endpoint.bulk_bytes > bytes_at_down) first_new_ns = now_ns();
        if (down_ns != 0 && first_after_break_ns == 0 && endpoint.bulk_bytes > bytes_at_down + 256 * 1024 && endpoint.ups >= 2) first_after_break_ns = now_ns();
        if (!endpoint.progressed) sleep_us(200);
    }
    const double cpu = cpu_seconds() - cpu_start;
    const auto stats = endpoint.link ? stack.link_stats(endpoint.link) : std::nullopt;
    const std::uint64_t bulk_end_ns = endpoint.bulk_done_ns > endpoint.bulk_first_ns ? endpoint.bulk_done_ns : endpoint.bulk_last_ns;
    const double bulk_s = bulk_end_ns > endpoint.bulk_first_ns ? double(bulk_end_ns - endpoint.bulk_first_ns) / 1e9 : 0;
    const std::uint64_t rate_bytes = endpoint.bulk_done_ns ? endpoint.bulk_bytes_first : endpoint.bulk_bytes;
    const double bulk_cpu_per_kib = rate_bytes && endpoint.cpu_done > endpoint.cpu_first ? (endpoint.cpu_done - endpoint.cpu_first) * 1e6 / (double(rate_bytes) / 1024.0) : 0.0;
    const QuicTotals server_totals = stack.totals();
    const double stack_cpu_per_kib = endpoint.bulk_bytes ? double(server_totals.loop_cpu_ns) / 1000.0 / (double(endpoint.bulk_bytes) / 1024.0) : 0.0;
    const EventWindows windows = event_windows(endpoint);
    const std::vector<std::uint32_t>& during = windows.during;
    const std::vector<std::uint32_t>& steady = windows.steady;
    const std::vector<std::uint32_t>& start = windows.start;
    const std::uint64_t steady_from = windows.steady_from;
    const std::uint64_t window_end = windows.window_end;
    std::printf("{\"role\":\"server\",\"bulk_cpu_us_per_kib\":%.2f,\"bulk_bytes\":%llu,\"bulk_seconds\":%.3f,\"bulk_mbit\":%.1f,\"cpu_seconds\":%.3f,\"corrupt\":%llu,\"aborts\":%llu,"
                "\"baseline_events\":%zu,\"baseline_p50_us\":%.0f,\"baseline_p99_us\":%.0f,\"loaded_events\":%zu,\"loaded_p50_us\":%.0f,\"loaded_p99_us\":%.0f,"
                "\"loaded_max_us\":%.0f,\"steady_events\":%zu,\"steady_p50_us\":%.0f,\"steady_p99_us\":%.0f,"
                "\"second_events\":%zu,\"second_p50_us\":%.0f,\"second_p95_us\":%.0f,\"baseline_p95_us\":%.0f,\"second_p99_us\":%.0f,\"second_max_us\":%.0f,\"stack_cpu_us_per_kib\":%.2f,"
                "\"records_done\":%zu,\"records_twice\":%d,\"resume_ms\":%.1f,\"bytes_at_break\":%llu,\"ups\":%d,\"downs\":%d,\"down_ms\":%.1f,\"first_new_byte_ms\":%.1f,"
                "\"bytes_after_break_before_down\":%llu,",
                bulk_cpu_per_kib, (unsigned long long)endpoint.bulk_bytes, bulk_s, bulk_s > 0 ? double(rate_bytes) * 8 / bulk_s / 1e6 : 0.0, cpu,
                (unsigned long long)endpoint.corrupt, (unsigned long long)endpoint.aborts, endpoint.baseline_us.size(), quantile(endpoint.baseline_us, 0.5),
                quantile(endpoint.baseline_us, 0.99), during.size(), quantile(during, 0.5), quantile(during, 0.99), quantile(during, 1.0), steady.size(),
                quantile(steady, 0.5), quantile(steady, 0.99), endpoint.second_us.size(), quantile(endpoint.second_us, 0.5), quantile(endpoint.second_us, 0.95), quantile(endpoint.baseline_us, 0.95), quantile(endpoint.second_us, 0.99),
                quantile(endpoint.second_us, 1.0), stack_cpu_per_kib, endpoint.done.size(), [&] {
                    int twice = 0;
                    for (const auto& entry : endpoint.done) twice += entry.second > 1 ? 1 : 0;
                    return twice;
                }(),
                first_after_break_ns ? double(first_after_break_ns - break_ns) / 1e6 : -1.0, (unsigned long long)bytes_at_break, endpoint.ups, endpoint.downs,
                down_ns ? double(down_ns - break_ns) / 1e6 : -1.0, first_new_ns ? double(first_new_ns - break_ns) / 1e6 : -1.0,
                (unsigned long long)(down_ns ? bytes_at_down - bytes_at_break : 0));
    const double first_record_s = endpoint.first_record_last_ns > endpoint.bulk_first_ns ? double(endpoint.first_record_last_ns - endpoint.bulk_first_ns) / 1e9 : 0;
    std::printf("\"first_done\":%d,\"start_events\":%zu,\"start_p50_us\":%.0f,\"start_p99_us\":%.0f,\"first_record_bytes\":%llu,\"first_record_seconds\":%.3f,"
                "\"first_record_mbit\":%.2f,\"first_bins_10ms\":%s,\"later_bins_10ms\":%s,",
                int(endpoint.bulk_done_ns != 0), start.size(), quantile(start, 0.5), quantile(start, 0.99), (unsigned long long)endpoint.first_record_bytes, first_record_s,
                first_record_s > 0 ? double(endpoint.first_record_bytes) * 8 / first_record_s / 1e6 : 0.0, bins_json(endpoint.first_bins).c_str(),
                bins_json(endpoint.later_bins).c_str());
    std::printf("\"bulk_first_ns\":%llu,\"bulk_done_ns\":%llu,\"bulk_last_ns\":%llu,\"steady_from_ns\":%llu,\"window_end_ns\":%llu,", (unsigned long long)endpoint.bulk_first_ns,
                (unsigned long long)endpoint.bulk_done_ns, (unsigned long long)endpoint.bulk_last_ns, (unsigned long long)steady_from, (unsigned long long)window_end);
    series.print_last();
    series.write();
    print_settings(stack, endpoint.link);
    print_stats("link", stats);
    std::printf("}\n");
    return 0;
}

// One stack holding every peer's link, as the node holds its iPads' and nodes': each link measured as run_server measures its one.
int run_receiver(const Args& args) {
    QuicStack stack(make_config(args));
    if (!stack.error().empty()) {
        std::fprintf(stderr, "receiver cannot start: %s\n", stack.error().c_str());
        return 2;
    }
    const std::size_t peers = static_cast<std::size_t>(args.number("peers", 1));
    const std::uint64_t wall_start = now_ns();
    const double run_s = args.number("run-s", 600);
    std::map<LinkId, std::unique_ptr<Endpoint>> endpoints;
    std::array<LinkStatus, 16> statuses;
    std::uint64_t cpu_first_ns = 0;
    std::uint64_t cpu_done_ns = 0;
    std::uint64_t reader_cpu_first = 0;
    std::uint64_t reader_cpu_done = 0;
    QuicTotals totals_first;
    QuicTotals totals_done;
    std::uint64_t bulk_origin_ns = 0;
    Longest passes; // Each pass of the reader over every link, while the bulk runs.
    std::uint64_t slice_pass_ns = 0;
    std::uint64_t slice_end_ns = 0;
    std::uint64_t slice_loop_cpu = 0;
    std::uint64_t slice_reader_cpu = 0;
    std::uint64_t slice_bytes = 0;
    std::string timeline; // Every 250 ms of the bulk: ms, network thread CPU ms, reader CPU ms, MiB handed up, longest reader pass ms, longest receive call ms.
    std::fprintf(stderr, "listening %s\n", stack.local_addresses().front().c_str());
    std::fflush(stderr);
    while (!g_stop.load() && double(now_ns() - wall_start) / 1e9 < run_s) {
        const std::uint64_t pass_begun = now_ns();
        for (;;) {
            const std::size_t count = stack.poll_status(statuses);
            for (std::size_t i = 0; i < count; ++i) {
                if (statuses[i].link == 0) continue;
                std::unique_ptr<Endpoint>& endpoint = endpoints[statuses[i].link];
                if (!endpoint) {
                    endpoint = std::make_unique<Endpoint>(stack, false);
                    endpoint->link = statuses[i].link;
                }
                endpoint->status(statuses[i]);
            }
            if (count < statuses.size()) break;
        }
        bool progressed = false;
        std::size_t started = 0;
        std::size_t done = 0;
        std::uint64_t handed = 0;
        for (auto& entry : endpoints) {
            Endpoint& endpoint = *entry.second;
            endpoint.progressed = false;
            endpoint.read();
            progressed = progressed || endpoint.progressed;
            started += endpoint.bulk_first_ns != 0 ? 1 : 0;
            done += endpoint.bulk_done_ns != 0 ? 1 : 0;
            handed += endpoint.bulk_bytes;
        }
        if (started > 0 && cpu_first_ns == 0) {
            totals_first = stack.totals();
            cpu_first_ns = totals_first.loop_cpu_ns;
            reader_cpu_first = thread_cpu_ns();
            bulk_origin_ns = now_ns();
            slice_end_ns = bulk_origin_ns + kSliceNs;
            slice_loop_cpu = cpu_first_ns;
            slice_reader_cpu = reader_cpu_first;
            slice_bytes = handed;
            for (auto& entry : endpoints) entry.second->calls = Longest{};
        }
        if (done >= peers && cpu_done_ns == 0) {
            totals_done = stack.totals();
            cpu_done_ns = totals_done.loop_cpu_ns;
            reader_cpu_done = thread_cpu_ns();
        }
        if (!progressed) sleep_us(50);
        const std::uint64_t pass_ended = now_ns();
        if (bulk_origin_ns == 0 || cpu_done_ns != 0) continue;
        passes.note(pass_ended - pass_begun, pass_ended);
        slice_pass_ns = std::max(slice_pass_ns, pass_ended - pass_begun);
        if (pass_ended < slice_end_ns) continue;
        const std::uint64_t loop_cpu = stack.totals().loop_cpu_ns;
        const std::uint64_t reader_cpu = thread_cpu_ns();
        std::uint64_t slice_call_ns = 0;
        for (auto& entry : endpoints) {
            slice_call_ns = std::max(slice_call_ns, entry.second->slice_call_ns);
            entry.second->slice_call_ns = 0;
        }
        char point[160];
        std::snprintf(point, sizeof(point), "%s[%.0f,%.1f,%.1f,%.2f,%.2f,%.2f]", timeline.empty() ? "" : ",", double(pass_ended - bulk_origin_ns) / 1e6,
                      double(loop_cpu - slice_loop_cpu) / 1e6, double(reader_cpu - slice_reader_cpu) / 1e6, double(handed - slice_bytes) / double(kMiB),
                      double(slice_pass_ns) / 1e6, double(slice_call_ns) / 1e6);
        timeline += point;
        slice_loop_cpu = loop_cpu;
        slice_reader_cpu = reader_cpu;
        slice_bytes = handed;
        slice_pass_ns = 0;
        while (slice_end_ns <= pass_ended) slice_end_ns += kSliceNs;
    }
    if (cpu_done_ns == 0) {
        totals_done = stack.totals();
        reader_cpu_done = thread_cpu_ns();
    }
    Longest calls;
    for (const auto& entry : endpoints) {
        if (entry.second->calls.ns > calls.ns) {
            calls.ns = entry.second->calls.ns;
            calls.ended_ns = entry.second->calls.ended_ns;
        }
        calls.over_5ms += entry.second->calls.over_5ms;
    }
    std::uint64_t bytes = 0;
    std::uint64_t first_ns = 0;
    for (const auto& entry : endpoints)
        if (entry.second->bulk_first_ns != 0 && (first_ns == 0 || entry.second->bulk_first_ns < first_ns)) first_ns = entry.second->bulk_first_ns;
    const auto offset_ms = [&](std::uint64_t ns) { return ns > first_ns ? double(ns - first_ns) / 1e6 : 0.0; };
    for (const auto& entry : endpoints) {
        const Endpoint& endpoint = *entry.second;
        const EventWindows windows = event_windows(endpoint);
        bytes += endpoint.bulk_bytes;
        std::printf("{\"role\":\"receiver\",\"link_id\":%llu,\"bulk_bytes\":%llu,\"bulk_first_ns\":%llu,\"bulk_done_ns\":%llu,\"bulk_last_ns\":%llu,\"aborts\":%llu,"
                    "\"baseline_events\":%zu,\"baseline_p50_us\":%.0f,\"baseline_p99_us\":%.0f,\"steady_events\":%zu,\"steady_p50_us\":%.0f,\"steady_p99_us\":%.0f,"
                    "\"ups\":%d,\"downs\":%d,\"errors\":%d,",
                    (unsigned long long)endpoint.link, (unsigned long long)endpoint.bulk_bytes, (unsigned long long)endpoint.bulk_first_ns,
                    (unsigned long long)endpoint.bulk_done_ns, (unsigned long long)endpoint.bulk_last_ns, (unsigned long long)endpoint.aborts, endpoint.baseline_us.size(),
                    quantile(endpoint.baseline_us, 0.5), quantile(endpoint.baseline_us, 0.99), windows.steady.size(), quantile(windows.steady, 0.5),
                    quantile(windows.steady, 0.99), endpoint.ups, endpoint.downs, endpoint.errors);
        const DelaySplit split = split_at_stamps(endpoint, windows, QuicStackTesting::stamps(stack, endpoint.link));
        std::printf("\"idle_before_p50_us\":%.0f,", quantile(split.idle_before_us, 0.5));
        std::printf("\"stamped\":%zu,\"before_p50_us\":%.0f,\"before_p99_us\":%.0f,\"after_p50_us\":%.0f,\"after_p99_us\":%.0f,\"tail_before_us\":%.0f,\"tail_after_us\":%.0f,",
                    split.before_us.size(), quantile(split.before_us, 0.5), quantile(split.before_us, 0.99), quantile(split.after_us, 0.5), quantile(split.after_us, 0.99),
                    split.tail_before_us, split.tail_after_us);
        // The link's five slowest steady events, as [sent, delay, before the stamp] in ms, sent from the first bulk byte of any link.
        std::vector<std::pair<std::uint32_t, std::uint64_t>> slowest;
        for (std::size_t i = 0; i < endpoint.loaded_us.size(); ++i)
            if (endpoint.loaded_sent_ns[i] >= windows.steady_from && endpoint.loaded_sent_ns[i] <= windows.window_end) slowest.emplace_back(endpoint.loaded_us[i], endpoint.loaded_sent_ns[i]);
        std::sort(slowest.begin(), slowest.end(), std::greater<>());
        std::printf("\"first_ms\":%.1f,\"done_ms\":%.1f,\"slowest\":[", offset_ms(endpoint.bulk_first_ns), offset_ms(endpoint.bulk_done_ns));
        for (std::size_t i = 0; i < std::min<std::size_t>(5, slowest.size()); ++i) {
            const auto before = split.before_by_sent.find(slowest[i].second);
            std::printf("%s[%.1f,%.2f,%.2f]", i ? "," : "", offset_ms(slowest[i].second), double(slowest[i].first) / 1000.0,
                        before == split.before_by_sent.end() ? -1.0 : double(before->second) / 1000.0);
        }
        std::printf("],");
        print_settings(stack, endpoint.link);
        print_stats("link", stack.link_stats(endpoint.link));
        std::printf("}\n");
    }
    const double kib = double(bytes) / 1024.0;
    const LoopBusy busy = QuicStackTesting::loop_busy(stack);
    std::printf("{\"role\":\"receiver_totals\",\"involuntary_switches\":%ld,\"links\":%zu,\"bulk_bytes\":%llu,\"stack_cpu_ns\":%llu,\"stack_cpu_us_per_kib\":%.3f,"
                "\"loop_busy_longest_us\":%.0f,\"loop_busy_ended_ms\":%.1f,\"loop_passes_over_5ms\":%llu,", involuntary_switches(), endpoints.size(),
                (unsigned long long)bytes, (unsigned long long)(cpu_done_ns > cpu_first_ns ? cpu_done_ns - cpu_first_ns : 0),
                kib > 0 && cpu_done_ns > cpu_first_ns ? double(cpu_done_ns - cpu_first_ns) / 1000.0 / kib : -1.0, double(busy.longest_ns) / 1000.0,
                offset_ms(busy.ended_ns), (unsigned long long)busy.over_5ms);
    // The bulk's span, from the reader's first bulk byte to every link done.
    std::printf("\"reader_cpu_ms\":%.1f,\"loop_iterations\":%llu,\"wakeups\":%llu,\"socket_receive_calls\":%llu,\"datagrams_received\":%llu,\"send_calls\":%llu,"
                "\"segments_sent\":%llu,\"reader_pass_longest_ms\":%.2f,\"reader_pass_longest_at_ms\":%.1f,\"reader_passes_over_5ms\":%llu,"
                "\"receive_call_longest_ms\":%.2f,\"receive_call_longest_at_ms\":%.1f,\"receive_calls_over_5ms\":%llu,\"timeline\":[%s]}\n",
                double(reader_cpu_done - reader_cpu_first) / 1e6, (unsigned long long)(totals_done.loop_iterations - totals_first.loop_iterations),
                (unsigned long long)(totals_done.wakeups - totals_first.wakeups), (unsigned long long)(totals_done.receive_calls - totals_first.receive_calls),
                (unsigned long long)(totals_done.datagrams_received - totals_first.datagrams_received), (unsigned long long)(totals_done.send_calls - totals_first.send_calls),
                (unsigned long long)(totals_done.segments_sent - totals_first.segments_sent), double(passes.ns) / 1e6, offset_ms(passes.ended_ns),
                (unsigned long long)passes.over_5ms, double(calls.ns) / 1e6, offset_ms(calls.ended_ns), (unsigned long long)calls.over_5ms, timeline.c_str());
    std::fflush(stdout);
    return 0;
}

void send_records(QuicStack& stack, std::vector<Record>& records, Endpoint& endpoint) {
    std::size_t sent = 0;
    while (sent < records.size() && !g_stop.load()) {
        const SendResult result = stack.send(kLink, std::span<const Record>(records.data() + sent, records.size() - sent));
        sent += result.accepted_records;
        if (sent < records.size()) {
            endpoint.pump();
            sleep_us(500);
        }
    }
}

int run_client(const Args& args) {
    QuicStack stack(make_config(args));
    if (!stack.error().empty()) {
        std::fprintf(stderr, "client cannot start: %s\n", stack.error().c_str());
        return 2;
    }
    Endpoint endpoint(stack, false);
    endpoint.link = kLink;
    const std::string target = args.get("host") + ":" + args.get("port", "4466");
    const std::vector<std::byte> bytes(reinterpret_cast<const std::byte*>(target.data()), reinterpret_cast<const std::byte*>(target.data()) + target.size());
    const std::uint64_t opened_ns = now_ns();
    stack.apply(LinkIntent{LinkIntentKind::Open, kLink, std::span<const std::byte>(bytes)});
    const std::string scenario = args.get("scenario", "events_behind_bulk");
    const double deadline_s = args.number("connect-s", 20);
    const bool stop_on_error = scenario == "unreachable";
    while (endpoint.ups == 0 && (endpoint.errors == 0 || !stop_on_error) && double(now_ns() - opened_ns) / 1e9 < deadline_s) {
        endpoint.pump();
        sleep_us(500);
    }
    if (scenario == "unreachable") {
        const double elapsed_ms = endpoint.error_ns ? double(endpoint.error_ns - opened_ns) / 1e6 : -1.0;
        std::printf("{\"role\":\"client\",\"scenario\":\"unreachable\",\"ups\":%d,\"errors\":%d,\"error\":%d,\"error_after_ms\":%.0f}\n", endpoint.ups,
                    endpoint.errors, int(endpoint.last_error), elapsed_ms);
        return 0;
    }
    if (endpoint.ups == 0) {
        std::printf("{\"role\":\"client\",\"failed\":\"no connection\",\"errors\":%d,\"error\":%d}\n", endpoint.errors, int(endpoint.last_error));
        return 1;
    }
    const int connect_errors = endpoint.errors;
    const auto pattern = make_pattern();
    const double event_hz = args.number("event-hz", 120);
    const std::uint64_t event_gap_ns = event_hz > 0 ? static_cast<std::uint64_t>(1e9 / event_hz) : 0;
    const double baseline_s = args.number("baseline-s", 3);
    const double cap_s = args.number("cap-s", 60);
    const std::uint64_t bulk_bytes = static_cast<std::uint64_t>(args.number("bulk-mib", 256)) * kMiB;
    std::uint64_t next_event = now_ns();
    ProbeSeries series(stack, args.get("series"));
    auto tick = [&](std::uint8_t phase) {
        endpoint.pump();
        series.sample(kLink);
        if (event_gap_ns && now_ns() >= next_event) {
            Record record = event_record(phase);
            stack.send(kLink, std::span<const Record>(&record, 1));
            next_event += event_gap_ns;
        }
        sleep_us(1000);
    };

    if (scenario == "batching") {
        const auto before_trickle = stack.link_stats(kLink);
        for (int i = 0; i < 100; ++i) {
            Record record = event_record(0);
            stack.send(kLink, std::span<const Record>(&record, 1));
            for (int slept = 0; slept < 50; ++slept) {
                endpoint.pump();
                sleep_us(1000);
            }
        }
        const auto after_trickle = stack.link_stats(kLink);
        std::vector<Record> burst;
        for (int i = 0; i < 5000; ++i) burst.push_back(event_record(1));
        send_records(stack, burst, endpoint);
        const std::uint64_t waited = now_ns();
        while (double(now_ns() - waited) / 1e9 < 5) {
            endpoint.pump();
            sleep_us(1000);
        }
        const auto after_burst = stack.link_stats(kLink);
        std::printf("{\"role\":\"client\",\"scenario\":\"batching\",\"trickle_events\":100,\"trickle_packets\":%llu,\"burst_events\":5000,\"burst_packets\":%llu}\n",
                    (unsigned long long)(after_trickle->packets_sent - before_trickle->packets_sent),
                    (unsigned long long)(after_burst->packets_sent - after_trickle->packets_sent));
        return 0;
    }

    if (scenario == "handshakes") {
        const int attempts = static_cast<int>(args.number("attempts", 200));
        const double attempt_s = args.number("attempt-s", 15);
        std::vector<std::uint32_t> times_us;
        int errored_first = 0;
        int never_up = 0;
        std::string first_failure;
        std::string first_close;
        std::string never_up_detail;
        LinkId previous = kLink;
        for (int i = 0; i < attempts && !g_stop.load(); ++i) {
            const LinkId id = 100 + static_cast<LinkId>(i);
            const IntentResult close_result = stack.apply(LinkIntent{LinkIntentKind::Close, previous, {}});
            const std::uint64_t begun = now_ns();
            const IntentResult open_result = stack.apply(LinkIntent{LinkIntentKind::Open, id, std::span<const std::byte>(bytes)});
            bool up = false;
            bool errored = false;
            while (!up && double(now_ns() - begun) / 1e9 < attempt_s) {
                std::array<LinkStatus, 16> statuses;
                const std::size_t count = stack.poll_status(statuses);
                for (std::size_t k = 0; k < count; ++k) {
                    if (statuses[k].link != id) continue;
                    if (statuses[k].kind == LinkStatusKind::Up) up = true;
                    if (statuses[k].kind == LinkStatusKind::Error) errored = true;
                }
                if (errored && first_failure.empty()) {
                    const auto stats = stack.link_stats(id);
                    if (stats) {
                        first_failure = stats->last_failure;
                        first_close = stats->last_close;
                    }
                }
                if (!up) sleep_us(300);
            }
            if (errored) ++errored_first;
            if (!up && never_up_detail.empty()) {
                const auto stats = stack.link_stats(id);
                char text[900];
                std::snprintf(text, sizeof(text), "attempt=%d open=%d close=%d exists=%d connections=%llu packets_sent=%llu packets_received=%llu last_failure=%s last_close=%s state=[%s]", i,
                              int(open_result), int(close_result), int(stats.has_value()), static_cast<unsigned long long>(stats ? stats->connections : 0),
                              static_cast<unsigned long long>(stats ? stats->packets_sent : 0), static_cast<unsigned long long>(stats ? stats->packets_received : 0),
                              stats ? stats->last_failure.c_str() : "", stats ? stats->last_close.c_str() : "", stats ? stats->state.c_str() : "");
                never_up_detail = text;
            }
            if (!up) ++never_up;
            else times_us.push_back(static_cast<std::uint32_t>((now_ns() - begun) / 1000));
            previous = id;
        }
        std::printf("{\"role\":\"client\",\"scenario\":\"handshakes\",\"attempts\":%d,\"errored_first\":%d,\"never_up\":%d,\"p50_ms\":%.1f,\"p99_ms\":%.1f,\"max_ms\":%.1f,"
                    "\"first_failure\":\"%s\",\"first_close\":\"%s\",\"never_up_detail\":\"%s\"}\n",
                    attempts, errored_first, never_up, quantile(times_us, 0.5) / 1000.0, quantile(times_us, 0.99) / 1000.0, quantile(times_us, 1.0) / 1000.0, first_failure.c_str(),
                    first_close.c_str(), never_up_detail.c_str());
        return 0;
    }

    if (scenario == "migrate") {
        const std::filesystem::path signals = args.get("signal-dir");
        std::vector<Record> bulk{bulk_record(1, bulk_bytes, pattern)};
        send_records(stack, bulk, endpoint);
        const std::uint64_t started = now_ns();
        while (double(now_ns() - started) / 1e9 < 1.0) tick(1);
        const std::string path_before = stack.link_stats(kLink)->local_path;
        const std::uint64_t bytes_before = endpoint.bulk_bytes;
        { std::FILE* request = std::fopen((signals / "switch.request").c_str(), "w"); if (request) std::fclose(request); }
        const std::uint64_t waited = now_ns();
        while (!std::filesystem::exists(signals / "switch.done") && double(now_ns() - waited) / 1e9 < 20) tick(1);
        const std::uint64_t switched_ns = now_ns();
        double moved_ms = -1;
        const std::uint64_t first_downs = static_cast<std::uint64_t>(endpoint.downs);
        while (double(now_ns() - switched_ns) / 1e9 < cap_s) {
            tick(1);
            const auto stats = stack.link_stats(kLink);
            if (stats && moved_ms < 0 && stats->local_path != path_before) moved_ms = double(now_ns() - switched_ns) / 1e6;
            if (stats && stats->held_data_records == 0) break;
        }
        const std::uint64_t settled = now_ns();
        while (double(now_ns() - settled) / 1e9 < 1.0) tick(2);
        std::printf("{\"role\":\"client\",\"scenario\":\"migrate\",\"path_before\":\"%s\",\"moved_ms\":%.1f,\"bulk_done\":%d,\"downs\":%llu,\"bytes_sent_before_switch_mib\":%.1f,",
                    path_before.c_str(), moved_ms, int(stack.link_stats(kLink)->held_data_records == 0), (unsigned long long)(static_cast<std::uint64_t>(endpoint.downs) - first_downs),
                    double(bytes_before) / 1048576.0);
        print_stats("link", stack.link_stats(kLink));
        std::printf("}\n");
        return 0;
    }

    if (scenario == "hub") {
        const int peers = static_cast<int>(args.number("peers", 8));
        const int base_port = std::atoi(args.get("port", "4466").c_str());
        std::vector<std::vector<std::byte>> endpoints;
        endpoints.reserve(static_cast<std::size_t>(peers));
        for (int i = 1; i < peers; ++i) {
            const std::string text = args.get("host") + ":" + std::to_string(base_port + i);
            endpoints.emplace_back(reinterpret_cast<const std::byte*>(text.data()), reinterpret_cast<const std::byte*>(text.data()) + text.size());
            stack.apply(LinkIntent{LinkIntentKind::Open, kLink + LinkId(i), std::span<const std::byte>(endpoints.back())});
        }
        const std::uint64_t waited = now_ns();
        while (endpoint.ups < peers && double(now_ns() - waited) / 1e9 < deadline_s) {
            endpoint.pump();
            sleep_us(500);
        }
        if (endpoint.ups < peers) {
            std::printf("{\"role\":\"client\",\"failed\":\"only %d of %d links came up\",\"errors\":%d,\"error\":%d}\n", endpoint.ups, peers, endpoint.errors, int(endpoint.last_error));
            return 1;
        }
        auto events_on_every_link = [&](std::uint8_t phase) {
            endpoint.pump();
            if (event_gap_ns && now_ns() >= next_event) {
                for (int i = 0; i < peers; ++i) {
                    Record record = event_record(phase);
                    stack.send(kLink + LinkId(i), std::span<const Record>(&record, 1));
                }
                next_event += event_gap_ns;
            }
            sleep_us(1000);
        };
        const std::uint64_t baseline_until = now_ns() + static_cast<std::uint64_t>(baseline_s * 1e9);
        while (now_ns() < baseline_until) events_on_every_link(0);
        const std::uint64_t cpu_before = stack.totals().loop_cpu_ns;
        const std::uint64_t started = now_ns();
        const std::uint64_t each = bulk_bytes / static_cast<std::uint64_t>(peers);
        for (int i = 0; i < peers; ++i) {
            Record record = bulk_record(1, each, pattern);
            stack.send(kLink + LinkId(i), std::span<const Record>(&record, 1));
        }
        bool done = false;
        std::uint64_t next_look = now_ns();
        while (!done && double(now_ns() - started) / 1e9 < cap_s) {
            events_on_every_link(1);
            if (now_ns() < next_look) continue;
            next_look += kLookEveryNs;
            done = true;
            for (int i = 0; i < peers && done; ++i) done = stack.link_stats(kLink + LinkId(i))->held_data_records == 0;
        }
        const double seconds = double(now_ns() - started) / 1e9;
        const std::uint64_t stack_cpu = stack.totals().loop_cpu_ns - cpu_before;
        const std::uint64_t settle = now_ns();
        while (double(now_ns() - settle) / 1e9 < 1.0) events_on_every_link(2);
        std::uint64_t most_ahead = 0;
        for (int i = 0; i < peers; ++i) most_ahead = std::max(most_ahead, stack.link_stats(kLink + LinkId(i))->data_ahead_of_event_max_bytes);
        const auto totals = stack.totals();
        std::printf("{\"role\":\"client\",\"scenario\":\"hub\",\"links\":%d,\"bulk_done\":%d,\"bulk_mib\":%llu,\"seconds\":%.3f,\"stack_cpu_us_per_kib\":%.2f,\"data_ahead_of_event_max\":%llu,"
                    "\"loop_iterations\":%llu,\"send_calls\":%llu,\"segments_sent\":%llu,\"receive_calls\":%llu}\n",
                    peers, int(done), (unsigned long long)(bulk_bytes / kMiB), seconds, double(stack_cpu) / 1000.0 / (double(each * static_cast<std::uint64_t>(peers)) / 1024.0),
                    (unsigned long long)most_ahead, (unsigned long long)totals.loop_iterations, (unsigned long long)totals.send_calls, (unsigned long long)totals.segments_sent,
                    (unsigned long long)totals.receive_calls);
        return 0;
    }

    if (scenario == "resume") {
        std::vector<Record> records;
        for (int i = 0; i < 12; ++i) records.push_back(bulk_record(1 + i % 3, bulk_bytes / 12, pattern));
        send_records(stack, records, endpoint);
        const std::uint64_t started = now_ns();
        while (double(now_ns() - started) / 1e9 < cap_s) {
            endpoint.pump();
            const auto stats = stack.link_stats(kLink);
            if (stats && stats->held_records == 0 && stats->connections >= 2) break;
            sleep_us(500);
        }
        std::printf("{\"role\":\"client\",\"scenario\":\"resume\",");
        print_stats("link", stack.link_stats(kLink));
        std::printf("}\n");
        return 0;
    }

    const std::uint64_t baseline_end = now_ns() + static_cast<std::uint64_t>(baseline_s * 1e9);
    while (now_ns() < baseline_end) tick(0);
    const double cpu_before = cpu_seconds();
    const double system_before = system_seconds();
    const std::uint64_t stack_cpu_before = stack.totals().loop_cpu_ns;
    const std::uint64_t bulk_start = now_ns();
    const auto before_bulk = stack.link_stats(kLink);
    std::uint64_t slice_cpu = stack_cpu_before;
    std::uint64_t slice_bytes = before_bulk ? before_bulk->record_stream_bytes : 0;
    std::string timeline; // Every 250 ms of the bulk: ms, network thread CPU ms, MiB the transport took.
    std::vector<Record> bulk{bulk_record(1, bulk_bytes, pattern)};
    send_records(stack, bulk, endpoint);
    bool first_done = false;
    std::uint64_t next_trace = now_ns() + kSliceNs;
    std::uint64_t next_look = now_ns();
    while (double(now_ns() - bulk_start) / 1e9 < cap_s) {
        tick(1);
        if (now_ns() < next_look) continue;
        next_look += kLookEveryNs;
        const auto stats = stack.link_stats(kLink);
        if (stats && now_ns() >= next_trace) {
            next_trace += kSliceNs;
            std::fprintf(stderr, "TRACE t=%.2f in_flight=%llu cwin=%llu rtt_us=%llu rtt_min_us=%llu pending=%llu held=%llu\n", double(now_ns() - bulk_start) / 1e9,
                         (unsigned long long)stats->in_flight_bytes, (unsigned long long)stats->cwin_bytes, (unsigned long long)stats->rtt_us,
                         (unsigned long long)stats->rtt_min_us, (unsigned long long)stats->pending_peak_bytes, (unsigned long long)stats->held_records);
            const std::uint64_t loop_cpu = stack.totals().loop_cpu_ns;
            char point[96];
            std::snprintf(point, sizeof(point), "%s[%.0f,%.1f,%.2f]", timeline.empty() ? "" : ",", double(now_ns() - bulk_start) / 1e6, double(loop_cpu - slice_cpu) / 1e6,
                          double(stats->record_stream_bytes - slice_bytes) / double(kMiB));
            timeline += point;
            slice_cpu = loop_cpu;
            slice_bytes = stats->record_stream_bytes;
        }
        if (stats && stats->held_data_records == 0) {
            first_done = true;
            break;
        }
    }
    const double cpu_used = cpu_seconds() - cpu_before;
    const double system_used = system_seconds() - system_before;
    const std::uint64_t bulk_end = now_ns();
    const double seconds = double(bulk_end - bulk_start) / 1e9;
    const std::uint64_t stack_cpu = stack.totals().loop_cpu_ns - stack_cpu_before; // To the receiver's word that it has every byte, where plain picoquic's sender stops its count.
    const std::uint64_t settle = now_ns();
    while (double(now_ns() - settle) / 1e9 < 1.0) tick(2);
    const std::uint64_t settle_cpu = stack.totals().loop_cpu_ns - stack_cpu_before - stack_cpu;
    const std::uint64_t second_mib = static_cast<std::uint64_t>(args.number("second-mib", 0));
    if (second_mib > 0) {
        const std::uint64_t idle_until = now_ns() + 2500000000ull;
        while (now_ns() < idle_until) tick(2);
        std::vector<Record> again{bulk_record(1, second_mib * kMiB, pattern)};
        send_records(stack, again, endpoint);
        const std::uint64_t second_start = now_ns();
        std::uint64_t next_second_look = now_ns();
        while (double(now_ns() - second_start) / 1e9 < cap_s) {
            tick(3);
            if (now_ns() < next_second_look) continue;
            next_second_look += kLookEveryNs;
            const auto stats = stack.link_stats(kLink);
            if (stats && stats->held_data_records == 0) break;
        }
        const std::uint64_t settled = now_ns();
        while (double(now_ns() - settled) / 1e9 < 1.0) tick(2);
    }
    const auto totals = stack.totals();
    std::printf("{\"role\":\"client\",\"scenario\":\"%s\",\"connect_errors\":%d,\"bulk_mib\":%llu,\"seconds\":%.3f,\"cpu_seconds\":%.3f,\"cpu_us_per_kib\":%.2f,\"sys_us_per_kib\":%.2f,\"stack_cpu_us_per_kib\":%.2f,"
                "\"gso\":%d,\"gro\":%d,\"send_calls\":%llu,\"segments_sent\":%llu,\"gso_calls\":%llu,"
                "\"send_would_block\":%llu,\"loop_iterations\":%llu,\"wakeups\":%llu,\"receive_calls\":%llu,\"datagrams_received\":%llu,",
                scenario.c_str(), connect_errors, (unsigned long long)(bulk_bytes / kMiB), seconds, cpu_used, cpu_used * 1e6 / (double(bulk_bytes) / 1024.0),
                system_used * 1e6 / (double(bulk_bytes) / 1024.0), double(stack_cpu) / 1000.0 / (double(bulk_bytes) / 1024.0), int(totals.gso), int(totals.gro), (unsigned long long)totals.send_calls, (unsigned long long)totals.segments_sent, (unsigned long long)totals.gso_calls,
                (unsigned long long)totals.send_would_block, (unsigned long long)totals.loop_iterations, (unsigned long long)totals.wakeups,
                (unsigned long long)totals.receive_calls, (unsigned long long)totals.datagrams_received);
    std::printf("\"cc\":\"%s\",\"bypass\":%d,\"first_done\":%d,\"stack_cpu_ns\":%llu,\"downs\":%d,\"errors\":%d,", args.get("cc", "bbr").c_str(),
                int(args.number("bypass", 0)), int(first_done), (unsigned long long)stack_cpu, endpoint.downs, endpoint.errors);
    std::printf("\"bulk_start_ns\":%llu,\"bulk_end_ns\":%llu,\"involuntary_switches\":%ld,\"settle_cpu_ns\":%llu,\"timeline\":[%s],", (unsigned long long)bulk_start,
                (unsigned long long)bulk_end, involuntary_switches(), (unsigned long long)settle_cpu, timeline.c_str());
    series.print_last();
    series.write();
    print_settings(stack, kLink);
    print_stats("link", stack.link_stats(kLink));
    std::printf("}\n");
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    const Args args = parse(argc, argv);
    std::signal(SIGTERM, [](int) { g_stop = true; });
    std::signal(SIGINT, [](int) { g_stop = true; });
    const std::string role = args.get("role");
    if (role == "server") return run_server(args);
    if (role == "receiver") return run_receiver(args);
    if (role == "client") return run_client(args);
    std::fprintf(stderr, "usage: quic_bench --role server|receiver|client --cert file --key file ...\n");
    return 2;
}
