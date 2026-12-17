#include "davinci/net/wire.hpp"

#include <picoquic_utils.h>

#include <cstring>

#include "davinci/base.hpp"

namespace dv::net::wire {

namespace {

constexpr std::uint8_t kContinued = 0x01;
constexpr std::uint8_t kLast = 0x02;
constexpr std::uint8_t kReset = 0x04;
constexpr std::uint8_t kHasOffset = 0x08;
constexpr std::uint8_t kTrafficShift = 4;
constexpr std::uint8_t kTrafficMask = 0x30;
constexpr std::uint8_t kLatest = 0x40;
constexpr std::uint8_t kWide = 0x80;
constexpr std::uint8_t kDatagramMark = 0xA0;
constexpr std::uint8_t kDatagramWide = 0x08;
constexpr std::uint8_t kDatagramTraffic = 0x03;
constexpr std::uint8_t kDatagramMarkMask = 0xF4;
constexpr std::uint64_t kMaxEntries = std::uint64_t(1) << 24;

void put_le64(std::byte* out, std::uint64_t value) {
    for (int i = 0; i < 8; ++i) out[i] = static_cast<std::byte>((value >> (8 * i)) & 0xFF);
}

std::uint64_t get_le64(const std::byte* in) {
    std::uint64_t value = 0;
    for (int i = 0; i < 8; ++i) value |= std::uint64_t(static_cast<std::uint8_t>(in[i])) << (8 * i);
    return value;
}

// Reads forward and records, instead of failing at once, that the bytes ran out.
struct Cursor {
    const std::byte* data = nullptr;
    std::size_t size = 0;
    std::size_t position = 0;
    bool incomplete = false;

    std::uint8_t u8() {
        if (position >= size) {
            incomplete = true;
            return 0;
        }
        return static_cast<std::uint8_t>(data[position++]);
    }

    std::uint64_t le64() {
        if (size - position < 8) {
            incomplete = true;
            position = size;
            return 0;
        }
        const std::uint64_t value = get_le64(data + position);
        position += 8;
        return value;
    }

