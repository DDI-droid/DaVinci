#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <span>
#include <tuple>
#include <utility>
#include <vector>

#include "davinci/net/loopback.hpp"

using namespace dv::net;

namespace {

constexpr LinkId kLink = 1;
constexpr LinkId kOtherLink = 2;
constexpr std::size_t kKiB = 1024;
constexpr std::size_t kMiB = 1024 * kKiB;
constexpr std::size_t kUnit = 4 * kKiB;
constexpr std::size_t kChainLimit = 8;
constexpr std::array<std::byte, 2> kEndpoint{std::byte{0x01}, std::byte{0x02}};
constexpr std::array<std::byte, 4> kPeerKey{std::byte{0x11}, std::byte{0x22}, std::byte{0x33}, std::byte{0x44}};

std::byte pattern(std::uint64_t position, ChannelId seed) {
    return static_cast<std::byte>(static_cast<unsigned char>((position * 131 + seed) & 0xFF));
}

// Same hash as Loopback, so the collision test can pick keys that share a latest-only bucket.
std::size_t test_hash(TrafficKind traffic, ChannelId channel, RecordKey key) {
    std::uint64_t value = key ^ (channel + 0x9E3779B97F4A7C15ull + (key << 6) + (key >> 2));
    value ^= std::uint64_t(traffic) * 0xD6E8FEB86659FD93ull;
    value ^= value >> 30;
    value *= 0xBF58476D1CE4E5B9ull;
    value ^= value >> 27;
    value *= 0x94D049BB133111EBull;
    value ^= value >> 31;
    return static_cast<std::size_t>(value);
}

QueueLimits limits() {
    QueueLimits q;
    q.max_links = 2;
    q.max_send_unit_bytes = kUnit;
    q.max_events_per_round = 4;
    q.max_status_events = 16;
    q.data.max_records_per_link = 8;
    q.data.max_channels_per_link = 8;
    q.data.max_record_bytes_per_channel = 64 * kKiB;
    q.data.max_record_bytes_per_link = 256 * kKiB;
    q.data.max_record_bytes_total = kMiB;
    q.data.max_chunks_per_link = 8;
    q.data.max_chunk_bytes_per_link = 32 * kKiB;
    q.data.max_chunk_bytes_total = 128 * kKiB;
    q.events.max_records_per_link = 8;
    q.events.max_record_bytes_per_link = 64 * kKiB;
    q.events.max_record_bytes_total = 256 * kKiB;
    q.events.max_chunks_per_link = 8;
    q.events.max_chunk_bytes_per_link = 32 * kKiB;
    q.events.max_chunk_bytes_total = 128 * kKiB;
    return q;
}

// Streams its bytes by offset; each read returns a fresh, independently owned chunk.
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

Record ordered(TrafficKind traffic, ChannelId channel, std::uint64_t size, ChannelWeight weight = 1) {
    Record record;
    record.traffic = traffic;
    record.delivery = DeliveryRule::Ordered;
    record.channel = channel;
    record.weight = weight;
    record.source = std::make_shared<PatternSource>(size, channel);
    return record;
}

Record latest(TrafficKind traffic, ChannelId channel, RecordKey key, std::uint64_t size) {
    Record record = ordered(traffic, channel, size);
    record.delivery = DeliveryRule::LatestOnly;
    record.key = key;
    return record;
}

void open_link(Loopback& stack, LinkId link = kLink) {
    REQUIRE(stack.apply({LinkIntentKind::Open, link, kEndpoint}) == IntentResult::Accepted);
    std::array<LinkStatus, 4> statuses;
    stack.poll_status(statuses);
}

SendResult send_one(Loopback& stack, const Record& record, LinkId link = kLink) {
    return stack.send(link, std::span<const Record>(&record, 1));
}

struct Completion {
    TrafficKind traffic = TrafficKind::State;
    ChannelId channel = 0;
    RecordId id = 0;
    std::uint64_t size = 0;
};

// Rebuilds records from fragments; a record counts only when its offsets are contiguous and its bytes match.
class Assembler {
public:
    void add(const RecordFragment& fragment) {
        Partial& partial = partials_[std::make_tuple(fragment.traffic, fragment.channel, fragment.key)];
        const bool newer = fragment.attempt > partial.attempt || (fragment.attempt == partial.attempt && fragment.id > partial.id);
        if (newer) {
            if (partial.open) ++discarded;
            partial = Partial{};
            partial.id = fragment.id;
            partial.attempt = fragment.attempt;
            partial.size = fragment.record_size;
            partial.open = fragment.first;
        }
        if (!partial.open || fragment.id != partial.id || fragment.attempt != partial.attempt) return;
        if (fragment.record_offset != partial.next) {
            partial.open = false;
            ++discarded;
            return;
        }
        if (fragment.payload) {
            const auto view = fragment.payload->bytes();
            for (std::size_t i = 0; i < view.size(); ++i)
                if (view[i] != pattern(fragment.record_offset + i, fragment.channel)) ++corrupt;
            partial.next += view.size();
        }
        if (!fragment.last) return;
        partial.open = false;
        if (partial.next == partial.size) completed.push_back({fragment.traffic, fragment.channel, fragment.id, partial.size});
        else ++corrupt;
    }

