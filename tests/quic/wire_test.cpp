#include <doctest/doctest.h>

#include <array>
#include <cstring>
#include <vector>

#include "davinci/net/datagram_guard.hpp"
#include "davinci/net/wire.hpp"

using namespace dv::net;
using namespace dv::net::wire;

namespace {

struct Collected final : ControlHandler {
    std::vector<Hello> hellos;
    std::vector<ProgressEntry> progress_entries;
    std::vector<Resume> resumes;

    void hello(const Hello& value) override { hellos.push_back(value); }
    void progress(const ProgressEntry& entry) override { progress_entries.push_back(entry); }
    void resume(const Resume& value) override { resumes.push_back(value); }
};

bool same(const FrameHeader& a, const FrameHeader& b) {
    return a.continued == b.continued && a.last == b.last && a.reset == b.reset && a.traffic == b.traffic && a.delivery == b.delivery && a.id == b.id &&
           a.channel == b.channel && a.key == b.key && a.weight == b.weight && a.record_size == b.record_size && a.record_offset == b.record_offset && a.length == b.length;
}

void check_frame_round_trip(const FrameHeader& header) {
    std::array<std::byte, kMaxFrameHeader> bytes{};
    const std::size_t written = put_frame_header(bytes.data(), header);
    REQUIRE(written > 0);
    REQUIRE(written <= kMaxFrameHeader);
    FrameHeader parsed;
    REQUIRE(get_frame_header(bytes.data(), written, parsed) == written);
    CHECK(same(parsed, header));
    for (std::size_t cut = 0; cut < written; ++cut) {
        FrameHeader partial;
        CHECK(get_frame_header(bytes.data(), cut, partial) == kIncomplete);
    }
}

// A record header parses as the last frame of the record, as long as what is left of it.
void check_record_round_trip(FrameHeader header) {
    std::array<std::byte, kMaxFrameHeader> bytes{};
    const std::size_t written = put_record_header(bytes.data(), header);
    REQUIRE(written > 0);
    REQUIRE(written <= kMaxFrameHeader);
    FrameHeader parsed;
    REQUIRE(get_record_header(bytes.data(), written, parsed) == written);
    header.last = true;
    header.length = header.reset ? 0 : header.record_size - header.record_offset;
    CHECK(same(parsed, header));
    for (std::size_t cut = 0; cut < written; ++cut) {
        FrameHeader partial;
        CHECK(get_record_header(bytes.data(), cut, partial) == kIncomplete);
    }
}

} // namespace

TEST_CASE("wire: a varint round-trips at every size boundary") {
    const std::array<std::uint64_t, 10> values{0, 1, 63, 64, 16383, 16384, (1u << 30) - 1, 1u << 30, 4000000000ull, kMaxVarint};
    for (std::uint64_t value : values) {
        std::array<std::byte, 8> bytes{};
        const std::size_t written = put_varint(bytes.data(), value);
        CHECK(written == varint_size(value));
        std::uint64_t parsed = 12345;
        CHECK(get_varint(bytes.data(), written, parsed) == written);
        CHECK(parsed == value);
        for (std::size_t cut = 0; cut < written; ++cut) CHECK(get_varint(bytes.data(), cut, parsed) == kIncomplete);
    }
    CHECK(varint_size(63) == 1);
    CHECK(varint_size(64) == 2);
    CHECK(varint_size(16384) == 4);
    CHECK(varint_size(std::uint64_t(1) << 30) == 8);
}

TEST_CASE("wire: a stream preface carries its kind, the sender's epoch, the channel slot and the record's place") {
    std::array<std::byte, kMaxPreface> bytes{};
    for (const Preface& preface : {Preface{StreamKind::Control, 0, 0, 0}, Preface{StreamKind::Events, 0x1122334455667788ull, 0, 0},
                                   Preface{StreamKind::Channel, 0xFEDCBA9876543210ull, 4321, 0}, Preface{StreamKind::Channel, 7, kMaxChannelSlots - 1, kMaxStreamSeq - 1}}) {
        const std::size_t written = put_preface(bytes.data(), preface);
        REQUIRE(written <= kMaxPreface);
        Preface parsed;
        REQUIRE(get_preface(bytes.data(), written, parsed) == written);
        CHECK(parsed.kind == preface.kind);
        CHECK(parsed.epoch == preface.epoch);
        CHECK(parsed.slot == preface.slot);
        CHECK(parsed.seq == preface.seq);
        for (std::size_t cut = 0; cut < written; ++cut) CHECK(get_preface(bytes.data(), cut, parsed) == kIncomplete);
    }
    const std::byte bad[1] = {std::byte{9}};
    Preface parsed;
    CHECK(get_preface(bad, 1, parsed) == kInvalid);
    const std::size_t written = put_preface(bytes.data(), Preface{StreamKind::Channel, 7, 1, kMaxStreamSeq});
    CHECK(get_preface(bytes.data(), written, parsed) == kInvalid);
}

