#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <memory>
#include <span>
#include <utility>
#include <vector>

#include "davinci/net/loopback.hpp"

namespace {

using Clock = std::chrono::steady_clock;
using namespace dv::net;

constexpr LinkId kLink = 1;
constexpr std::size_t kFragmentBytes = 64 * 1024;
constexpr std::size_t kEventBytes = 16;
constexpr std::size_t kBigBytes = 256 * 1024 * 1024;
constexpr std::size_t kEventSamples = 1000;
constexpr std::size_t kReplacementIterations = 50000;
constexpr std::array<std::byte, 1> kEndpoint{std::byte{1}};
constexpr std::array<std::byte, 4> kPeerKey{std::byte{1}, std::byte{2}, std::byte{3}, std::byte{4}};

BufferHandle filled_buffer(std::size_t size, std::byte value, std::shared_ptr<BufferCopyCounter> copies = {}) {
    auto storage = std::make_shared<std::vector<std::byte>>(size, value);
    std::shared_ptr<const void> owner = storage;
    return std::make_shared<const Buffer>(std::move(owner), std::span<const std::byte>(storage->data(), storage->size()), std::move(copies));
}

BufferSlice full(BufferHandle buffer) {
    const std::size_t size = buffer ? buffer->size() : 0;
    return {std::move(buffer), 0, size};
}

void open_link(Loopback& stack, LinkId link = kLink) {
    if (stack.apply({LinkIntentKind::Open, link, kEndpoint}) != IntentResult::Accepted) std::abort();
    std::array<LinkStatus, 2> statuses;
    if (stack.poll_status(statuses) != statuses.size()) std::abort();
}

double ns(Clock::time_point start, Clock::time_point end) {
    return std::chrono::duration<double, std::nano>(end - start).count();
}

double percentile(std::vector<double> values, double p) {
    std::sort(values.begin(), values.end());
    return values[std::min(values.size() - 1, static_cast<std::size_t>(p * double(values.size() - 1)))];
}

bool send_one(Loopback& stack, const Record& record) {
    return stack.send(kLink, std::span<const Record>(&record, 1)).code == SendCode::Accepted;
}

bool transfer_one(Loopback& stack, RecordFragment& into) {
    if (stack.pump(kLink, 1).fragments != 1) return false;
    return stack.receive(kLink, std::span<RecordFragment>(&into, 1)).fragments == 1;
}

void small_event_bench() {
    constexpr std::size_t count = 200000;
    Loopback stack({1, 4, 1, 256, 8}, kPeerKey);
    open_link(stack);
    auto copies = std::make_shared<BufferCopyCounter>();
    BufferHandle payload = filled_buffer(kEventBytes, std::byte{0x41}, copies);
    Record event{TrafficKind::Event, DeliveryRule::Ordered, 1, 0, full(payload)};
    std::array<RecordFragment, 1> received;
    const auto start = Clock::now();
    for (std::size_t i = 0; i < count; ++i) {
        if (!send_one(stack, event) || !transfer_one(stack, received[0])) std::abort();
    }
    const double elapsed = ns(start, Clock::now());
    std::printf("RESULT small_events count=%zu records_per_second=%.0f ns_per_record=%.1f payload_copy_bytes=%llu\n",
                count, double(count) * 1e9 / elapsed, elapsed / double(count),
                static_cast<unsigned long long>(copies->payload_bytes_copied.load()));
}

void big_record_bench() {
    Loopback stack({1, 2, 1, kFragmentBytes, 8}, kPeerKey);
    open_link(stack);
    auto copies = std::make_shared<BufferCopyCounter>();
    BufferHandle payload = filled_buffer(kBigBytes, std::byte{0x52}, copies);
    Record record{TrafficKind::Stream, DeliveryRule::Ordered, 2, 0, full(payload)};
    if (!send_one(stack, record)) std::abort();

    std::array<RecordFragment, 1> received;
    std::size_t bytes = 0;
    std::size_t fragments = 0;
    const auto start = Clock::now();
    for (;;) {
        if (stack.pump(kLink, 1).fragments != 1) std::abort();
        if (stack.receive(kLink, received).fragments != 1) std::abort();
        bytes += received[0].payload.size;
        ++fragments;
        if (received[0].last) break;
    }
    const double elapsed = ns(start, Clock::now());
    const double mib_per_second = double(bytes) * 1e9 / elapsed / (1024.0 * 1024.0);
    std::printf("RESULT big_record bytes=%zu fragments=%zu mib_per_second=%.2f payload_copy_bytes=%llu\n",
                bytes, fragments, mib_per_second, static_cast<unsigned long long>(copies->payload_bytes_copied.load()));
}

std::vector<double> idle_event_latencies(std::size_t samples, const BufferHandle& payload) {
    Loopback stack({1, 4, 1, kFragmentBytes, 8}, kPeerKey);
    open_link(stack);
    Record event{TrafficKind::Event, DeliveryRule::Ordered, 3, 0, full(payload)};
    std::vector<double> times;
    times.reserve(samples);
    std::array<RecordFragment, 1> received;
    for (std::size_t i = 0; i < samples; ++i) {
        const auto start = Clock::now();
        if (!send_one(stack, event) || !transfer_one(stack, received[0])) std::abort();
        times.push_back(ns(start, Clock::now()));
    }
    return times;
}

std::vector<double> busy_event_latencies(std::size_t samples, const BufferHandle& payload) {
    Loopback stack({1, 4, 2, kFragmentBytes, 8}, kPeerKey);
    open_link(stack);
    BufferHandle big_payload = filled_buffer((samples + 4) * kFragmentBytes, std::byte{0x63});
    Record big{TrafficKind::Stream, DeliveryRule::Ordered, 4, 0, full(big_payload)};
    if (!send_one(stack, big)) std::abort();

    std::vector<double> times;
    times.reserve(samples);
    std::array<RecordFragment, 1> fragment;
    Record event{TrafficKind::Event, DeliveryRule::Ordered, 3, 0, full(payload)};
    for (std::size_t i = 0; i < samples; ++i) {
        if (stack.pump(kLink, 1).fragments != 1) std::abort();
        const auto start = Clock::now();
        if (!send_one(stack, event)) std::abort();
        if (stack.pump(kLink, 1).fragments != 0) std::abort();
        if (stack.receive(kLink, fragment).fragments != 1 || fragment[0].traffic != TrafficKind::Stream) std::abort();
        if (stack.pump(kLink, 1).fragments != 1) std::abort();
        if (stack.receive(kLink, fragment).fragments != 1 || fragment[0].traffic != TrafficKind::Event) std::abort();
        times.push_back(ns(start, Clock::now()));
    }
    return times;
}

void event_latency_bench() {
    BufferHandle payload = filled_buffer(kEventBytes, std::byte{0x45});
    const std::vector<double> idle = idle_event_latencies(kEventSamples, payload);
    const std::vector<double> busy = busy_event_latencies(kEventSamples, payload);
    const double idle_p50 = percentile(idle, 0.50);
    const double busy_p50 = percentile(busy, 0.50);
    const double busy_p99 = percentile(busy, 0.99);
    std::printf("RESULT event_latency samples=%zu idle_p50_ns=%.1f busy_p50_ns=%.1f busy_p99_ns=%.1f extra_p50_ns=%.1f fragment_bytes=%zu\n",
                kEventSamples, idle_p50, busy_p50, busy_p99, busy_p50 - idle_p50, kFragmentBytes);
}

void latest_replacement_bench() {
    for (std::size_t depth : {std::size_t(1), std::size_t(1024), std::size_t(8192)}) {
        Loopback stack({1, depth + 1, depth + 1, 256, 8}, kPeerKey);
        open_link(stack);
        BufferHandle payload = filled_buffer(8, std::byte{0x71});
        std::vector<Record> initial;
        initial.reserve(depth);
        for (std::size_t i = 0; i < depth; ++i)
            initial.push_back({TrafficKind::Stream, DeliveryRule::LatestOnly, 9, i + 1, full(payload)});
        if (stack.send(kLink, initial).code != SendCode::Accepted) std::abort();
        Record update{TrafficKind::Stream, DeliveryRule::LatestOnly, 9, depth ? depth / 2 + 1 : 1, full(payload)};
        const auto start = Clock::now();
        for (std::size_t i = 0; i < kReplacementIterations; ++i)
            if (!send_one(stack, update)) std::abort();
        const double elapsed = ns(start, Clock::now());
        std::printf("RESULT latest_replace queue_depth=%zu iterations=%zu ns_per_record=%.1f records_per_second=%.0f replacements=%llu\n",
                    depth, kReplacementIterations, elapsed / double(kReplacementIterations),
                    double(kReplacementIterations) * 1e9 / elapsed,
                    static_cast<unsigned long long>(stack.stats(kLink).latest_replacements));
    }
}

} // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    std::puts("Network loopback benchmarks: shared-buffer scheduler only; not QUIC or wire throughput.");
    small_event_bench();
    big_record_bench();
    event_latency_bench();
    latest_replacement_bench();
    return 0;
}