    std::vector<Completion> completed;
    std::size_t discarded = 0;
    std::size_t corrupt = 0;

private:
    struct Partial {
        RecordId id = 0;
        TransferAttempt attempt = 0;
        std::uint64_t next = 0;
        std::uint64_t size = 0;
        bool open = false;
    };

    std::map<std::tuple<TrafficKind, ChannelId, RecordKey>, Partial> partials_;
};

void drain(Loopback& stack, Assembler& assembler, LinkId link = kLink) {
    std::array<RecordFragment, 16> buffer;
    while (true) {
        const ReceiveResult result = stack.receive(link, buffer);
        if (!result.fragments && !result.discarded_fragments) return;
        for (std::size_t i = 0; i < result.fragments; ++i) assembler.add(buffer[i]);
        for (RecordFragment& fragment : buffer) fragment = {};
    }
}

void pump_units(Loopback& stack, Assembler& assembler, std::size_t units, LinkId link = kLink) {
    for (std::size_t i = 0; i < units; ++i) {
        stack.pump(link);
        drain(stack, assembler, link);
    }
}

void pump_all(Loopback& stack, Assembler& assembler, LinkId link = kLink) {
    while (true) {
        const PumpResult result = stack.pump(link);
        drain(stack, assembler, link);
        if (!result.fragments && !result.dropped_fragments) return;
    }
}

} // namespace

TEST_CASE("each traffic kind arrives once and in order per channel") {
    Loopback stack(limits(), kPeerKey);
    open_link(stack);
    Assembler assembler;
    for (std::size_t i = 0; i < 3; ++i) REQUIRE(send_one(stack, ordered(TrafficKind::State, 1, 3 * kKiB + i * kKiB)).code == SendCode::Accepted);
    REQUIRE(send_one(stack, ordered(TrafficKind::Event, 2, 16)).code == SendCode::Accepted);
    REQUIRE(send_one(stack, ordered(TrafficKind::Stream, 3, 20 * kKiB)).code == SendCode::Accepted);
    REQUIRE(send_one(stack, ordered(TrafficKind::State, 4, 0)).code == SendCode::Accepted);
    pump_all(stack, assembler);
    REQUIRE(assembler.completed.size() == 6);
    CHECK(assembler.corrupt == 0);
    CHECK(assembler.discarded == 0);
    std::vector<RecordId> channel_one;
    for (const Completion& done : assembler.completed)
        if (done.channel == 1) channel_one.push_back(done.id);
    CHECK(channel_one == std::vector<RecordId>{1, 2, 3});
}

TEST_CASE("a record larger than the window and the queue limits still arrives whole") {
    QueueLimits q = limits();
    q.data.max_record_bytes_per_channel = kUnit;
    q.data.max_record_bytes_per_link = kUnit;
    q.data.max_record_bytes_total = kUnit;
    q.data.max_chunk_bytes_per_link = 2 * kUnit;
    q.data.max_chunk_bytes_total = 2 * kUnit;
    Loopback stack(q, kPeerKey);
    open_link(stack);
    Assembler assembler;
    REQUIRE(send_one(stack, ordered(TrafficKind::Stream, 1, kMiB)).code == SendCode::Accepted);
    pump_all(stack, assembler);
    REQUIRE(assembler.completed.size() == 1);
    CHECK(assembler.completed[0].size == kMiB);
    CHECK(assembler.corrupt == 0);
    CHECK(stack.stats(kLink).peak_chunk_bytes <= 2 * kUnit);
    CHECK(stack.stats(kLink).peak_record_bytes <= kUnit);
}