TEST_CASE("wire: a frame header round-trips for new, resumed, latest-only, reset and continued frames") {
    FrameHeader event;
    event.traffic = TrafficKind::Event;
    event.id = 77;
    event.record_size = 64;
    event.length = 64;
    event.last = true;
    check_frame_round_trip(event);

    FrameHeader resumed;
    resumed.traffic = TrafficKind::Stream;
    resumed.id = 1ull << 40;
    resumed.channel = 9;
    resumed.weight = 4;
    resumed.record_size = 5ull << 30;
    resumed.record_offset = 3ull << 30;
    resumed.length = 1100;
    check_frame_round_trip(resumed);

    FrameHeader latest;
    latest.traffic = TrafficKind::State;
    latest.delivery = DeliveryRule::LatestOnly;
    latest.id = 5;
    latest.channel = 3;
    latest.key = 999;
    latest.weight = 255;
    latest.record_size = 300;
    latest.length = 300;
    latest.last = true;
    check_frame_round_trip(latest);

    FrameHeader wide = latest;
    wide.channel = ~std::uint64_t(0);
    wide.key = ~std::uint64_t(0) - 7;
    check_frame_round_trip(wide);

    FrameHeader reset;
    reset.traffic = TrafficKind::Stream;
    reset.reset = true;
    reset.last = true;
    reset.id = 12;
    reset.channel = 4;
    reset.record_size = 9000;
    check_frame_round_trip(reset);

    FrameHeader continued;
    continued.continued = true;
    continued.length = 1100;
    check_frame_round_trip(continued);
    continued.last = true;
    continued.length = 17;
    check_frame_round_trip(continued);
}

TEST_CASE("wire: a frame header with impossible flags is invalid") {
    FrameHeader parsed;
    const std::byte wrong_traffic[3] = {std::byte{0x30}, std::byte{1}, std::byte{1}};
    CHECK(get_frame_header(wrong_traffic, 3, parsed) == kInvalid);
    const std::byte continued_with_traffic[2] = {std::byte{0x11}, std::byte{4}};
    CHECK(get_frame_header(continued_with_traffic, 2, parsed) == kInvalid);
    const std::byte zero_offset[7] = {std::byte{0x08}, std::byte{1}, std::byte{1}, std::byte{1}, std::byte{9}, std::byte{0}, std::byte{4}};
    CHECK(get_frame_header(zero_offset, 7, parsed) == kInvalid);
    const std::byte zero_weight[5] = {std::byte{0x00}, std::byte{1}, std::byte{1}, std::byte{0}, std::byte{9}};
    CHECK(get_frame_header(zero_weight, 5, parsed) == kInvalid);
}

TEST_CASE("wire: a record's stream carries one header, which names the record and what is left of it") {
    FrameHeader fresh;
    fresh.traffic = TrafficKind::Stream;
    fresh.id = 1000;
    fresh.channel = 1;
    fresh.weight = 2;
    fresh.record_size = 1ull << 20;
    check_record_round_trip(fresh);

    FrameHeader resumed = fresh;
    resumed.id = 1ull << 40;
    resumed.record_size = 5ull << 30;
    resumed.record_offset = 3ull << 30;
    check_record_round_trip(resumed);

    FrameHeader latest;
    latest.traffic = TrafficKind::State;
    latest.delivery = DeliveryRule::LatestOnly;
    latest.id = 5;
    latest.channel = 3;
    latest.key = 999;
    latest.weight = 255;
    latest.record_size = 3000;
    check_record_round_trip(latest);

    FrameHeader wide = latest;
    wide.channel = ~std::uint64_t(0);
    wide.key = ~std::uint64_t(0) - 7;
    check_record_round_trip(wide);

    FrameHeader empty = fresh;
    empty.record_size = 0;
    check_record_round_trip(empty);

    FrameHeader reset = fresh;
    reset.reset = true;
    reset.record_size = 9000;
    reset.record_offset = 4000;
    check_record_round_trip(reset);

    std::array<std::byte, kMaxFrameHeader> bytes{};
    CHECK(put_record_header(bytes.data(), fresh) == 9); // Flags, id, channel, weight and size: the record's only framing, however many units it goes in.
}

