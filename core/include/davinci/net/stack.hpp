#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

#include "davinci/net/buffer.hpp"

namespace dv::net {

using LinkId = std::uint64_t;
using ChannelId = std::uint64_t; // Ordering scope, distinct within each traffic kind.
using RecordKey = std::uint64_t; // Latest-only identity within one channel.
using ChannelWeight = std::uint8_t; // Weighted share of a data channel; nonzero.
using RecordId = std::uint64_t; // Assigned per link by the stack, monotonic, kept across reconnects.
using TransferAttempt = std::uint64_t; // Counts link attempts; a newer attempt restarts records from offset zero.

enum class TrafficKind : std::uint8_t { State, Event, Stream };
enum class DeliveryRule : std::uint8_t { Ordered, LatestOnly };

// A source replays one record by offset and holds no more than its own reads need.
class RecordSource {
public:
    virtual ~RecordSource() = default;
    virtual std::uint64_t size() const noexcept = 0;
    // For offset below size(), returns exactly min(size() - offset, max_bytes) bytes, identical on every read.
    virtual BufferHandle read_chunk(std::uint64_t offset, std::size_t max_bytes) const = 0;
};

using RecordSourceHandle = std::shared_ptr<const RecordSource>;

struct Record {
    TrafficKind traffic = TrafficKind::State;
    DeliveryRule delivery = DeliveryRule::Ordered;
    ChannelId channel = 0;
    RecordKey key = 0;
    ChannelWeight weight = 1; // The newest admitted record on a data channel sets its weight.
    RecordSourceHandle source;
};

// Fragments of one record share id and attempt; a receiver restarts a record on a newer attempt or id.
struct RecordFragment {
    RecordId id = 0;
    TransferAttempt attempt = 0;
    TrafficKind traffic = TrafficKind::State;
    DeliveryRule delivery = DeliveryRule::Ordered;
    ChannelId channel = 0;
    RecordKey key = 0;
    std::uint64_t record_offset = 0;
    std::uint64_t record_size = 0;
    BufferHandle payload; // Null for an empty record.
    bool first = false;
    bool last = false;
};

enum class LinkIntentKind : std::uint8_t { Open, Close };

// Endpoint bytes are opaque and borrowed only for the duration of apply.
struct LinkIntent {
    LinkIntentKind kind = LinkIntentKind::Open;
    LinkId link = 0;
    std::span<const std::byte> endpoint;
};

enum class LinkStatusKind : std::uint8_t { Candidate, Up, Down, Error };
enum class LinkError : std::uint8_t { None, InvalidIntent, UnknownLink, EndpointChanged, KeyProofFailed, TransportFailure };

// Candidate carries an opaque proved peer key; other status kinds leave it empty.
struct LinkStatus {
    LinkStatusKind kind = LinkStatusKind::Error;
    LinkId link = 0;
    std::vector<std::byte> peer_key;
    LinkError error = LinkError::None;
};

// Each accepted record is charged its window, min(size, max_send_unit_bytes), per channel, per link and in total.
struct DataLimits {
    std::size_t max_records_per_link = 0;
    std::size_t max_channels_per_link = 0;
    std::size_t max_record_bytes_per_channel = 0;
    std::size_t max_record_bytes_per_link = 0;
    std::size_t max_record_bytes_total = 0;
    std::size_t max_chunks_per_link = 0; // Fragments queued toward the receiver, not yet received.
    std::size_t max_chunk_bytes_per_link = 0;
    std::size_t max_chunk_bytes_total = 0;
};

// Events have no channels: they are charged per link and in total, in their own reserve.
struct EventLimits {
    std::size_t max_records_per_link = 0;
    std::size_t max_record_bytes_per_link = 0;
    std::size_t max_record_bytes_total = 0;
    std::size_t max_chunks_per_link = 0;
    std::size_t max_chunk_bytes_per_link = 0;
    std::size_t max_chunk_bytes_total = 0;
};

struct QueueLimits {
    std::size_t max_links = 0;
    std::size_t max_send_unit_bytes = 0; // One send unit is at most one packet; events are checked before each unit.
    std::size_t max_events_per_round = 0; // Event units allowed before one data unit is sent when data waits.
    std::size_t max_status_events = 0;
    DataLimits data;
    EventLimits events;
};

enum class IntentResult : std::uint8_t { Accepted, Backpressured, Rejected };
enum class SendCode : std::uint8_t { Accepted, Backpressured, LinkDown, UnknownLink, InvalidRecord };

// Accepts the longest prefix of records that fits; the records after accepted_records stay with the caller.
struct SendResult {
    SendCode code = SendCode::Accepted;
    std::size_t accepted_records = 0;
    std::size_t replaced_records = 0;
};

enum class ReceiveCode : std::uint8_t { Data, Empty, BufferTooSmall, LinkDown, UnknownLink };

struct ReceiveResult {
    ReceiveCode code = ReceiveCode::Empty;
    std::size_t fragments = 0;
    std::size_t bytes = 0;
    std::size_t discarded_fragments = 0; // Fragments of replaced or restarted records, dropped by the stack.
};

// Implementations are non-blocking; the upper stack serializes calls and polls status on its ECS thread.
class Stack {
public:
    virtual ~Stack() = default;
    // A close that cannot preserve accepted records returns Backpressured and remains unapplied.
    virtual IntentResult apply(const LinkIntent& intent) = 0;
    virtual std::size_t poll_status(std::span<LinkStatus> into) = 0;
    virtual SendResult send(LinkId link, std::span<const Record> records) = 0;
    // Receive returns event fragments before data fragments; replaced or restarted fragments are never returned.
    virtual ReceiveResult receive(LinkId link, std::span<RecordFragment> into) = 0;
};

} // namespace dv::net
