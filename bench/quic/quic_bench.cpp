#include <sys/epoll.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/timerfd.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <filesystem>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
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

double system_seconds() {
    rusage usage{};
    ::getrusage(RUSAGE_SELF, &usage);
    return double(usage.ru_stime.tv_sec) + double(usage.ru_stime.tv_usec) / 1e6;
}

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

Args parse(int argc, char** argv) {
    Args args;
    for (int i = 1; i + 1 < argc; i += 2) args.values[argv[i] + 2] = argv[i + 1];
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
    config.limits.max_links = static_cast<std::size_t>(args.number("max-links", double(config.limits.max_links)));
    config.identity.certificate_file = args.get("cert");
    config.identity.key_file = args.get("key");
    config.accept_peer = [](std::span<const std::byte>) { return true; };
    config.stream_window_bytes = static_cast<std::size_t>(args.number("stream-window-mib", 64) * double(kMiB));
    config.connection_window_bytes = static_cast<std::size_t>(args.number("connection-window-mib", 128) * double(kMiB));
    config.socket_buffer_bytes = static_cast<std::size_t>(args.number("socket-buffer-mib", 32) * double(kMiB));
    config.send_buffer_bytes = static_cast<std::size_t>(args.number("send-buffer-mib", 0) * double(kMiB));
    config.max_train_packets = static_cast<std::uint32_t>(args.number("max-train", 32));
    config.send_pass_packets = static_cast<std::uint32_t>(args.number("send-pass", 0));
    config.send_pass_one_time = args.get("send-time", "train") == "pass";
    config.progress_paced = args.get("progress", "each") == "paced";
    config.mtu_max = static_cast<std::uint32_t>(args.number("mtu-max", 1500));
    config.pmtud_policy = static_cast<int>(args.number("pmtud", -1));
    config.padding_multiple = static_cast<std::uint32_t>(args.number("padding-multiple", 0));
    config.preemptive_repeat = args.get("preemptive-repeat", "off") == "on";
    config.min_ack_delay_us = static_cast<std::int64_t>(args.number("min-ack-delay-us", -1));
    config.max_ack_delay_us = static_cast<std::int64_t>(args.number("max-ack-delay-us", -1));
    config.handshake_timeout_ms = static_cast<std::uint32_t>(args.number("handshake-ms", 4000));
    config.reconnect_min_ms = 50;
    config.reconnect_max_ms = 500;
    const std::string cc = args.get("cc", "bbr");
    config.congestion = cc == "cubic" ? CongestionControl::Cubic : cc == "c4" ? CongestionControl::C4 : CongestionControl::Bbr;
    config.inflight_cap = args.get("cap", "on") != "off";
    config.inflight_cap_factor = args.number("cap-factor", config.inflight_cap_factor);
    config.bypass_priority_limit = static_cast<std::uint8_t>(args.number("bypass", 0));
    config.events_dscp = static_cast<std::uint8_t>(args.number("events-dscp", 0));
    config.data_dscp = static_cast<std::uint8_t>(args.number("data-dscp", 0));
    config.gso = args.get("gso", "on") != "off";
    config.gro = args.get("gro", "on") != "off";
    config.probe = args.get("probe", "off") == "on";
    config.packet_train_mode = args.get("train", "on") != "off";
    config.congestion_options = args.get("cc-options", "");
    config.first_window_bytes = static_cast<std::size_t>(args.number("first-window-mib", 0) * double(kMiB));
    config.ecn = args.get("ecn", "off") == "on";
    if (args.values.count("listen")) {
        const std::string text = args.get("listen");
        for (std::size_t from = 0; from <= text.size();) {
            const std::size_t comma = std::min(text.find(',', from), text.size());
            if (comma > from) config.listen.push_back(text.substr(from, comma - from));
            from = comma + 1;
        }
    }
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
            for (std::size_t i = 0; i < count; ++i) {
                if (statuses[i].kind == LinkStatusKind::Candidate && link == 0) link = statuses[i].link;
                if (statuses[i].kind == LinkStatusKind::Up) ++ups;
                if (statuses[i].kind == LinkStatusKind::Down) ++downs;
                if (statuses[i].kind == LinkStatusKind::Error) {
                    ++errors;
                    last_error = statuses[i].error;
                    if (error_ns == 0) error_ns = now_ns();
                }
            }
            if (count < statuses.size()) break;
        }
        if (link == 0) return;
        for (int round = 0; round < 8; ++round) {
            const ReceiveResult result = receive_records(stack, link, scratch, reassembler, *this);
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
                } else if (phase == 1) {
                    loaded_us.push_back(delay);
                    loaded_sent_ns.push_back(sent);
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
    std::vector<std::uint32_t> loaded_us;
    std::vector<std::uint32_t> second_us;
    std::uint64_t bulk_bytes_first = 0;
    std::vector<std::uint64_t> loaded_sent_ns;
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

void print_stats(const char* name, const std::optional<QuicLinkStats>& stats) {
    if (!stats) {
        std::printf("\"%s\":{}", name);
        return;
    }
    std::printf("\"%s\":{\"packets_sent\":%llu,\"packets_received\":%llu,\"bytes_sent\":%llu,\"event_units\":%llu,\"data_units\":%llu,\"datagrams_sent\":%llu,"
                "\"connections\":%llu,\"resumes_applied\":%llu,\"resumes_stale\":%llu,\"streams_opened\":%llu,\"cap_bytes\":%llu,\"cap_active\":%llu,"
                "\"bandwidth\":%llu,\"in_flight\":%llu,\"rtt_min_us\":%llu,\"rtt_us\":%llu,\"cwin\":%llu,\"pending_peak\":%llu,\"held_records\":%llu,\"lost\":%llu,\"spurious\":%llu,"
                "\"local_path\":\"%s\",\"peer_path\":\"%s\",\"path_switches\":%llu,\"network_changes\":%llu,\"migrations\":%llu,\"paths_deleted\":%llu,"
                "\"last_failure\":\"%s\",\"last_close\":\"%s\",\"data_ahead_of_event_max\":%llu,\"in_flight_over_cap_peak\":%llu,"
                "\"cap_base_rtt_us\":%llu,\"path_history\":\"%s\"}",
                name, (unsigned long long)stats->packets_sent, (unsigned long long)stats->packets_received, (unsigned long long)stats->bytes_sent,
                (unsigned long long)stats->event_units, (unsigned long long)stats->data_units, (unsigned long long)stats->datagrams_sent,
                (unsigned long long)stats->connections, (unsigned long long)stats->resumes_applied, (unsigned long long)stats->resumes_stale,
                (unsigned long long)stats->streams_opened, (unsigned long long)stats->cap_bytes, (unsigned long long)stats->cap_active,
                (unsigned long long)stats->bandwidth_estimate, (unsigned long long)stats->in_flight_bytes, (unsigned long long)stats->rtt_min_us,
                (unsigned long long)stats->rtt_us, (unsigned long long)stats->cwin_bytes, (unsigned long long)stats->pending_peak_bytes,
                (unsigned long long)stats->held_records, (unsigned long long)stats->lost_packets, (unsigned long long)stats->spurious_losses, stats->local_path.c_str(),
                stats->peer_path.c_str(), (unsigned long long)stats->path_switches, (unsigned long long)stats->network_changes, (unsigned long long)stats->migrations,
                (unsigned long long)stats->paths_deleted, stats->last_failure.c_str(), stats->last_close.c_str(), (unsigned long long)stats->data_ahead_of_event_max_bytes,
                (unsigned long long)stats->in_flight_over_cap_peak_bytes, (unsigned long long)stats->cap_base_rtt_us, stats->path_history.c_str());
}

// Sleeps until any of many stacks has a packet, a wake or a due timer, for a thread that runs all their loops.
class StacksWaiter {
public:
    StacksWaiter() : epoll_fd(::epoll_create1(EPOLL_CLOEXEC)), timer_fd(::timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC)) { add(timer_fd); }
    ~StacksWaiter() {
        ::close(timer_fd);
        ::close(epoll_fd);
    }
    StacksWaiter(const StacksWaiter&) = delete;
    StacksWaiter& operator=(const StacksWaiter&) = delete;

    void add(int fd) {
        epoll_event event{};
        event.events = EPOLLIN;
        event.data.fd = fd;
        ::epoll_ctl(epoll_fd, EPOLL_CTL_ADD, fd, &event);
    }

    void wait(std::int64_t delay_us) {
        itimerspec timer{};
        timer.it_value.tv_sec = delay_us / 1000000;
        timer.it_value.tv_nsec = (delay_us % 1000000) * 1000;
        ::timerfd_settime(timer_fd, 0, &timer, nullptr);
        epoll_event ready[64];
        ::epoll_wait(epoll_fd, ready, 64, -1);
        std::uint64_t expirations = 0;
        const ssize_t ignored = ::read(timer_fd, &expirations, sizeof(expirations));
        (void)ignored;
    }

private:
    int epoll_fd;
    int timer_fd;
};