TEST_CASE("wire: a record header with a frame's flags, or an offset past its record, is invalid") {
    FrameHeader parsed;
    const std::byte continued[2] = {std::byte{0x01}, std::byte{4}};
    CHECK(get_record_header(continued, 2, parsed) == kInvalid);
    const std::byte last[6] = {std::byte{0x02}, std::byte{1}, std::byte{1}, std::byte{1}, std::byte{9}, std::byte{4}};
    CHECK(get_record_header(last, 6, parsed) == kInvalid);
    FrameHeader past;
    past.traffic = TrafficKind::Stream;
    past.id = 1;
    past.channel = 1;
    past.record_size = 100;
    past.record_offset = 101;
    std::array<std::byte, kMaxFrameHeader> bytes{};
    const std::size_t written = put_record_header(bytes.data(), past);
    CHECK(get_record_header(bytes.data(), written, parsed) == kInvalid);
}

TEST_CASE("wire: a small event costs eight header bytes and a continued fragment three") {
    FrameHeader event;
    event.traffic = TrafficKind::Event;
    event.id = 1000;
    event.record_size = 64;
    event.length = 64;
    event.last = true;
    std::array<std::byte, kMaxFrameHeader> bytes{};
    CHECK(put_frame_header(bytes.data(), event) == 8);
    FrameHeader continued;
    continued.continued = true;
    continued.length = 1100;
    CHECK(put_frame_header(bytes.data(), continued) == 3);
}

TEST_CASE("wire: a datagram header round-trips and refuses bytes that are not one") {
    for (const DatagramHeader& header : {DatagramHeader{TrafficKind::State, 5, 2, 7}, DatagramHeader{TrafficKind::Stream, 1ull << 33, ~std::uint64_t(0), 3}}) {
        std::array<std::byte, kMaxDatagramHeader> bytes{};
        const std::size_t written = put_datagram_header(bytes.data(), header);
        DatagramHeader parsed;
        REQUIRE(get_datagram_header(bytes.data(), written, parsed) == written);
        CHECK(parsed.traffic == header.traffic);
        CHECK(parsed.id == header.id);
        CHECK(parsed.channel == header.channel);
        CHECK(parsed.key == header.key);
        for (std::size_t cut = 0; cut < written; ++cut) CHECK(get_datagram_header(bytes.data(), cut, parsed) == kIncomplete);
    }
    const std::byte stray[2] = {std::byte{0x41}, std::byte{0}};
    DatagramHeader parsed;
    CHECK(get_datagram_header(stray, 2, parsed) == kInvalid);
}

TEST_CASE("wire: control messages arrive whole however the bytes are cut") {
    std::vector<std::byte> bytes;
    append_hello(bytes, Hello{0xABCDEF0123456789ull, 4096});
    const std::array<ProgressEntry, 4> entries{ProgressEntry{10, 1100, false, false}, ProgressEntry{10, 400, true, false}, ProgressEntry{7, 0, false, true},
                                               ProgressEntry{1ull << 35, 1ull << 40, true, false}};
    append_progress(bytes, entries);
    Resume resume;
    resume.epoch = 0x1111222233334444ull;
    resume.events_last = 99;
    resume.open = {{3, 5000}, {8, 1}};
    resume.done = {{0, 2}, {4095, 1ull << 36}};
    append_resume(bytes, resume);

    Collected collected;
    ControlReader reader;
    for (std::byte byte : bytes) {
        reader.feed(&byte, 1);
        REQUIRE(reader.parse(collected));
    }
    CHECK(reader.buffered() == 0);
    REQUIRE(collected.hellos.size() == 1);
    CHECK(collected.hellos[0].epoch == 0xABCDEF0123456789ull);
    CHECK(collected.hellos[0].channel_slots == 4096);
    REQUIRE(collected.progress_entries.size() == entries.size());
    for (std::size_t i = 0; i < entries.size(); ++i) {
        CHECK(collected.progress_entries[i].id == entries[i].id);
        CHECK(collected.progress_entries[i].bytes == entries[i].bytes);
        CHECK(collected.progress_entries[i].last == entries[i].last);
        CHECK(collected.progress_entries[i].marker == entries[i].marker);
    }
    REQUIRE(collected.resumes.size() == 1);
    CHECK(collected.resumes[0].epoch == resume.epoch);
    CHECK(collected.resumes[0].events_last == 99);
    REQUIRE(collected.resumes[0].open.size() == 2);
    CHECK(collected.resumes[0].open[0].id == 3);
    CHECK(collected.resumes[0].open[0].offset == 5000);
    REQUIRE(collected.resumes[0].done.size() == 2);
    CHECK(collected.resumes[0].done[1].slot == 4095);
    CHECK(collected.resumes[0].done[1].last == (1ull << 36));
}

