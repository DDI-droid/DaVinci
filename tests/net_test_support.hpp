#pragma once

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <span>
#include <utility>
#include <vector>

#include "davinci/net/limits.hpp"
#include "davinci/net/loopback.hpp"
#include "davinci/net/reassembly.hpp"
#include "davinci/net/sources.hpp"

namespace net_test {

using namespace dv::net;

inline constexpr LinkId kLink = 1;
inline constexpr LinkId kOtherLink = 2;
inline constexpr std::size_t kKiB = 1024;
inline constexpr std::size_t kMiB = 1024 * kKiB;
inline constexpr std::size_t kUnit = 4 * kKiB;
inline constexpr std::array<std::byte, 2> kEndpoint{std::byte{0x01}, std::byte{0x02}};
inline constexpr std::array<std::byte, 4> kPeerKey{std::byte{0x11}, std::byte{0x22}, std::byte{0x33}, std::byte{0x44}};

inline std::byte pattern(std::uint64_t position, ChannelId seed) {
    return static_cast<std::byte>(static_cast<unsigned char>((position * 131 + seed) & 0xFF));
}

// Streams its bytes by offset, each read returning a fresh, independently owned chunk.
class PatternSource final : public RecordSource {
public:
    PatternSource(std::uint64_t size, ChannelId seed, std::shared_ptr<std::vector<BufferHandle>> issued = {})
        : size_(size), seed_(seed), issued_(std::move(issued)) {}

    std::uint64_t size() const noexcept override { return size_; }

    BufferHandle read_chunk(std::uint64_t offset, std::size_t max_bytes) const override {
        if (offset >= size_ || !max_bytes) return {};
        const std::size_t amount = static_cast<std::size_t>(std::min<std::uint64_t>(size_ - offset, max_bytes));
        auto storage = std::make_shared<std::vector<std::byte>>(amount);
        for (std::size_t i = 0; i < amount; ++i) (*storage)[i] = pattern(offset + i, seed_);
        std::shared_ptr<const void> owner = storage;
        BufferHandle chunk = std::make_shared<const Buffer>(std::move(owner), std::span<const std::byte>(storage->data(), storage->size()));
        if (issued_) issued_->push_back(chunk);
        return chunk;
    }

private:
    std::uint64_t size_;
    ChannelId seed_;
    std::shared_ptr<std::vector<BufferHandle>> issued_;
};

class BrokenSource final : public RecordSource {
public:
    std::uint64_t size() const noexcept override { return 8 * kKiB; }
    BufferHandle read_chunk(std::uint64_t, std::size_t) const override { return {}; }
};

inline Record ordered(TrafficKind traffic, ChannelId channel, std::uint64_t size, ChannelWeight weight = 1) {
    Record record;
    record.traffic = traffic;
    record.delivery = DeliveryRule::Ordered;
    record.channel = channel;
    record.weight = weight;
    record.source = std::make_shared<PatternSource>(size, channel);
    return record;
}

inline Record latest(TrafficKind traffic, ChannelId channel, RecordKey key, std::uint64_t size) {
    Record record = ordered(traffic, channel, size);
    record.delivery = DeliveryRule::LatestOnly;
    record.key = key;
    return record;
}

inline QueueLimits limits() {
    QueueLimits q;
    q.max_links = 2;
    q.max_send_unit_bytes = kUnit;
    q.min_unit_cost = 64;
    q.max_events_per_round = 4;
    q.max_status_events = 16;
    q.hash_seed = 0;
    q.data.records_per_link = 8;
    q.data.records_total = 16;
    q.data.records_per_channel = 4;
    q.data.channels_per_kind = 4;
    q.data.bytes_per_channel = 64 * kKiB;
    q.data.bytes_per_link = 256 * kKiB;
    q.data.bytes_total = kMiB;
    q.data.chunks_per_link = 8;
    q.data.chunk_bytes_per_link = 32 * kKiB;
    q.data.chunk_bytes_total = 128 * kKiB;
    q.events.records_per_link = 8;
    q.events.records_total = 16;
    q.events.bytes_per_link = 64 * kKiB;
    q.events.bytes_total = 256 * kKiB;
    q.events.chunks_per_link = 8;
    q.events.chunk_bytes_per_link = 32 * kKiB;
    q.events.chunk_bytes_total = 128 * kKiB;
    return q;
}

inline void open_link(Loopback& stack, LinkId link = kLink) {
    REQUIRE(stack.apply({LinkIntentKind::Open, link, kEndpoint}) == IntentResult::Accepted);
    std::array<LinkStatus, 4> statuses;
    stack.poll_status(statuses);
}

inline SendResult send_one(Loopback& stack, const Record& record, LinkId link = kLink) {
    return stack.send(link, std::span<const Record>(&record, 1));
}

// Takes the link down and up again and clears the status events both produce.
inline void reconnect(Loopback& stack, LinkId link = kLink) {
    std::array<LinkStatus, 8> statuses;
    while (stack.poll_status(statuses)) {
    }
    REQUIRE(stack.set_link_up(link, false));
    REQUIRE(stack.set_link_up(link, true));
    while (stack.poll_status(statuses)) {
    }
}

struct Completion {
    TrafficKind traffic = TrafficKind::State;
    ChannelId channel = 0;
    RecordId id = 0;
    std::uint64_t size = 0;
    bool streamed = false;
};

struct Abort {
    TrafficKind traffic = TrafficKind::State;
    ChannelId channel = 0;
    RecordId id = 0;
    AbortReason reason = AbortReason::Gap;
};

// Checks every chunk and every completed piece against the pattern the sources produce.
class Collector final : public ReassemblySink {
public:
    void chunk(const RecordFragment& fragment) override {
        std::uint64_t& seen = seen_[std::make_pair(fragment.traffic, fragment.channel)];
        if (fragment.record_offset != seen) ++corrupt;
        if (!fragment.payload) return;
        const auto view = fragment.payload->bytes();
        for (std::size_t i = 0; i < view.size(); ++i)
            if (view[i] != pattern(fragment.record_offset + i, fragment.channel)) ++corrupt;
        seen += view.size();
        ++chunks;
    }

