#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <memory>
#include <numeric>
#include <span>
#include <utility>
#include <vector>

#include "davinci/net/loopback.hpp"

namespace {

using Clock = std::chrono::steady_clock;
using namespace dv::net;

constexpr LinkId kLink = 1;
constexpr std::size_t kKiB = 1024;
constexpr std::size_t kMiB = 1024 * kKiB;
constexpr std::size_t kPacketBytes = 1200;
constexpr std::size_t kEventBytes = 16;
constexpr std::uint64_t kBigBytes = 256 * std::uint64_t(kMiB);
constexpr std::size_t kSmallEvents = 200000;
constexpr std::size_t kEventSamples = 1000;
constexpr std::size_t kReplacementIterations = 50000;
constexpr std::size_t kChainLimit = 8;
constexpr std::array<std::byte, 1> kEndpoint{std::byte{1}};
constexpr std::array<std::byte, 4> kPeerKey{std::byte{1}, std::byte{2}, std::byte{3}, std::byte{4}};

QueueLimits bench_limits(std::size_t unit, std::size_t data_records, std::size_t data_chunks, std::size_t event_records) {
    constexpr std::size_t kUnlimited = std::numeric_limits<std::size_t>::max() / 4;
    QueueLimits q;
    q.max_links = 1;
    q.max_send_unit_bytes = unit;
    q.max_events_per_round = 4;
    q.max_status_events = 8;
    q.data.max_records_per_link = data_records;
    q.data.max_channels_per_link = 16;
    q.data.max_record_bytes_per_channel = kUnlimited;
    q.data.max_record_bytes_per_link = kUnlimited;
    q.data.max_record_bytes_total = kUnlimited;
    q.data.max_chunks_per_link = data_chunks;
    q.data.max_chunk_bytes_per_link = data_chunks * unit;
    q.data.max_chunk_bytes_total = data_chunks * unit;
    q.events.max_records_per_link = event_records;
    q.events.max_record_bytes_per_link = kUnlimited;
    q.events.max_record_bytes_total = kUnlimited;
    q.events.max_chunks_per_link = 4;
    q.events.max_chunk_bytes_per_link = 4 * unit;
    q.events.max_chunk_bytes_total = 4 * unit;
    return q;
}

// Streams a constant-valued record; every read returns a fresh, independently owned chunk.
class ChunkSource final : public RecordSource {
public:
    ChunkSource(std::uint64_t size, std::byte value) : size_(size), value_(value) {}

    std::uint64_t size() const noexcept override { return size_; }