TEST_CASE("wire: a control stream with an unknown message is refused") {
    ControlReader reader;
    const std::byte unknown[1] = {std::byte{0x7F}};
    reader.feed(unknown, 1);
    Collected collected;
    CHECK_FALSE(reader.parse(collected));
}

TEST_CASE("wire: an oversized control count is refused before anything is allocated") {
    std::vector<std::byte> bytes;
    bytes.push_back(static_cast<std::byte>(ControlKind::Progress));
    std::byte count[8];
    const std::size_t used = put_varint(count, std::uint64_t(1) << 40);
    bytes.insert(bytes.end(), count, count + used);
    ControlReader reader;
    reader.feed(bytes.data(), bytes.size());
    Collected collected;
    CHECK_FALSE(reader.parse(collected));
}

TEST_CASE("wire: a control stream that leaves more than its limit unparsed is refused") {
    ControlReader reader(64);
    std::vector<std::byte> bytes;
    bytes.push_back(static_cast<std::byte>(ControlKind::Progress));
    bytes.push_back(std::byte{50});
    CHECK(reader.feed(bytes.data(), bytes.size()));
    Collected collected;
    CHECK(reader.parse(collected));
    const std::vector<std::byte> filler(63, std::byte{0});
    CHECK_FALSE(reader.feed(filler.data(), filler.size()));
    CHECK(reader.feed(filler.data(), 62));
}

TEST_CASE("wire: progress ids that wrap are read back without signed overflow") {
    std::vector<std::byte> bytes;
    const std::array<ProgressEntry, 3> entries{ProgressEntry{~std::uint64_t(0) - 2, 5, true, false}, ProgressEntry{3, 7, true, false},
                                               ProgressEntry{~std::uint64_t(0), 9, false, false}};
    append_progress(bytes, entries);
    ControlReader reader;
    REQUIRE(reader.feed(bytes.data(), bytes.size()));
    Collected collected;
    REQUIRE(reader.parse(collected));
    REQUIRE(collected.progress_entries.size() == entries.size());
    for (std::size_t i = 0; i < entries.size(); ++i) CHECK(collected.progress_entries[i].id == entries[i].id);
}

TEST_CASE("datagram guard: a record is applied once, and only if it is newer") {
    DatagramGuard guard(64);
    CHECK(guard.accept(TrafficKind::State, 1, 5, 10));
    CHECK_FALSE(guard.accept(TrafficKind::State, 1, 5, 10));
    CHECK_FALSE(guard.accept(TrafficKind::State, 1, 5, 9));
    CHECK(guard.accept(TrafficKind::State, 1, 5, 11));
    CHECK(guard.accept(TrafficKind::State, 1, 6, 3));
    CHECK(guard.accept(TrafficKind::State, 2, 5, 3));
    CHECK(guard.accept(TrafficKind::Stream, 1, 5, 3));
    CHECK_FALSE(guard.accept(TrafficKind::State, 1, 6, 2));
}

TEST_CASE("datagram guard: memory stays bounded and a recent key is remembered") {
    DatagramGuard guard(64);
    CHECK(guard.accept(TrafficKind::State, 1, 1, 1000));
    for (RecordKey key = 100; key < 100 + 10000; ++key) {
        CHECK(guard.accept(TrafficKind::State, 1, key, key));
        CHECK(guard.size() <= 64);
        if (key % 16 == 0) CHECK_FALSE(guard.accept(TrafficKind::State, 1, key, key - 1));
    }
    guard.clear();
    CHECK(guard.size() == 0);
    CHECK(guard.accept(TrafficKind::State, 1, 1, 1));
}
