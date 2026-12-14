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
#include "davinci/net/reassembly.hpp"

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
constexpr std::array<std::byte, 1> kEndpoint{std::byte{1}};
constexpr std::array<std::byte, 4> kPeerKey{std::byte{1}, std::byte{2}, std::byte{3}, std::byte{4}};

void gate(bool holds, const char* what) {
    if (holds) return;
    std::fprintf(stderr, "network benchmark gate failed: %s\n", what);
    std::abort();
}

QueueLimits bench_limits(std::size_t unit, std::size_t data_records, std::size_t data_chunks, std::size_t event_records) {
    constexpr std::size_t kUnlimited = std::numeric_limits<std::size_t>::max() / 4;
    QueueLimits q;
    q.max_links = 1;
    q.max_send_unit_bytes = unit;
    q.min_unit_cost = std::min<std::size_t>(64, unit);
    q.max_events_per_round = 4;
    q.max_status_events = 8;
    q.data.records_per_link = data_records;
    q.data.records_total = 2 * data_records;
    q.data.records_per_channel = data_records;
    q.data.channels_per_kind = 16;
    q.data.bytes_per_channel = kUnlimited;
    q.data.bytes_per_link = kUnlimited;
    q.data.bytes_total = kUnlimited;
    q.data.chunks_per_link = data_chunks;
    q.data.chunk_bytes_per_link = data_chunks * unit;
    q.data.chunk_bytes_total = 2 * data_chunks * unit;
    q.events.records_per_link = event_records;
    q.events.records_total = 2 * event_records;
    q.events.bytes_per_link = kUnlimited;
    q.events.bytes_total = kUnlimited;
    q.events.chunks_per_link = 4;
    q.events.chunk_bytes_per_link = 4 * unit;
    q.events.chunk_bytes_total = 8 * unit;
    return q;
}

// Streams a constant-valued record, each read returning a fresh, independently owned chunk.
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

// Counts the bytes the reassembler hands over and refuses any abort.
class CountingSink final : public ReassemblySink {
public:
    void chunk(const RecordFragment& fragment) override { bytes += fragment.payload ? fragment.payload->size() : 0; }
    void completed(const RecordFragment&, std::span<const BufferHandle>, bool) override { ++records; }
    void aborted(TrafficKind, ChannelId, RecordId, AbortReason) override { gate(false, "the reassembler aborted a record"); }

    std::uint64_t bytes = 0;
    std::uint64_t records = 0;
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
    std::printf("RESULT big_record bytes=%llu units=%zu unit_bytes=%zu mib_per_second=%.2f peak_chunk_bytes=%llu peak_record_bytes=%llu\n",
                static_cast<unsigned long long>(bytes), fragments, unit, mib_per_second,
                static_cast<unsigned long long>(stack.stats(kLink).peak_chunk_bytes),
                static_cast<unsigned long long>(stack.stats(kLink).peak_record_bytes));
    gate(stack.stats(kLink).peak_chunk_bytes <= 4 * unit, "the chunk ring exceeded its byte limit");
    gate(stack.stats(kLink).peak_record_bytes <= unit, "a streaming record was charged more than its window");
}

void reassembly_bench() {
    constexpr std::size_t unit = 64 * kKiB;
    Loopback stack(bench_limits(unit, 1, 4, 1), kPeerKey);
    open_link(stack);
    ReassemblyLimits limits;
    limits.channels = 8;
    limits.bytes_per_channel = 0;
    limits.bytes_total = 0;
    Reassembler reassembler(limits);
    CountingSink sink;
    const Record record = make_record(TrafficKind::Stream, DeliveryRule::Ordered, 2, 0, std::make_shared<ChunkSource>(kBigBytes, std::byte{0x53}));
    if (!send_one(stack, record)) std::abort();
    std::array<RecordFragment, 1> scratch;
    const auto start = Clock::now();
    while (sink.records == 0) {
        if (stack.pump(kLink).fragments != 1) std::abort();
        receive_records(stack, kLink, scratch, reassembler, sink);
    }
    const double elapsed = ns(start, Clock::now());
    gate(sink.bytes == kBigBytes, "the reassembler lost bytes");
    std::printf("RESULT reassembled_record bytes=%llu unit_bytes=%zu mib_per_second=%.2f held_bytes=%llu\n",
                static_cast<unsigned long long>(sink.bytes), unit, double(sink.bytes) * 1e9 / elapsed / (1024.0 * 1024.0),
                static_cast<unsigned long long>(reassembler.held_bytes()));
}

