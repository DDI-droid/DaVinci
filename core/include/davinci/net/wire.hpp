#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <vector>

#include "davinci/net/stack.hpp"

namespace dv::net::wire {

// A parse returns kIncomplete when more bytes are needed and kInvalid when the bytes can never be valid.
inline constexpr std::size_t kIncomplete = 0;
inline constexpr std::size_t kInvalid = std::numeric_limits<std::size_t>::max();
inline constexpr std::uint64_t kMaxVarint = (std::uint64_t(1) << 62) - 1;

std::size_t varint_size(std::uint64_t value);
std::size_t put_varint(std::byte* out, std::uint64_t value);
std::size_t get_varint(const std::byte* in, std::size_t size, std::uint64_t& value);

// The first bytes of every stream a link opens: control streams carry only the kind, the others also the sender's epoch, and a record's stream its channel slot and place.
enum class StreamKind : std::uint8_t { Control = 1, Events = 2, Channel = 3 };

struct Preface {
    StreamKind kind = StreamKind::Control;
    LinkEpoch epoch = 0;
    std::uint32_t slot = 0; // The sender's channel slot, for channel streams.
    std::uint64_t seq = 0; // The record's place among its channel's streams on this connection.
};

inline constexpr std::uint64_t kMaxStreamSeq = std::uint64_t(1) << 40;
inline constexpr std::size_t kMaxPreface = 1 + 8 + 4 + 8;
std::size_t put_preface(std::byte* out, const Preface& preface);
std::size_t get_preface(const std::byte* in, std::size_t size, Preface& preface);

// One fragment of an event on the events stream; a continued frame carries only its length and takes the rest from the previous frame.
// A record's own stream carries one header, the first frame's without its length, and the record's bytes follow it raw to the stream's end.
struct FrameHeader {
    bool continued = false;
    bool last = false;
    bool reset = false;
    TrafficKind traffic = TrafficKind::State;
    DeliveryRule delivery = DeliveryRule::Ordered;
    RecordId id = 0;
    ChannelId channel = 0;
    RecordKey key = 0;
    ChannelWeight weight = 1; // The channel's weight, on a channel's frames, so the receiver splits its credit as the sender's scheduler splits the link.
    std::uint64_t record_size = 0;
    std::uint64_t record_offset = 0;
    std::uint64_t length = 0;
};

inline constexpr std::size_t kMaxFrameHeader = 2 + 6 * 8;
std::size_t put_frame_header(std::byte* out, const FrameHeader& header);
std::size_t get_frame_header(const std::byte* in, std::size_t size, FrameHeader& header);
std::size_t put_record_header(std::byte* out, const FrameHeader& header);
// The parsed header's length is what is left of the record, and it is the last of it.
std::size_t get_record_header(const std::byte* in, std::size_t size, FrameHeader& header);

// A whole latest-only record in one datagram, whose payload follows the header.
struct DatagramHeader {
    TrafficKind traffic = TrafficKind::State;
    RecordId id = 0;
    ChannelId channel = 0;
    RecordKey key = 0;
};

inline constexpr std::size_t kMaxDatagramHeader = 1 + 3 * 8;
std::size_t put_datagram_header(std::byte* out, const DatagramHeader& header);
std::size_t get_datagram_header(const std::byte* in, std::size_t size, DatagramHeader& header);

enum class ControlKind : std::uint8_t { Hello = 0x10, Progress = 0x11, Resume = 0x12 };

struct Hello {
    LinkEpoch epoch = 0;
    std::uint64_t channel_slots = 0; // The sender's channel table size, which the receiver must have streams for.
};

// What the receiving upper stack took of one record: bytes handed up, whether that finished it, or the reset it took.
struct ProgressEntry {
    RecordId id = 0;
    std::uint64_t bytes = 0;
    bool last = false;
    bool marker = false;
};

struct OpenRecord {
    RecordId id = 0;
    std::uint64_t offset = 0;
};

struct DoneSlot {
    std::uint32_t slot = 0;
    RecordId last = 0;
};

// The receiver's account after a connection loss, echoing the sender's epoch.
struct Resume {
    LinkEpoch epoch = 0;
    RecordId events_last = 0;
    std::vector<OpenRecord> open;
    std::vector<DoneSlot> done;
};

void append_hello(std::vector<std::byte>& out, const Hello& hello);
void append_progress(std::vector<std::byte>& out, std::span<const ProgressEntry> entries);
void append_resume(std::vector<std::byte>& out, const Resume& resume);

class ControlHandler {
public:
    virtual ~ControlHandler() = default;
    virtual void hello(const Hello& hello) = 0;
    virtual void progress(const ProgressEntry& entry) = 0;
    virtual void resume(const Resume& resume) = 0;
};

// Collects the bytes of one control stream and hands over each complete message.
class ControlReader {
public:
    static constexpr std::size_t kDefaultLimit = std::size_t(1) << 20;

    explicit ControlReader(std::size_t limit = kDefaultLimit) : limit_(limit) {}

    // False when the peer left more than the limit unparsed, after which the stream must be dropped.
    bool feed(const std::byte* bytes, std::size_t size) {
        if (size > limit_ || buffered() > limit_ - size) return false;
        buffer_.insert(buffer_.end(), bytes, bytes + size);
        return true;
    }
    // False when the stream held bytes that are not a message, after which the stream must be dropped.
    bool parse(ControlHandler& handler);
    std::size_t buffered() const { return buffer_.size() - position_; }

private:
    std::size_t limit_;
    std::vector<std::byte> buffer_;
    std::size_t position_ = 0;
};

} // namespace dv::net::wire