TEST_CASE("an event overtakes a big record at the next send unit") {
    Loopback stack(limits(), kPeerKey);
    open_link(stack);
    Assembler assembler;
    REQUIRE(send_one(stack, ordered(TrafficKind::Stream, 2, 4 * kMiB)).code == SendCode::Accepted);
    pump_units(stack, assembler, 3);
    REQUIRE(send_one(stack, ordered(TrafficKind::Event, 1, 16)).code == SendCode::Accepted);
    pump_units(stack, assembler, 1);
    REQUIRE(assembler.completed.size() == 1);
    CHECK(assembler.completed[0].traffic == TrafficKind::Event);
    pump_all(stack, assembler);
    REQUIRE(assembler.completed.size() == 2);
    CHECK(assembler.completed[1].traffic == TrafficKind::Stream);
    CHECK(assembler.corrupt == 0);
}

TEST_CASE("every event sent during a big record arrives before the record finishes") {
    Loopback stack(limits(), kPeerKey);
    open_link(stack);
    Assembler assembler;
    REQUIRE(send_one(stack, ordered(TrafficKind::Stream, 2, 8 * kMiB)).code == SendCode::Accepted);
    std::size_t sent = 0;
    for (std::size_t unit = 0; unit < 4000 && assembler.completed.size() < 9; ++unit) {
        if (unit % 300 == 7 && sent < 8) {
            REQUIRE(send_one(stack, ordered(TrafficKind::Event, 1, 16)).code == SendCode::Accepted);
            ++sent;
        }
        pump_units(stack, assembler, 1);
    }
    REQUIRE(assembler.completed.size() == 9);
    for (std::size_t i = 0; i < 8; ++i) CHECK(assembler.completed[i].traffic == TrafficKind::Event);
    CHECK(assembler.completed[8].traffic == TrafficKind::Stream);
    CHECK(assembler.corrupt == 0);
}

TEST_CASE("a full data reserve never blocks an event") {
    QueueLimits q = limits();
    q.data.max_records_per_link = 1;
    Loopback stack(q, kPeerKey);
    open_link(stack);
    Assembler assembler;
    REQUIRE(send_one(stack, ordered(TrafficKind::Stream, 2, 2 * kMiB)).code == SendCode::Accepted);
    const SendResult blocked = send_one(stack, ordered(TrafficKind::Stream, 3, kKiB));
    CHECK(blocked.code == SendCode::Backpressured);
    CHECK(blocked.accepted_records == 0);
    REQUIRE(send_one(stack, ordered(TrafficKind::Event, 1, 16)).code == SendCode::Accepted);
    pump_units(stack, assembler, 1);
    REQUIRE(assembler.completed.size() == 1);
    CHECK(assembler.completed[0].traffic == TrafficKind::Event);
    pump_all(stack, assembler);
    CHECK(assembler.completed.size() == 2);
}

TEST_CASE("the event reserve is separate and bounded") {
    QueueLimits q = limits();
    q.events.max_records_per_link = 1;
    Loopback stack(q, kPeerKey);
    open_link(stack);
    REQUIRE(send_one(stack, ordered(TrafficKind::Event, 1, 16)).code == SendCode::Accepted);
    CHECK(send_one(stack, ordered(TrafficKind::Event, 1, 16)).code == SendCode::Backpressured);
    CHECK(send_one(stack, latest(TrafficKind::Event, 1, 5, 16)).code == SendCode::InvalidRecord);
}

TEST_CASE("events are sent in bounded runs when data waits") {
    QueueLimits q = limits();
    q.max_events_per_round = 2;
    Loopback bounded(q, kPeerKey);
    open_link(bounded);
    REQUIRE(send_one(bounded, ordered(TrafficKind::Stream, 1, kMiB)).code == SendCode::Accepted);
    for (std::size_t i = 0; i < 5; ++i) REQUIRE(send_one(bounded, ordered(TrafficKind::Event, 2, 16)).code == SendCode::Accepted);
    std::vector<bool> event_unit;
    for (std::size_t i = 0; i < 6; ++i) {
        const LoopbackStats before = bounded.stats(kLink);
        bounded.pump(kLink);
        event_unit.push_back(bounded.stats(kLink).event_units > before.event_units);
    }
    CHECK(event_unit == std::vector<bool>{true, true, false, true, true, false});
}