    BufferHandle read_chunk(std::uint64_t offset, std::size_t max_bytes) const override {
        if (offset >= size_ || !max_bytes) return {};
        const std::size_t amount = static_cast<std::size_t>(std::min<std::uint64_t>(size_ - offset, max_bytes));
        auto storage = std::make_shared<std::vector<std::byte>>(amount, value_);
        std::shared_ptr<const void> owner = storage;
        return std::make_shared<const Buffer>(std::move(owner), std::span<const std::byte>(storage->data(), storage->size()));
    }

private:
    std::uint64_t size_;
    std::byte value_;
};

Record make_record(TrafficKind traffic, DeliveryRule delivery, ChannelId channel, RecordKey key, RecordSourceHandle source) {
    Record record;
    record.traffic = traffic;
    record.delivery = delivery;
    record.channel = channel;
    record.key = key;
    record.source = std::move(source);
    return record;
}

void open_link(Loopback& stack) {
    if (stack.apply({LinkIntentKind::Open, kLink, kEndpoint}) != IntentResult::Accepted) std::abort();
    std::array<LinkStatus, 2> statuses;
    if (stack.poll_status(statuses) != statuses.size()) std::abort();
}

bool send_one(Loopback& stack, const Record& record) {
    return stack.send(kLink, std::span<const Record>(&record, 1)).code == SendCode::Accepted;
}

double ns(Clock::time_point start, Clock::time_point end) {
    return std::chrono::duration<double, std::nano>(end - start).count();
}

double percentile(std::vector<double> values, double p) {
    std::sort(values.begin(), values.end());
    return values[std::min(values.size() - 1, static_cast<std::size_t>(p * double(values.size() - 1)))];
}

void small_event_bench() {
    Loopback stack(bench_limits(256, 1, 1, 1), kPeerKey);
    open_link(stack);
    const Record event = make_record(TrafficKind::Event, DeliveryRule::Ordered, 1, 0, std::make_shared<ChunkSource>(kEventBytes, std::byte{0x41}));
    std::array<RecordFragment, 1> received;
    const auto start = Clock::now();
    for (std::size_t i = 0; i < kSmallEvents; ++i) {
        if (!send_one(stack, event) || stack.pump(kLink).fragments != 1 || stack.receive(kLink, received).fragments != 1) std::abort();
        received[0] = {};
    }
    const double elapsed = ns(start, Clock::now());
    std::printf("RESULT small_events count=%zu records_per_second=%.0f ns_per_record=%.1f\n", kSmallEvents,
                double(kSmallEvents) * 1e9 / elapsed, elapsed / double(kSmallEvents));
}

void big_record_bench() {
    constexpr std::size_t unit = 64 * kKiB;
    Loopback stack(bench_limits(unit, 1, 4, 1), kPeerKey);
    open_link(stack);
    const Record record = make_record(TrafficKind::Stream, DeliveryRule::Ordered, 2, 0, std::make_shared<ChunkSource>(kBigBytes, std::byte{0x52}));
    if (!send_one(stack, record)) std::abort();
    std::array<RecordFragment, 1> received;
    std::uint64_t bytes = 0;
    std::size_t fragments = 0;
    const auto start = Clock::now();
    while (bytes < kBigBytes) {
        if (stack.pump(kLink).fragments != 1 || stack.receive(kLink, received).fragments != 1) std::abort();
        if (received[0].record_offset != bytes) std::abort();
        bytes += received[0].payload->size();
        ++fragments;
        received[0] = {};
    }
    const double elapsed = ns(start, Clock::now());
    const double mib_per_second = double(bytes) * 1e9 / elapsed / (1024.0 * 1024.0);
    std::printf("RESULT big_record bytes=%llu units=%zu unit_bytes=%zu mib_per_second=%.2f\n", static_cast<unsigned long long>(bytes),
                fragments, unit, mib_per_second);
}

std::vector<double> idle_event_latencies(std::size_t samples, const Record& event) {
    Loopback stack(bench_limits(kPacketBytes, 1, 1, 1), kPeerKey);
    open_link(stack);
    std::vector<double> times;
    times.reserve(samples);
    std::array<RecordFragment, 1> received;
    for (std::size_t i = 0; i < samples; ++i) {
        const auto start = Clock::now();
        if (!send_one(stack, event) || stack.pump(kLink).fragments != 1 || stack.receive(kLink, received).fragments != 1) std::abort();
        times.push_back(ns(start, Clock::now()));
        received[0] = {};
    }
    return times;
}

std::vector<double> busy_event_latencies(std::size_t samples, const Record& event) {
    Loopback stack(bench_limits(kPacketBytes, 1, 1, 1), kPeerKey);
    open_link(stack);
    const Record big = make_record(TrafficKind::Stream, DeliveryRule::Ordered, 4, 0,
                                   std::make_shared<ChunkSource>((samples + 1) * std::uint64_t(kPacketBytes), std::byte{0x63}));
    if (!send_one(stack, big)) std::abort();
    std::vector<double> times;
    times.reserve(samples);
    std::array<RecordFragment, 1> received;
    for (std::size_t i = 0; i < samples; ++i) {
        if (stack.pump(kLink).fragments != 1 || stack.receive(kLink, received).fragments != 1) std::abort();
        received[0] = {};
        const auto start = Clock::now();
        if (!send_one(stack, event) || stack.pump(kLink).fragments != 1 || stack.receive(kLink, received).fragments != 1) std::abort();
        times.push_back(ns(start, Clock::now()));
        if (received[0].traffic != TrafficKind::Event) std::abort();
        received[0] = {};
    }
    return times;
}

void event_latency_bench() {
    const Record event = make_record(TrafficKind::Event, DeliveryRule::Ordered, 3, 0, std::make_shared<ChunkSource>(kEventBytes, std::byte{0x45}));
    const std::vector<double> idle = idle_event_latencies(kEventSamples, event);
    const std::vector<double> busy = busy_event_latencies(kEventSamples, event);
    const double idle_p50 = percentile(idle, 0.50);
    const double busy_p50 = percentile(busy, 0.50);
    const double busy_p99 = percentile(busy, 0.99);
    std::printf("RESULT event_behind_big_record samples=%zu idle_p50_ns=%.1f busy_p50_ns=%.1f busy_p99_ns=%.1f extra_p50_ns=%.1f send_unit_bytes=%zu\n",
                kEventSamples, idle_p50, busy_p50, busy_p99, busy_p50 - idle_p50, kPacketBytes);
}

void latest_replacement_bench() {
    for (std::size_t depth : {std::size_t(1), std::size_t(1024), std::size_t(8192)}) {
        Loopback stack(bench_limits(256, depth + 1, 1, 1), kPeerKey);
        open_link(stack);
        const RecordSourceHandle payload = std::make_shared<ChunkSource>(8, std::byte{0x71});
        for (std::size_t i = 0; i < depth; ++i)
            if (!send_one(stack, make_record(TrafficKind::Stream, DeliveryRule::LatestOnly, 9, i + 1, payload))) std::abort();
        const Record update = make_record(TrafficKind::Stream, DeliveryRule::LatestOnly, 9, depth ? depth / 2 + 1 : 1, payload);
        const auto start = Clock::now();
        for (std::size_t i = 0; i < kReplacementIterations; ++i)
            if (!send_one(stack, update)) std::abort();
        const double elapsed = ns(start, Clock::now());
        std::printf("RESULT latest_replace queue_depth=%zu iterations=%zu ns_per_record=%.1f replacements=%llu\n", depth,
                    kReplacementIterations, elapsed / double(kReplacementIterations),
                    static_cast<unsigned long long>(stack.stats(kLink).latest_replacements));
    }
}

// Same hash as Loopback, so these keys share one latest-only bucket.
std::size_t collision_hash(TrafficKind traffic, ChannelId channel, RecordKey key) {
    std::uint64_t value = key ^ (channel + 0x9E3779B97F4A7C15ull + (key << 6) + (key >> 2));
    value ^= std::uint64_t(traffic) * 0xD6E8FEB86659FD93ull;
    value ^= value >> 30;
    value *= 0xBF58476D1CE4E5B9ull;
    value ^= value >> 27;
    value *= 0x94D049BB133111EBull;
    value ^= value >> 31;
    return static_cast<std::size_t>(value);
}

std::vector<RecordKey> colliding_keys(std::size_t count, std::size_t buckets) {
    const std::size_t target = collision_hash(TrafficKind::Stream, 7, 1) % buckets;
    std::vector<RecordKey> keys;
    for (RecordKey key = 1; keys.size() < count && key < 10000000; ++key)
        if (collision_hash(TrafficKind::Stream, 7, key) % buckets == target) keys.push_back(key);
    if (keys.size() != count) std::abort();
    return keys;
}

void latest_collision_bench() {
    constexpr std::size_t data_records = 16;
    const std::vector<RecordKey> keys = colliding_keys(kChainLimit, 2 * data_records + 1);
    Loopback stack(bench_limits(256, data_records, 1, 1), kPeerKey);
    open_link(stack);
    const RecordSourceHandle payload = std::make_shared<ChunkSource>(8, std::byte{0x7a});
    for (RecordKey key : keys)
        if (!send_one(stack, make_record(TrafficKind::Stream, DeliveryRule::LatestOnly, 7, key, payload))) std::abort();
    std::vector<double> times;
    times.reserve(kReplacementIterations);
    for (std::size_t i = 0; i < kReplacementIterations; ++i) {
        const Record update = make_record(TrafficKind::Stream, DeliveryRule::LatestOnly, 7, keys[i % kChainLimit], payload);
        const auto start = Clock::now();
        if (!send_one(stack, update)) std::abort();
        times.push_back(ns(start, Clock::now()));
    }
    const double elapsed = std::accumulate(times.begin(), times.end(), 0.0);
    std::printf("RESULT latest_collision chain=%zu iterations=%zu ns_per_record=%.1f p99_ns=%.1f probes_per_record=%.1f\n", kChainLimit,
                kReplacementIterations, elapsed / double(kReplacementIterations), percentile(times, 0.99),
                double(stack.stats(kLink).latest_index_probes) / double(kReplacementIterations));
}

} // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    std::puts("Network loopback benchmarks: in-memory scheduler only; not QUIC or wire throughput.");
    small_event_bench();
    big_record_bench();
    event_latency_bench();
    latest_replacement_bench();
    latest_collision_bench();
    return 0;
}