// Settings audit only: one receiver process with a stack per listening port, each link measured as run_server measures its one.
// A stack holds one link per peer identity, so the hub sender's links to one process need a stack each.
int run_receivers(const Args& args, const QuicConfig& config) {
    std::vector<std::unique_ptr<QuicStack>> stacks;
    std::vector<std::unique_ptr<Endpoint>> endpoints;
    const bool one_thread = args.get("rx-thread", "own") == "one"; // Settings audit only: this thread runs every stack's loop, one thread for all peers as plain picoquic's receiver.
    StacksWaiter waiter;
    for (const std::string& address : config.listen) {
        QuicConfig one = config;
        one.listen = {address};
        one.own_thread = !one_thread;
        stacks.push_back(std::make_unique<QuicStack>(std::move(one)));
        if (!stacks.back()->error().empty()) {
            std::fprintf(stderr, "server cannot start on %s: %s\n", address.c_str(), stacks.back()->error().c_str());
            return 2;
        }
        endpoints.push_back(std::make_unique<Endpoint>(*stacks.back(), false));
    }
    const double cpu_start = cpu_seconds();
    const std::uint64_t wall_start = now_ns();
    const double run_s = args.number("run-s", 600);
    std::fprintf(stderr, "listening on %zu ports\n", stacks.size());
    std::fflush(stderr);
    if (one_thread)
        for (auto& stack : stacks) waiter.add(QuicStackTesting::wait_fd(*stack));
    while (!g_stop.load() && double(now_ns() - wall_start) / 1e9 < run_s) {
        bool progressed = false;
        if (one_thread)
            for (auto& stack : stacks) stack->step(std::chrono::microseconds(0));
        for (auto& endpoint : endpoints) {
            endpoint->progressed = false;
            endpoint->pump();
            progressed = progressed || endpoint->progressed;
        }
        if (progressed) continue;
        if (!one_thread) {
            sleep_us(200);
            continue;
        }
        std::int64_t delay = 100000;
        for (auto& stack : stacks) delay = std::min(delay, QuicStackTesting::next_wait_us(*stack, delay));
        if (delay > 0) waiter.wait(delay);
    }
    if (one_thread)
        for (auto& stack : stacks) stack->step(std::chrono::microseconds(3000)); // publishes the counters the report reads
    const double cpu = cpu_seconds() - cpu_start;
    std::uint64_t rate_bytes_all = 0;
    double cpu_first = 0;
    double cpu_done = 0;
    for (const auto& endpoint : endpoints) {
        const Endpoint& e = *endpoint;
        if (e.bulk_first_ns == 0) continue;
        rate_bytes_all += e.bulk_done_ns ? e.bulk_bytes_first : e.bulk_bytes;
        if (cpu_first == 0 || e.cpu_first < cpu_first) cpu_first = e.cpu_first;
        if (e.bulk_done_ns) cpu_done = std::max(cpu_done, e.cpu_done);
    }
    const double process_bulk_cpu = rate_bytes_all && cpu_done > cpu_first ? (cpu_done - cpu_first) * 1e6 / (double(rate_bytes_all) / 1024.0) : 0.0;
    for (std::size_t k = 0; k < endpoints.size(); ++k) {
        const Endpoint& e = *endpoints[k];
        const QuicTotals totals = stacks[k]->totals();
        const auto link_stats = e.link ? stacks[k]->link_stats(e.link) : std::nullopt;
        const double stack_cpu = e.bulk_bytes ? double(totals.loop_cpu_ns) / 1000.0 / (double(e.bulk_bytes) / 1024.0) : 0.0;
        const std::uint64_t bulk_end_ns = e.bulk_done_ns > e.bulk_first_ns ? e.bulk_done_ns : e.bulk_last_ns;
        const double bulk_s = bulk_end_ns > e.bulk_first_ns ? double(bulk_end_ns - e.bulk_first_ns) / 1e9 : 0;
        const std::uint64_t rate_bytes = e.bulk_done_ns ? e.bulk_bytes_first : e.bulk_bytes;
        const std::uint64_t loaded_until = e.loaded_sent_ns.empty() ? 0 : *std::max_element(e.loaded_sent_ns.begin(), e.loaded_sent_ns.end());
        const std::uint64_t window_end = e.bulk_done_ns > e.bulk_first_ns ? bulk_end_ns : std::min(bulk_end_ns, std::max(loaded_until, e.bulk_first_ns));
        const std::uint64_t steady_from = e.bulk_first_ns + (window_end - e.bulk_first_ns) * 3 / 10;
        const auto probe = e.link ? QuicStackTesting::probe(*stacks[k], e.link) : std::nullopt;
        std::vector<std::uint32_t> steady;
        for (std::size_t i = 0; i < e.loaded_us.size() && window_end > e.bulk_first_ns; ++i)
            if (e.loaded_sent_ns[i] <= window_end && e.loaded_sent_ns[i] >= steady_from) steady.push_back(e.loaded_us[i]);
        std::printf("{\"role\":\"server\",\"link_id\":%llu,\"links_in_process\":%zu,\"bulk_bytes\":%llu,\"bulk_seconds\":%.3f,\"bulk_mbit\":%.1f,\"cpu_seconds\":%.3f,"
                    "\"process_bulk_cpu_us_per_kib\":%.2f,\"stack_cpu_us_per_kib\":%.2f,\"baseline_events\":%zu,\"baseline_p50_us\":%.0f,\"baseline_p99_us\":%.0f,"
                    "\"steady_events\":%zu,\"steady_p50_us\":%.0f,\"steady_p99_us\":%.0f,\"bulk_first_ns\":%llu,\"bulk_done_ns\":%llu,\"bulk_last_ns\":%llu,\"ups\":%d,\"downs\":%d,\"ect_received\":%llu,\"ce_received\":%llu,\"link\":{\"packets_sent\":%llu},"
                    "\"ack_gap\":%llu,\"ack_delay_us\":%llu,\"ack_frequency\":%d,\"control_writes\":%llu}\n",
                    (unsigned long long)e.link, endpoints.size(), (unsigned long long)e.bulk_bytes, bulk_s, bulk_s > 0 ? double(rate_bytes) * 8 / bulk_s / 1e6 : 0.0, cpu,
                    process_bulk_cpu, stack_cpu, e.baseline_us.size(), quantile(e.baseline_us, 0.5), quantile(e.baseline_us, 0.99), steady.size(), quantile(steady, 0.5),
                    quantile(steady, 0.99), (unsigned long long)e.bulk_first_ns, (unsigned long long)e.bulk_done_ns, (unsigned long long)e.bulk_last_ns, e.ups, e.downs, (unsigned long long)totals.ect_received,
                    (unsigned long long)totals.ce_received, (unsigned long long)(link_stats ? link_stats->packets_sent : 0),
                    (unsigned long long)(probe ? probe->ack_gap : 0), (unsigned long long)(probe ? probe->ack_delay_us : 0), probe && probe->ack_frequency ? 1 : 0,
                    (unsigned long long)(probe ? probe->control_writes : 0));
    }
    std::fflush(stdout);
    return 0;
}