TEST_CASE("weights share data units in proportion") {
    Loopback stack(limits(), kPeerKey);
    open_link(stack);
    REQUIRE(send_one(stack, ordered(TrafficKind::Stream, 1, kMiB, 3)).code == SendCode::Accepted);
    REQUIRE(send_one(stack, ordered(TrafficKind::Stream, 2, kMiB, 1)).code == SendCode::Accepted);
    std::uint64_t bytes_heavy = 0;
    std::uint64_t bytes_light = 0;
    std::array<RecordFragment, 4> buffer;
    for (std::size_t i = 0; i < 100; ++i) {
        REQUIRE(stack.pump(kLink).fragments == 1);
        REQUIRE(stack.receive(kLink, buffer).fragments == 1);
        if (buffer[0].channel == 1) bytes_heavy += buffer[0].payload->size();
        else bytes_light += buffer[0].payload->size();
        buffer[0] = {};
    }
    CHECK(bytes_light == 25 * kUnit);
    CHECK(bytes_heavy == 3 * bytes_light);
}

TEST_CASE("state and bulk progress under a sustained event flood") {
    Loopback stack(limits(), kPeerKey);
    open_link(stack);
    Assembler assembler;
    REQUIRE(send_one(stack, ordered(TrafficKind::State, 1, 16 * kKiB)).code == SendCode::Accepted);
    REQUIRE(send_one(stack, ordered(TrafficKind::Stream, 2, kMiB)).code == SendCode::Accepted);
    for (std::size_t i = 0; i < 200; ++i) {
        send_one(stack, ordered(TrafficKind::Event, 3, 16));
        pump_units(stack, assembler, 1);
    }
    bool state_done = false;
    for (const Completion& done : assembler.completed) state_done = state_done || done.traffic == TrafficKind::State;
    CHECK(state_done);
    CHECK(stack.stats(kLink).data_units >= 30);
    CHECK(stack.stats(kLink).event_units >= 150);
    CHECK(assembler.corrupt == 0);
}

TEST_CASE("an unsent latest-only record is replaced by the newer generation") {
    Loopback stack(limits(), kPeerKey);
    open_link(stack);
    Assembler assembler;
    REQUIRE(send_one(stack, latest(TrafficKind::Stream, 1, 9, kMiB)).code == SendCode::Accepted);
    const SendResult second = send_one(stack, latest(TrafficKind::Stream, 1, 9, 16 * kKiB));
    CHECK(second.code == SendCode::Accepted);
    CHECK(second.replaced_records == 1);
    pump_all(stack, assembler);
    REQUIRE(assembler.completed.size() == 1);
    CHECK(assembler.completed[0].id == 2);
    CHECK(assembler.completed[0].size == 16 * kKiB);
}

TEST_CASE("a lost middle fragment is never completed and a newer generation discards it") {
    Loopback stack(limits(), kPeerKey);
    open_link(stack);
    Assembler assembler;
    REQUIRE(send_one(stack, latest(TrafficKind::Stream, 1, 9, 64 * kKiB)).code == SendCode::Accepted);
    pump_units(stack, assembler, 1);
    REQUIRE(stack.drop_next_fragment(kLink));
    pump_units(stack, assembler, 1);
    pump_units(stack, assembler, 1);
    REQUIRE(send_one(stack, latest(TrafficKind::Stream, 1, 9, 8 * kKiB)).code == SendCode::Accepted);
    pump_all(stack, assembler);
    REQUIRE(assembler.completed.size() == 1);
    CHECK(assembler.completed[0].id == 2);
    CHECK(assembler.completed[0].size == 8 * kKiB);
    CHECK(assembler.discarded >= 1);
    CHECK(assembler.corrupt == 0);
}

TEST_CASE("a newer generation replaces a record whose first units were received") {
    Loopback stack(limits(), kPeerKey);
    open_link(stack);
    Assembler assembler;
    REQUIRE(send_one(stack, latest(TrafficKind::Stream, 1, 9, 64 * kKiB)).code == SendCode::Accepted);
    pump_units(stack, assembler, 2);
    REQUIRE(send_one(stack, latest(TrafficKind::Stream, 1, 9, 8 * kKiB)).code == SendCode::Accepted);
    pump_all(stack, assembler);
    REQUIRE(assembler.completed.size() == 1);
    CHECK(assembler.completed[0].id == 2);
    CHECK(assembler.discarded >= 1);
}