    void completed(const RecordFragment& last, std::span<const BufferHandle> pieces, bool streamed) override {
        std::uint64_t& seen = seen_[std::make_pair(last.traffic, last.channel)];
        if (seen != last.record_size) ++corrupt;
        std::uint64_t offset = 0;
        for (const BufferHandle& piece : pieces) {
            const auto view = piece->bytes();
            for (std::size_t i = 0; i < view.size(); ++i)
                if (view[i] != pattern(offset + i, last.channel)) ++corrupt;
            offset += view.size();
        }
        if (streamed ? !pieces.empty() : offset != last.record_size) ++corrupt;
        done.push_back({last.traffic, last.channel, last.id, last.record_size, streamed});
        seen = 0;
    }

    void aborted(TrafficKind traffic, ChannelId channel, RecordId id, AbortReason reason) override {
        seen_[std::make_pair(traffic, channel)] = 0;
        cancelled.push_back({traffic, channel, id, reason});
    }

    std::vector<Completion> done;
    std::vector<Abort> cancelled;
    std::size_t corrupt = 0;
    std::size_t chunks = 0;

private:
    std::map<std::pair<TrafficKind, ChannelId>, std::uint64_t> seen_;
};

inline ReassemblyLimits reassembly_limits() {
    ReassemblyLimits limits;
    limits.channels = 16;
    limits.bytes_per_channel = kMiB;
    limits.bytes_total = 4 * kMiB;
    return limits;
}

// The upper stack's receive side: a Reassembler and the sink it feeds.
struct Receiver {
    explicit Receiver(ReassemblyLimits limits = reassembly_limits()) : reassembler(limits) {}

    void drain(Loopback& stack, LinkId link = kLink) {
        std::array<RecordFragment, 16> scratch;
        while (true) {
            const ReceiveResult result = receive_records(stack, link, scratch, reassembler, sink);
            if (!result.fragments && !result.discarded_fragments) return;
        }
    }

    Reassembler reassembler;
    Collector sink;
};

inline void pump_units(Loopback& stack, Receiver& receiver, std::size_t units, LinkId link = kLink) {
    for (std::size_t i = 0; i < units; ++i) {
        stack.pump(link);
        receiver.drain(stack, link);
    }
}

inline void pump_all(Loopback& stack, Receiver& receiver, LinkId link = kLink) {
    while (true) {
        const PumpResult result = stack.pump(link);
        receiver.drain(stack, link);
        if (!result.fragments) return;
    }
}

} // namespace net_test