    std::uint64_t varint() {
        std::uint64_t value = 0;
        const std::size_t used = get_varint(data + position, size - position, value);
        if (used == kIncomplete) {
            incomplete = true;
            position = size;
            return 0;
        }
        position += used;
        return value;
    }
};

std::uint64_t zigzag(std::int64_t value) { return (static_cast<std::uint64_t>(value) << 1) ^ static_cast<std::uint64_t>(value >> 63); }

std::int64_t unzigzag(std::uint64_t value) { return static_cast<std::int64_t>(value >> 1) ^ -static_cast<std::int64_t>(value & 1); }

void append_varint(std::vector<std::byte>& out, std::uint64_t value) {
    std::byte buffer[8];
    out.insert(out.end(), buffer, buffer + put_varint(buffer, value));
}

void append_le64(std::vector<std::byte>& out, std::uint64_t value) {
    std::byte buffer[8];
    put_le64(buffer, value);
    out.insert(out.end(), buffer, buffer + 8);
}

} // namespace

std::size_t varint_size(std::uint64_t value) { return picoquic_frames_varint_encode_length(value); }

std::size_t put_varint(std::byte* out, std::uint64_t value) {
    auto* begin = reinterpret_cast<std::uint8_t*>(out);
    const std::uint8_t* end = picoquic_frames_varint_encode(begin, begin + 8, value);
    DV_CHECK(end != nullptr, "a value past the largest variable-length integer reached the wire");
    return static_cast<std::size_t>(end - begin);
}

std::size_t get_varint(const std::byte* in, std::size_t size, std::uint64_t& value) {
    const auto* begin = reinterpret_cast<const std::uint8_t*>(in);
    const std::uint8_t* end = picoquic_frames_varint_decode(begin, begin + size, &value);
    return end == nullptr ? kIncomplete : static_cast<std::size_t>(end - begin);
}

std::size_t put_preface(std::byte* out, const Preface& preface) {
    out[0] = static_cast<std::byte>(preface.kind);
    if (preface.kind == StreamKind::Control) return 1;
    put_le64(out + 1, preface.epoch);
    if (preface.kind == StreamKind::Events) return 9;
    const std::size_t slot = put_varint(out + 9, preface.slot);
    return 9 + slot + put_varint(out + 9 + slot, preface.seq);
}

std::size_t get_preface(const std::byte* in, std::size_t size, Preface& preface) {
    if (size == 0) return kIncomplete;
    const std::uint8_t kind = static_cast<std::uint8_t>(in[0]);
    if (kind < 1 || kind > 3) return kInvalid;
    preface.kind = static_cast<StreamKind>(kind);
    if (preface.kind == StreamKind::Control) return 1;
    if (size < 9) return kIncomplete;
    preface.epoch = get_le64(in + 1);
    preface.slot = 0;
    preface.seq = 0;
    if (preface.kind == StreamKind::Events) return 9;
    std::uint64_t slot = 0;
    const std::size_t used = get_varint(in + 9, size - 9, slot);
    if (used == kIncomplete) return kIncomplete;
    if (slot >= kMaxChannelSlots) return kInvalid;
    std::uint64_t seq = 0;
    const std::size_t seq_used = get_varint(in + 9 + used, size - 9 - used, seq);
    if (seq_used == kIncomplete) return kIncomplete;
    if (seq >= kMaxStreamSeq) return kInvalid;
    preface.slot = static_cast<std::uint32_t>(slot);
    preface.seq = seq;
    return 9 + used + seq_used;
}

namespace {

// The flags byte and the fields that name a record, which an event's first frame and a record stream's one header share.
std::byte* put_record_fields(std::byte* p, const FrameHeader& header, std::uint8_t flags) {
    const bool wide = header.channel > kMaxVarint || header.key > kMaxVarint;
    if (header.record_offset != 0) flags |= kHasOffset;
    flags |= static_cast<std::uint8_t>(static_cast<std::uint8_t>(header.traffic) << kTrafficShift);
    if (header.delivery == DeliveryRule::LatestOnly) flags |= kLatest;
    if (wide) flags |= kWide;
    *p++ = static_cast<std::byte>(flags);
    p += put_varint(p, header.id);
    if (wide) {
        put_le64(p, header.channel);
        p += 8;
        if (header.delivery == DeliveryRule::LatestOnly) {
            put_le64(p, header.key);
            p += 8;
        }
    } else {
        p += put_varint(p, header.channel);
        if (header.delivery == DeliveryRule::LatestOnly) p += put_varint(p, header.key);
    }
    if (header.traffic != TrafficKind::Event) *p++ = static_cast<std::byte>(header.weight);
    p += put_varint(p, header.record_size);
    if (header.record_offset != 0) p += put_varint(p, header.record_offset);
    return p;
}

// False when the fields can never be valid.
bool get_record_fields(Cursor& cursor, std::uint8_t flags, FrameHeader& header) {
    const std::uint8_t traffic = static_cast<std::uint8_t>((flags & kTrafficMask) >> kTrafficShift);
    if (traffic > 2) return false;
    header.traffic = static_cast<TrafficKind>(traffic);
    header.delivery = (flags & kLatest) ? DeliveryRule::LatestOnly : DeliveryRule::Ordered;
    header.id = cursor.varint();
    if (flags & kWide) {
        header.channel = cursor.le64();
        if (header.delivery == DeliveryRule::LatestOnly) header.key = cursor.le64();
    } else {
        header.channel = cursor.varint();
        if (header.delivery == DeliveryRule::LatestOnly) header.key = cursor.varint();
    }
    if (header.traffic != TrafficKind::Event) {
        header.weight = cursor.u8();
        if (!cursor.incomplete && header.weight == 0) return false;
    }
    header.record_size = cursor.varint();
    if (flags & kHasOffset) {
        header.record_offset = cursor.varint();
        if (!cursor.incomplete && header.record_offset == 0) return false;
    }
    return true;
}

} // namespace

std::size_t put_frame_header(std::byte* out, const FrameHeader& header) {
    const std::uint8_t flags = (header.last ? kLast : 0) | (header.reset ? kReset : 0);
    std::byte* p = out;
    if (header.continued) *p++ = static_cast<std::byte>(flags | kContinued);
    else p = put_record_fields(p, header, flags);
    p += put_varint(p, header.length);
    return static_cast<std::size_t>(p - out);
}

std::size_t get_frame_header(const std::byte* in, std::size_t size, FrameHeader& header) {
    if (size == 0) return kIncomplete;
    const std::uint8_t flags = static_cast<std::uint8_t>(in[0]);
    header = FrameHeader{};
    header.continued = (flags & kContinued) != 0;
    header.last = (flags & kLast) != 0;
    header.reset = (flags & kReset) != 0;
    Cursor cursor{in, size, 1, false};
    if (header.continued) {
        if (flags & ~(kContinued | kLast | kReset)) return kInvalid;
    } else if (!get_record_fields(cursor, flags, header)) {
        return kInvalid;
    }
    header.length = cursor.varint();
    return cursor.incomplete ? kIncomplete : cursor.position;
}

std::size_t put_record_header(std::byte* out, const FrameHeader& header) {
    return static_cast<std::size_t>(put_record_fields(out, header, header.reset ? kReset : 0) - out);
}

std::size_t get_record_header(const std::byte* in, std::size_t size, FrameHeader& header) {
    if (size == 0) return kIncomplete;
    const std::uint8_t flags = static_cast<std::uint8_t>(in[0]);
    if (flags & (kContinued | kLast)) return kInvalid;
    header = FrameHeader{};
    header.reset = (flags & kReset) != 0;
    header.last = true;
    Cursor cursor{in, size, 1, false};
    if (!get_record_fields(cursor, flags, header)) return kInvalid;
    if (cursor.incomplete) return kIncomplete;
    if (header.record_offset > header.record_size) return kInvalid;
    header.length = header.reset ? 0 : header.record_size - header.record_offset;
    return cursor.position;
}

std::size_t put_datagram_header(std::byte* out, const DatagramHeader& header) {
    const bool wide = header.channel > kMaxVarint || header.key > kMaxVarint;
    std::byte* p = out;
    *p++ = static_cast<std::byte>(kDatagramMark | static_cast<std::uint8_t>(header.traffic) | (wide ? kDatagramWide : 0));
    p += put_varint(p, header.id);
    if (wide) {
        put_le64(p, header.channel);
        put_le64(p + 8, header.key);
        p += 16;
    } else {
        p += put_varint(p, header.channel);
        p += put_varint(p, header.key);
    }
    return static_cast<std::size_t>(p - out);
}

std::size_t get_datagram_header(const std::byte* in, std::size_t size, DatagramHeader& header) {
    if (size == 0) return kIncomplete;
    const std::uint8_t flags = static_cast<std::uint8_t>(in[0]);
    if ((flags & kDatagramMarkMask) != kDatagramMark || (flags & kDatagramTraffic) > 2) return kInvalid;
    header = DatagramHeader{};
    header.traffic = static_cast<TrafficKind>(flags & kDatagramTraffic);
    Cursor cursor{in, size, 1, false};
    header.id = cursor.varint();
    if (flags & kDatagramWide) {
        header.channel = cursor.le64();
        header.key = cursor.le64();
    } else {
        header.channel = cursor.varint();
        header.key = cursor.varint();
    }
    return cursor.incomplete ? kIncomplete : cursor.position;
}

void append_hello(std::vector<std::byte>& out, const Hello& hello) {
    out.push_back(static_cast<std::byte>(ControlKind::Hello));
    append_le64(out, hello.epoch);
    append_varint(out, hello.channel_slots);
}

void append_progress(std::vector<std::byte>& out, std::span<const ProgressEntry> entries) {
    out.push_back(static_cast<std::byte>(ControlKind::Progress));
    append_varint(out, entries.size());
    RecordId previous = 0;
    for (const ProgressEntry& entry : entries) {
        append_varint(out, zigzag(static_cast<std::int64_t>(entry.id - previous)));
        append_varint(out, (entry.bytes << 2) | (entry.last ? 2 : 0) | (entry.marker ? 1 : 0));
        previous = entry.id;
    }
}

void append_resume(std::vector<std::byte>& out, const Resume& resume) {
    out.push_back(static_cast<std::byte>(ControlKind::Resume));
    append_le64(out, resume.epoch);
    append_varint(out, resume.events_last);
    append_varint(out, resume.open.size());
    append_varint(out, resume.done.size());
    for (const OpenRecord& open : resume.open) {
        append_varint(out, open.id);
        append_varint(out, open.offset);
    }
    for (const DoneSlot& done : resume.done) {
        append_varint(out, done.slot);
        append_varint(out, done.last);
    }
}

bool ControlReader::parse(ControlHandler& handler) {
    while (position_ < buffer_.size()) {
        Cursor cursor{buffer_.data() + position_, buffer_.size() - position_, 0, false};
        const std::uint8_t kind = cursor.u8();
        if (kind == static_cast<std::uint8_t>(ControlKind::Hello)) {
            Hello hello;
            hello.epoch = cursor.le64();
            hello.channel_slots = cursor.varint();
            if (cursor.incomplete) break;
            handler.hello(hello);
        } else if (kind == static_cast<std::uint8_t>(ControlKind::Progress)) {
            const std::uint64_t count = cursor.varint();
            if (!cursor.incomplete && count > kMaxEntries) return false;
            std::vector<ProgressEntry> entries;
            RecordId previous = 0;
            for (std::uint64_t i = 0; i < count && !cursor.incomplete; ++i) {
                ProgressEntry entry;
                entry.id = previous + static_cast<RecordId>(unzigzag(cursor.varint()));
                const std::uint64_t tail = cursor.varint();
                entry.bytes = tail >> 2;
                entry.last = (tail & 2) != 0;
                entry.marker = (tail & 1) != 0;
                previous = entry.id;
                entries.push_back(entry);
            }
            if (cursor.incomplete) break;
            for (const ProgressEntry& entry : entries) handler.progress(entry);
        } else if (kind == static_cast<std::uint8_t>(ControlKind::Resume)) {
            Resume resume;
            resume.epoch = cursor.le64();
            resume.events_last = cursor.varint();
            const std::uint64_t opens = cursor.varint();
            const std::uint64_t dones = cursor.varint();
            if (!cursor.incomplete && (opens > kMaxEntries || dones > kMaxEntries)) return false;
            for (std::uint64_t i = 0; i < opens && !cursor.incomplete; ++i) {
                OpenRecord open;
                open.id = cursor.varint();
                open.offset = cursor.varint();
                resume.open.push_back(open);
            }
            for (std::uint64_t i = 0; i < dones && !cursor.incomplete; ++i) {
                DoneSlot done;
                const std::uint64_t slot = cursor.varint();
                done.last = cursor.varint();
                if (!cursor.incomplete && slot >= kMaxChannelSlots) return false;
                done.slot = static_cast<std::uint32_t>(slot);
                resume.done.push_back(done);
            }
            if (cursor.incomplete) break;
            handler.resume(resume);
        } else {
            return false;
        }
        position_ += cursor.position;
    }
    if (position_ == buffer_.size()) {
        buffer_.clear();
        position_ = 0;
    } else if (position_ > 4096 && position_ * 2 > buffer_.size()) {
        buffer_.erase(buffer_.begin(), buffer_.begin() + static_cast<std::ptrdiff_t>(position_));
        position_ = 0;
    }
    return true;
}

} // namespace dv::net::wire