TEST_CASE("link loss restarts an incomplete record from offset zero once") {
    Loopback stack(limits(), kPeerKey);
    open_link(stack);
    Assembler assembler;
    REQUIRE(send_one(stack, ordered(TrafficKind::Stream, 1, 64 * kKiB)).code == SendCode::Accepted);
    REQUIRE(send_one(stack, ordered(TrafficKind::Event, 2, 16)).code == SendCode::Accepted);
    pump_units(stack, assembler, 2);
    REQUIRE(stack.set_link_up(kLink, false));
    REQUIRE(stack.set_link_up(kLink, true));
    pump_all(stack, assembler);
    CHECK(assembler.completed.size() == 2);
    CHECK(assembler.discarded >= 1);
    CHECK(assembler.corrupt == 0);
}

TEST_CASE("link loss drops fragments held in the queue and resends them") {
    Loopback stack(limits(), kPeerKey);
    open_link(stack);
    Assembler assembler;
    REQUIRE(send_one(stack, ordered(TrafficKind::Stream, 1, 64 * kKiB)).code == SendCode::Accepted);
    stack.pump(kLink);
    stack.pump(kLink);
    REQUIRE(stack.set_link_up(kLink, false));
    REQUIRE(stack.set_link_up(kLink, true));
    pump_all(stack, assembler);
    REQUIRE(assembler.completed.size() == 1);
    CHECK(assembler.completed[0].size == 64 * kKiB);
    CHECK(assembler.corrupt == 0);
}

TEST_CASE("admission charges bytes per channel and per link and reports the accepted prefix") {
    QueueLimits q = limits();
    q.data.max_record_bytes_per_channel = 2 * kUnit;
    q.data.max_record_bytes_per_link = 3 * kUnit;
    Loopback stack(q, kPeerKey);
    open_link(stack);
    const std::array<Record, 3> batch{ordered(TrafficKind::Stream, 1, kMiB), ordered(TrafficKind::Stream, 1, kMiB),
                                      ordered(TrafficKind::Stream, 1, kMiB)};
    const SendResult first = stack.send(kLink, batch);
    CHECK(first.code == SendCode::Backpressured);
    CHECK(first.accepted_records == 2);
    CHECK(send_one(stack, ordered(TrafficKind::Stream, 2, kMiB)).code == SendCode::Accepted);
    CHECK(send_one(stack, ordered(TrafficKind::Stream, 3, kMiB)).code == SendCode::Backpressured);
    CHECK(stack.stats(kLink).held_record_bytes == 3 * kUnit);
}

TEST_CASE("the aggregate byte limit applies across links") {
    QueueLimits q = limits();
    q.data.max_record_bytes_total = 2 * kUnit;
    Loopback stack(q, kPeerKey);
    open_link(stack, kLink);
    open_link(stack, kOtherLink);
    CHECK(send_one(stack, ordered(TrafficKind::Stream, 1, kMiB), kLink).code == SendCode::Accepted);
    CHECK(send_one(stack, ordered(TrafficKind::Stream, 1, kMiB), kOtherLink).code == SendCode::Accepted);
    CHECK(send_one(stack, ordered(TrafficKind::Stream, 2, kMiB), kOtherLink).code == SendCode::Backpressured);
}

TEST_CASE("the record count limit refuses the rest of a batch explicitly") {
    QueueLimits q = limits();
    q.data.max_records_per_link = 2;
    Loopback stack(q, kPeerKey);
    open_link(stack);
    Assembler assembler;
    const std::array<Record, 3> batch{ordered(TrafficKind::State, 1, kKiB), ordered(TrafficKind::State, 1, kKiB),
                                      ordered(TrafficKind::State, 1, kKiB)};
    const SendResult first = stack.send(kLink, batch);
    CHECK(first.code == SendCode::Backpressured);
    CHECK(first.accepted_records == 2);
    pump_all(stack, assembler);
    CHECK(send_one(stack, batch[2]).code == SendCode::Accepted);
}