int run_server(const Args& args) {
    QuicConfig config = make_config(args);
    if (config.listen.size() > 1) return run_receivers(args, config);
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
        if (broken && first_after_break_ns == 0 && endpoint.bulk_bytes > bytes_at_break + 256 * 1024 && endpoint.ups >= 2) first_after_break_ns = now_ns();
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
    std::vector<std::uint32_t> during;
    std::vector<std::uint32_t> steady;
    std::vector<std::uint32_t> start;
    // A first burst that never finished ends its windows where the client stopped sending its events.
    const std::uint64_t loaded_until = endpoint.loaded_sent_ns.empty() ? 0 : *std::max_element(endpoint.loaded_sent_ns.begin(), endpoint.loaded_sent_ns.end());
    const std::uint64_t window_end = endpoint.bulk_done_ns > endpoint.bulk_first_ns ? bulk_end_ns : std::min(bulk_end_ns, std::max(loaded_until, endpoint.bulk_first_ns));
    const std::uint64_t steady_from = endpoint.bulk_first_ns + (window_end - endpoint.bulk_first_ns) * 3 / 10;
    for (std::size_t i = 0; i < endpoint.loaded_us.size() && window_end > endpoint.bulk_first_ns; ++i) {
        if (endpoint.loaded_sent_ns[i] > window_end) continue;
        during.push_back(endpoint.loaded_us[i]);
        if (endpoint.loaded_sent_ns[i] >= steady_from) steady.push_back(endpoint.loaded_us[i]);
        else start.push_back(endpoint.loaded_us[i]);
    }
    if (bulk_end_ns <= endpoint.bulk_first_ns) during = endpoint.loaded_us;
    std::printf("{\"role\":\"server\",\"bulk_cpu_us_per_kib\":%.2f,\"bulk_bytes\":%llu,\"bulk_seconds\":%.3f,\"bulk_mbit\":%.1f,\"cpu_seconds\":%.3f,\"corrupt\":%llu,\"aborts\":%llu,"
                "\"baseline_events\":%zu,\"baseline_p50_us\":%.0f,\"baseline_p99_us\":%.0f,\"loaded_events\":%zu,\"loaded_p50_us\":%.0f,\"loaded_p99_us\":%.0f,"
                "\"loaded_max_us\":%.0f,\"steady_events\":%zu,\"steady_p50_us\":%.0f,\"steady_p99_us\":%.0f,"
                "\"second_events\":%zu,\"second_p50_us\":%.0f,\"second_p95_us\":%.0f,\"baseline_p95_us\":%.0f,\"second_p99_us\":%.0f,\"second_max_us\":%.0f,\"stack_cpu_us_per_kib\":%.2f,"
                "\"records_done\":%zu,\"records_twice\":%d,\"resume_ms\":%.1f,\"bytes_at_break\":%llu,\"ups\":%d,\"downs\":%d,",
                bulk_cpu_per_kib, (unsigned long long)endpoint.bulk_bytes, bulk_s, bulk_s > 0 ? double(rate_bytes) * 8 / bulk_s / 1e6 : 0.0, cpu,
                (unsigned long long)endpoint.corrupt, (unsigned long long)endpoint.aborts, endpoint.baseline_us.size(), quantile(endpoint.baseline_us, 0.5),
                quantile(endpoint.baseline_us, 0.99), during.size(), quantile(during, 0.5), quantile(during, 0.99), quantile(during, 1.0), steady.size(),
                quantile(steady, 0.5), quantile(steady, 0.99), endpoint.second_us.size(), quantile(endpoint.second_us, 0.5), quantile(endpoint.second_us, 0.95), quantile(endpoint.baseline_us, 0.95), quantile(endpoint.second_us, 0.99),
                quantile(endpoint.second_us, 1.0), stack_cpu_per_kib, endpoint.done.size(), [&] {
                    int twice = 0;
                    for (const auto& entry : endpoint.done) twice += entry.second > 1 ? 1 : 0;
                    return twice;
                }(),
                first_after_break_ns ? double(first_after_break_ns - break_ns) / 1e6 : -1.0, (unsigned long long)bytes_at_break, endpoint.ups, endpoint.downs);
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
    std::printf("\"ect_received\":%llu,\"ce_received\":%llu,", (unsigned long long)server_totals.ect_received, (unsigned long long)server_totals.ce_received);
    const auto probe = endpoint.link ? QuicStackTesting::probe(stack, endpoint.link) : std::nullopt;
    std::printf("\"ack_gap\":%llu,\"ack_delay_us\":%llu,\"ack_frequency\":%d,\"control_writes\":%llu,", (unsigned long long)(probe ? probe->ack_gap : 0),
                (unsigned long long)(probe ? probe->ack_delay_us : 0), probe && probe->ack_frequency ? 1 : 0, (unsigned long long)(probe ? probe->control_writes : 0));
    print_stats("link", stats);
    std::printf("}\n");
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
        const std::string inflight_path = args.get("inflight-series");
        const std::string link_series_path = args.get("link-series");
        const bool sampling = !inflight_path.empty() || !link_series_path.empty();
        std::vector<std::array<std::uint64_t, 4>> inflight; // when, summed bytes in flight, summed windows, links still sending
        std::vector<std::array<std::uint64_t, 7>> link_rows; // when, link, BBR's bandwidth, pacing rate, window, bytes in flight, BBR's state
        while (!done && double(now_ns() - started) / 1e9 < cap_s) {
            events_on_every_link(1);
            if (now_ns() < next_look) continue;
            next_look += kLookEveryNs;
            done = true;
            std::array<std::uint64_t, 4> sample{now_ns(), 0, 0, 0};
            for (int i = 0; i < peers; ++i) {
                const auto link_stats = stack.link_stats(kLink + LinkId(i));
                if (link_stats->held_data_records != 0) {
                    done = false;
                    ++sample[3];
                }
                if (!sampling) {
                    if (!done) break;
                    continue;
                }
                sample[1] += link_stats->in_flight_bytes;
                sample[2] += link_stats->cwin_bytes;
                if (link_series_path.empty()) continue;
                if (const auto probe = QuicStackTesting::probe(stack, kLink + LinkId(i)))
                    link_rows.push_back({sample[0], std::uint64_t(i), probe->cc_bw, probe->pacing_rate, probe->cwin, probe->in_transit, probe->cc_state & 0xff});
            }
            if (!inflight_path.empty()) inflight.push_back(sample);
        }
        const double seconds = double(now_ns() - started) / 1e9;
        const std::uint64_t stack_cpu = stack.totals().loop_cpu_ns - cpu_before;
        if (!inflight_path.empty()) {
            if (std::FILE* file = std::fopen(inflight_path.c_str(), "w")) {
                for (const auto& row : inflight)
                    std::fprintf(file, "%llu,%llu,%llu,%llu\n", (unsigned long long)row[0], (unsigned long long)row[1], (unsigned long long)row[2], (unsigned long long)row[3]);
                std::fclose(file);
            }
        }
        if (!link_series_path.empty()) {
            if (std::FILE* file = std::fopen(link_series_path.c_str(), "w")) {
                for (const auto& row : link_rows) {
                    for (std::size_t k = 0; k < row.size(); ++k) std::fprintf(file, k ? ",%llu" : "%llu", (unsigned long long)row[k]);
                    std::fprintf(file, "\n");
                }
                std::fclose(file);
            }
        }
        const std::uint64_t settle = now_ns();
        while (double(now_ns() - settle) / 1e9 < 1.0) events_on_every_link(2);
        std::uint64_t most_ahead = 0;
        std::uint64_t links_packets = 0, links_bytes = 0, links_lost = 0, links_spurious = 0;
        for (int i = 0; i < peers; ++i) {
            const auto link_stats = stack.link_stats(kLink + LinkId(i));
            most_ahead = std::max(most_ahead, link_stats->data_ahead_of_event_max_bytes);
            links_packets += link_stats->packets_sent;
            links_bytes += link_stats->bytes_sent;
            links_lost += link_stats->lost_packets;
            links_spurious += link_stats->spurious_losses;
            if (link_series_path.empty()) continue;
            if (const auto probe = QuicStackTesting::probe(stack, kLink + LinkId(i)))
                std::printf("LINKPROBE {\"link\":%d,\"trains\":%llu,\"trains_short\":%llu,\"trains_cwin\":%llu,\"trains_pacing\":%llu,\"trains_other\":%llu,"
                            "\"packets_sent\":%llu,\"acks\":%llu,\"acks_app_limited\":%llu,\"acked_bytes\":%llu,\"cwin_us\":%llu,\"open_us\":%llu,\"credit_us\":%llu,"
                            "\"connection_credit_us\":%llu,\"idle_us\":%llu,\"ack_gap\":%llu,\"ack_delay_us\":%llu}\n",
                            i, (unsigned long long)probe->trains, (unsigned long long)probe->trains_short, (unsigned long long)probe->trains_cwin,
                            (unsigned long long)probe->trains_pacing, (unsigned long long)probe->trains_other, (unsigned long long)probe->packets_sent,
                            (unsigned long long)probe->acks, (unsigned long long)probe->acks_app_limited, (unsigned long long)probe->acked_bytes,
                            (unsigned long long)probe->cwin_us, (unsigned long long)probe->open_us, (unsigned long long)probe->credit_us,
                            (unsigned long long)probe->connection_credit_us, (unsigned long long)probe->idle_us, (unsigned long long)probe->ack_gap,
                            (unsigned long long)probe->ack_delay_us);
        }
        const auto totals = stack.totals();
        std::printf("{\"role\":\"client\",\"scenario\":\"hub\",\"links\":%d,\"bulk_done\":%d,\"bulk_mib\":%llu,\"seconds\":%.3f,\"stack_cpu_us_per_kib\":%.2f,\"data_ahead_of_event_max\":%llu,"
                    "\"loop_iterations\":%llu,\"send_calls\":%llu,\"segments_sent\":%llu,\"receive_calls\":%llu,\"links_packets_sent\":%llu,\"links_bytes_sent\":%llu,"
                    "\"links_lost\":%llu,\"links_spurious\":%llu,\"send_would_block\":%llu,\"gso_calls\":%llu,\"datagrams_received\":%llu,\"wakeups\":%llu}\n",
                    peers, int(done), (unsigned long long)(bulk_bytes / kMiB), seconds, double(stack_cpu) / 1000.0 / (double(each * static_cast<std::uint64_t>(peers)) / 1024.0),
                    (unsigned long long)most_ahead, (unsigned long long)totals.loop_iterations, (unsigned long long)totals.send_calls, (unsigned long long)totals.segments_sent,
                    (unsigned long long)totals.receive_calls, (unsigned long long)links_packets, (unsigned long long)links_bytes, (unsigned long long)links_lost,
                    (unsigned long long)links_spurious, (unsigned long long)totals.send_would_block, (unsigned long long)totals.gso_calls,
                    (unsigned long long)totals.datagrams_received, (unsigned long long)totals.wakeups);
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
    std::vector<Record> bulk{bulk_record(1, bulk_bytes, pattern)};
    send_records(stack, bulk, endpoint);
    double worst_in_flight_ratio = 0;
    bool first_done = false;
    std::uint64_t next_trace = now_ns();
    std::uint64_t next_look = now_ns();
    while (double(now_ns() - bulk_start) / 1e9 < cap_s) {
        tick(1);
        if (now_ns() < next_look) continue;
        next_look += kLookEveryNs;
        const auto stats = stack.link_stats(kLink);
        if (stats && now_ns() >= next_trace) {
            next_trace += 250000000ull;
            std::fprintf(stderr, "TRACE t=%.2f cap=%llu active=%llu bandwidth=%llu in_flight=%llu cwin=%llu rtt_us=%llu rtt_min_us=%llu pending=%llu held=%llu\n",
                         double(now_ns() - bulk_start) / 1e9, (unsigned long long)stats->cap_bytes, (unsigned long long)stats->cap_active,
                         (unsigned long long)stats->bandwidth_estimate, (unsigned long long)stats->in_flight_bytes, (unsigned long long)stats->cwin_bytes,
                         (unsigned long long)stats->rtt_us, (unsigned long long)stats->rtt_min_us, (unsigned long long)stats->pending_peak_bytes,
                         (unsigned long long)stats->held_records);
        }
        if (stats) {
            if (stats->cap_active && stats->cap_bytes) worst_in_flight_ratio = std::max(worst_in_flight_ratio, double(stats->in_flight_bytes) / double(stats->cap_bytes));
            if (stats->held_data_records == 0) {
                first_done = true;
                break;
            }
        }
    }
    const double cpu_used = cpu_seconds() - cpu_before;
    const double system_used = system_seconds() - system_before;
    const std::uint64_t bulk_end = now_ns();
    const double seconds = double(bulk_end - bulk_start) / 1e9;
    const std::uint64_t settle = now_ns();
    while (double(now_ns() - settle) / 1e9 < 1.0) tick(2);
    const std::uint64_t stack_cpu = stack.totals().loop_cpu_ns - stack_cpu_before;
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
                "\"worst_in_flight_over_cap\":%.2f,\"gso\":%d,\"gro\":%d,\"send_calls\":%llu,\"segments_sent\":%llu,\"gso_calls\":%llu,"
                "\"send_would_block\":%llu,\"loop_iterations\":%llu,\"wakeups\":%llu,\"receive_calls\":%llu,\"datagrams_received\":%llu,",
                scenario.c_str(), connect_errors, (unsigned long long)(bulk_bytes / kMiB), seconds, cpu_used, cpu_used * 1e6 / (double(bulk_bytes) / 1024.0),
                system_used * 1e6 / (double(bulk_bytes) / 1024.0), double(stack_cpu) / 1000.0 / (double(bulk_bytes) / 1024.0), worst_in_flight_ratio,
                int(totals.gso), int(totals.gro), (unsigned long long)totals.send_calls, (unsigned long long)totals.segments_sent, (unsigned long long)totals.gso_calls,
                (unsigned long long)totals.send_would_block, (unsigned long long)totals.loop_iterations, (unsigned long long)totals.wakeups,
                (unsigned long long)totals.receive_calls, (unsigned long long)totals.datagrams_received);
    std::printf("\"cc\":\"%s\",\"bypass\":%d,\"first_done\":%d,\"stack_cpu_ns\":%llu,\"downs\":%d,\"errors\":%d,", args.get("cc", "bbr").c_str(),
                int(args.number("bypass", 0)), int(first_done), (unsigned long long)stack_cpu, endpoint.downs, endpoint.errors);
    std::printf("\"bulk_start_ns\":%llu,\"bulk_end_ns\":%llu,", (unsigned long long)bulk_start, (unsigned long long)bulk_end);
    series.print_last();
    series.write();
    print_stats("link", stack.link_stats(kLink));
    std::printf("}\n");
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    const Args args = parse(argc, argv);
    // Set before the stack's thread starts, which inherits it.
    if (args.values.count("timer-slack-ns")) ::prctl(PR_SET_TIMERSLACK, static_cast<unsigned long>(args.number("timer-slack-ns", 50000)), 0, 0, 0);
    std::signal(SIGTERM, [](int) { g_stop = true; });
    std::signal(SIGINT, [](int) { g_stop = true; });
    const std::string role = args.get("role");
    if (role == "server") return run_server(args);
    if (role == "client") return run_client(args);
    std::fprintf(stderr, "usage: quic_bench --role server|client --cert file --key file ...\n");
    return 2;
}