// Times Reassembler::accept alone over fragments built beforehand as views of one buffer, so no source allocates inside the timing.
void reassembler_accept_bench() {
    ReassemblyLimits limits;
    limits.channels = 8;
    limits.bytes_per_channel = 0;
    limits.bytes_total = 0;
    auto storage = std::make_shared<std::vector<std::byte>>(kPacketBytes, std::byte{0x5a});
    const std::shared_ptr<const void> owner = storage;
    auto view = [&](std::size_t amount) { return std::make_shared<const Buffer>(owner, std::span<const std::byte>(storage->data(), amount)); };

    const std::size_t pieces = static_cast<std::size_t>((kBigBytes + kPacketBytes - 1) / kPacketBytes);
    std::vector<RecordFragment> stream(pieces);
    for (std::size_t i = 0; i < pieces; ++i) {
        RecordFragment& fragment = stream[i];
        fragment.id = 1;
        fragment.traffic = TrafficKind::Stream;
        fragment.channel = 2;
        fragment.record_offset = std::uint64_t(i) * kPacketBytes;
        fragment.record_size = kBigBytes;
        fragment.payload = view(static_cast<std::size_t>(std::min<std::uint64_t>(kPacketBytes, kBigBytes - fragment.record_offset)));
        fragment.first = i == 0;
        fragment.last = i + 1 == pieces;
    }
    std::vector<RecordFragment> events(kSmallEvents);
    for (std::size_t i = 0; i < kSmallEvents; ++i) {
        RecordFragment& fragment = events[i];
        fragment.id = i + 1;
        fragment.traffic = TrafficKind::Event;
        fragment.record_size = kEventBytes;
        fragment.payload = view(kEventBytes);
        fragment.first = true;
        fragment.last = true;
    }

    Reassembler streamed(limits);
    CountingSink big_sink;
    auto start = Clock::now();
    for (const RecordFragment& fragment : stream) streamed.accept(fragment, big_sink);
    const double big_ns = ns(start, Clock::now());
    gate(big_sink.bytes == kBigBytes && big_sink.records == 1, "the reassembler lost bytes of a record built from small fragments");

    Reassembler whole(limits);
    CountingSink small_sink;
    start = Clock::now();
    for (const RecordFragment& fragment : events) whole.accept(fragment, small_sink);
    const double small_ns = ns(start, Clock::now());
    gate(small_sink.records == kSmallEvents, "the reassembler lost a whole small record");
    std::printf("RESULT reassembler_accept stream_fragments=%zu ns_per_fragment=%.1f small_records=%zu ns_per_record=%.1f\n", pieces, big_ns / double(pieces), kSmallEvents,
                small_ns / double(kSmallEvents));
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

void event_cost_bench() {
    const Record event = make_record(TrafficKind::Event, DeliveryRule::Ordered, 3, 0, std::make_shared<ChunkSource>(kEventBytes, std::byte{0x45}));
    const std::vector<double> idle = idle_event_latencies(kEventSamples, event);
    const std::vector<double> busy = busy_event_latencies(kEventSamples, event);
    const double idle_p50 = percentile(idle, 0.50);
    const double busy_p50 = percentile(busy, 0.50);
    const double busy_p99 = percentile(busy, 0.99);
    std::printf("RESULT event_cost_behind_big_record samples=%zu idle_p50_ns=%.1f busy_p50_ns=%.1f busy_p99_ns=%.1f extra_p50_ns=%.1f send_unit_bytes=%zu\n",
                kEventSamples, idle_p50, busy_p50, busy_p99, busy_p50 - idle_p50, kPacketBytes);
}

void drain_all(Loopback& stack) {
    std::array<RecordFragment, 4> received;
    while (true) {
        const std::size_t count = stack.receive(kLink, received).fragments;
        for (std::size_t i = 0; i < count; ++i) received[i] = {};
        if (!count) return;
    }
}

// Pumps until one more event unit has been sent and returns how many data units went first.
std::uint64_t data_units_before_next_event(Loopback& stack) {
    const std::uint64_t events = stack.stats(kLink).event_units;
    const std::uint64_t data = stack.stats(kLink).data_units;
    for (std::size_t i = 0; i < 16 && stack.stats(kLink).event_units == events; ++i) stack.pump(kLink);
    gate(stack.stats(kLink).event_units == events + 1, "an event was not sent within 16 pumps");
    return stack.stats(kLink).data_units - data;
}

void event_wait_bench() {
    const Record event = make_record(TrafficKind::Event, DeliveryRule::Ordered, 3, 0, std::make_shared<ChunkSource>(kEventBytes, std::byte{0x45}));
    const std::size_t samples = 10000;

    Loopback drained(bench_limits(kPacketBytes, 1, 8, 8), kPeerKey);
    open_link(drained);
    if (!send_one(drained, make_record(TrafficKind::Stream, DeliveryRule::Ordered, 4, 0,
                                       std::make_shared<ChunkSource>((samples + 2) * std::uint64_t(kPacketBytes), std::byte{0x63}))))
        std::abort();
    std::array<RecordFragment, 2> received;
    std::uint64_t drained_max = 0;
    for (std::size_t i = 0; i < samples; ++i) {
        if (drained.pump(kLink).fragments != 1 || drained.receive(kLink, received).fragments != 1) std::abort();
        received[0] = {};
        if (!send_one(drained, event)) std::abort();
        drained_max = std::max(drained_max, data_units_before_next_event(drained));
        if (drained.receive(kLink, received).fragments != 1) std::abort();
        received[0] = {};
    }

    Loopback saturated(bench_limits(kPacketBytes, 1, 8, 8), kPeerKey);
    open_link(saturated);
    if (!send_one(saturated, make_record(TrafficKind::Stream, DeliveryRule::Ordered, 4, 0,
                                         std::make_shared<ChunkSource>(kBigBytes, std::byte{0x63}))))
        std::abort();
    while (!saturated.pump(kLink).blocked) {
    }
    std::uint64_t saturated_max = 0;
    for (std::size_t i = 0; i < 4; ++i) {
        if (!send_one(saturated, event)) std::abort();
        saturated_max = std::max(saturated_max, data_units_before_next_event(saturated));
    }

    Loopback bounded(bench_limits(kPacketBytes, 1, 8, 8), kPeerKey);
    open_link(bounded);
    if (!send_one(bounded, make_record(TrafficKind::Stream, DeliveryRule::Ordered, 4, 0,
                                       std::make_shared<ChunkSource>(kBigBytes, std::byte{0x63}))))
        std::abort();
    for (std::size_t i = 0; i < 5; ++i)
        if (!send_one(bounded, event)) std::abort();
    std::uint64_t bounded_max = 0;
    for (std::size_t i = 0; i < 5; ++i) {
        bounded_max = std::max(bounded_max, data_units_before_next_event(bounded));
        drain_all(bounded);
    }
    std::printf("RESULT event_wait_in_units send_unit_bytes=%zu drained_max_data_units_before_event=%llu saturated_max=%llu run_of_five_max=%llu\n",
                kPacketBytes, static_cast<unsigned long long>(drained_max), static_cast<unsigned long long>(saturated_max),
                static_cast<unsigned long long>(bounded_max));
    gate(drained_max == 0, "an event waited behind a data unit with room on both rings");
    gate(saturated_max == 0, "an event waited behind a blocked data lane");
    gate(bounded_max <= 1, "an event waited behind more than one data unit within its budget round");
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

// Keys that are multiples of 2^20 against the seeded index, with inserts counted and only the mean gated.
void latest_structured_keys_bench() {
    constexpr std::size_t kKeys = 1024;
    Loopback stack(bench_limits(256, kKeys, 1, 1), kPeerKey);
    open_link(stack);
    const RecordSourceHandle payload = std::make_shared<ChunkSource>(8, std::byte{0x7a});
    std::vector<RecordKey> keys;
    for (std::size_t i = 0; i < kKeys; ++i) keys.push_back(RecordKey(i + 1) << 20);
    for (RecordKey key : keys)
        if (!send_one(stack, make_record(TrafficKind::Stream, DeliveryRule::LatestOnly, 7, key, payload))) std::abort();
    std::vector<double> times;
    std::vector<double> probes;
    times.reserve(kReplacementIterations);
    probes.reserve(kReplacementIterations);
    for (std::size_t i = 0; i < kReplacementIterations; ++i) {
        const Record update = make_record(TrafficKind::Stream, DeliveryRule::LatestOnly, 7, keys[i % kKeys], payload);
        const std::uint64_t before = stack.stats(kLink).latest_index_probes;
        const auto start = Clock::now();
        if (!send_one(stack, update)) std::abort();
        times.push_back(ns(start, Clock::now()));
        probes.push_back(double(stack.stats(kLink).latest_index_probes - before));
    }
    const double elapsed = std::accumulate(times.begin(), times.end(), 0.0);
    const double mean_probes = std::accumulate(probes.begin(), probes.end(), 0.0) / double(probes.size());
    std::printf("RESULT latest_structured_keys keys=%zu iterations=%zu ns_per_record=%.1f p99_ns=%.1f mean_probes=%.2f p99_probes=%.0f max_probes=%.0f\n",
                kKeys, kReplacementIterations, elapsed / double(kReplacementIterations), percentile(times, 0.99), mean_probes,
                percentile(probes, 0.99), percentile(probes, 1.0));
    gate(mean_probes < 8.0, "structured keys cost more than a few probes per record");
}

} // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    std::puts("Network loopback benchmarks: in-memory scheduler only; not QUIC or wire throughput.");
    small_event_bench();
    big_record_bench();
    reassembly_bench();
    reassembler_accept_bench();
    event_cost_bench();
    event_wait_bench();
    latest_replacement_bench();
    latest_structured_keys_bench();
    return 0;
}