TEST_CASE("payloads are shared, not copied, from the source to the receiver") {
    Loopback stack(limits(), kPeerKey);
    open_link(stack);
    auto issued = std::make_shared<std::vector<BufferHandle>>();
    Record record;
    record.traffic = TrafficKind::Stream;
    record.channel = 1;
    record.source = std::make_shared<PatternSource>(256 * kKiB, 1, issued);
    REQUIRE(send_one(stack, record).code == SendCode::Accepted);
    std::size_t index = 0;
    std::array<RecordFragment, 1> buffer;
    while (stack.pump(kLink).fragments) {
        REQUIRE(stack.receive(kLink, buffer).fragments == 1);
        REQUIRE(index < issued->size());
        CHECK(buffer[0].payload == (*issued)[index]);
        ++index;
        buffer[0] = {};
    }
    CHECK(index == 64);
}

TEST_CASE("a failing source is reported, completes nothing, and frees its slot") {
    QueueLimits q = limits();
    q.data.max_records_per_link = 1;
    Loopback stack(q, kPeerKey);
    open_link(stack);
    Assembler assembler;
    Record broken;
    broken.traffic = TrafficKind::Stream;
    broken.channel = 1;
    broken.source = std::make_shared<BrokenSource>();
    REQUIRE(send_one(stack, broken).code == SendCode::Accepted);
    CHECK(stack.pump(kLink).source_error);
    CHECK(stack.stats(kLink).source_errors == 1);
    CHECK(stack.stats(kLink).held_record_bytes == 0);
    REQUIRE(send_one(stack, ordered(TrafficKind::Stream, 1, kUnit)).code == SendCode::Accepted);
    pump_all(stack, assembler);
    REQUIRE(assembler.completed.size() == 1);
    CHECK(assembler.corrupt == 0);
}

TEST_CASE("dropping the last fragment frees the record") {
    QueueLimits q = limits();
    q.data.max_records_per_link = 1;
    Loopback stack(q, kPeerKey);
    open_link(stack);
    REQUIRE(send_one(stack, ordered(TrafficKind::Stream, 1, kUnit)).code == SendCode::Accepted);
    REQUIRE(stack.drop_next_fragment(kLink));
    CHECK(stack.pump(kLink).dropped_fragments == 1);
    CHECK(send_one(stack, ordered(TrafficKind::Stream, 1, kUnit)).code == SendCode::Accepted);
}

TEST_CASE("latest-only lookups stay bounded when keys collide") {
    constexpr std::size_t data_records = 16;
    QueueLimits q = limits();
    q.data.max_records_per_link = data_records;
    Loopback stack(q, kPeerKey);
    open_link(stack);
    const std::size_t buckets = 2 * data_records + 1;
    const std::size_t target = test_hash(TrafficKind::Stream, 7, 1) % buckets;
    std::vector<RecordKey> keys;
    for (RecordKey key = 1; keys.size() < kChainLimit + 1 && key < 100000; ++key)
        if (test_hash(TrafficKind::Stream, 7, key) % buckets == target) keys.push_back(key);
    REQUIRE(keys.size() == kChainLimit + 1);
    for (std::size_t i = 0; i < kChainLimit; ++i) REQUIRE(send_one(stack, latest(TrafficKind::Stream, 7, keys[i], kKiB)).code == SendCode::Accepted);
    CHECK(send_one(stack, latest(TrafficKind::Stream, 7, keys[kChainLimit], kKiB)).code == SendCode::Backpressured);
    CHECK(send_one(stack, latest(TrafficKind::Stream, 7, keys[3], kKiB)).code == SendCode::Accepted);
}

TEST_CASE("link status follows open, down, up and close") {
    Loopback stack(limits(), kPeerKey);
    REQUIRE(stack.apply({LinkIntentKind::Open, kLink, kEndpoint}) == IntentResult::Accepted);
    std::array<LinkStatus, 4> statuses;
    REQUIRE(stack.poll_status(statuses) == 2);
    CHECK(statuses[0].kind == LinkStatusKind::Candidate);
    CHECK(statuses[1].kind == LinkStatusKind::Up);
    REQUIRE(stack.set_link_up(kLink, false));
    REQUIRE(stack.poll_status(statuses) == 1);
    CHECK(statuses[0].kind == LinkStatusKind::Down);
    CHECK(send_one(stack, ordered(TrafficKind::State, 1, 16)).code == SendCode::LinkDown);
    REQUIRE(stack.set_link_up(kLink, true));
    REQUIRE(stack.poll_status(statuses) == 2);
    CHECK(stack.apply({LinkIntentKind::Close, kLink, {}}) == IntentResult::Accepted);
}
