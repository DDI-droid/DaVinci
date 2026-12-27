#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

#include "davinci/net/buffer.hpp"

namespace dv::net {

using LinkId = std::uint64_t;
using ChannelId = std::uint64_t; // Ordering scope within one traffic kind, with one FIFO for all events of a link.
using RecordKey = std::uint64_t; // Latest-only identity within one channel.
using ChannelWeight = std::uint8_t; // Share among backlogged channels, fixed while the channel holds records.
using RecordId = std::uint64_t; // Per link epoch, increasing along every channel, kept across reconnects.
using LinkEpoch = std::uint64_t; // Names one opening of a link, announced at every connection start and compared only for equality.

enum class TrafficKind : std::uint8_t { State, Event, Stream };
enum class DeliveryRule : std::uint8_t { Ordered, LatestOnly };

// A source replays one record by offset and declares through retained_bytes what it keeps resident.
class RecordSource {
public:
    virtual ~RecordSource() = default;
    virtual std::uint64_t size() const noexcept = 0;
    // For offset < size(), min(size() - offset, max_bytes) bytes of an immutable snapshot, without blocking I/O; or none, and then the record fails.
    virtual BufferHandle read_chunk(std::uint64_t offset, std::size_t max_bytes) const = 0;
    // Bytes kept resident for the record, defaulting to about one window for a streaming source.
    virtual std::uint64_t retained_bytes(std::size_t window) const noexcept { return std::min<std::uint64_t>(size(), window); }
};

using RecordSourceHandle = std::shared_ptr<const RecordSource>;

struct Record {
    TrafficKind traffic = TrafficKind::State;
    DeliveryRule delivery = DeliveryRule::Ordered;
    ChannelId channel = 0;
    RecordKey key = 0;
    ChannelWeight weight = 1; // Must equal the channel's weight while the channel holds other records.
    RecordSourceHandle source;
};

// Fragments of one record share an id and arrive in order, so a Reassembler only appends them.
struct RecordFragment {
    RecordId id = 0;
    TrafficKind traffic = TrafficKind::State;
    DeliveryRule delivery = DeliveryRule::Ordered;
    ChannelId channel = 0;
    RecordKey key = 0;
    std::uint64_t record_offset = 0;
    std::uint64_t record_size = 0;
    BufferHandle payload; // Null for an empty fragment.
    bool first = false; // The fragment starts at offset zero.
    bool last = false; // The fragment ends the record, though a receiver still checks that every byte arrived.
    bool reset = false; // The sender cancelled the record, so discard what was received of it.
    bool standalone = false; // A whole latest-only record that arrived outside any ordered stream, so it touches no channel slot.
    std::uint32_t channel_slot = 0; // The sender's channel table slot, which a receiver keeps one entry for.
};

// Close waits for accepted records, while Abandon cancels them and reports how many.
enum class LinkIntentKind : std::uint8_t { Open, Close, Abandon };

// Endpoint bytes are opaque and borrowed only for the duration of apply.
struct LinkIntent {
    LinkIntentKind kind = LinkIntentKind::Open;
    LinkId link = 0;
    std::span<const std::byte> endpoint;
};

enum class LinkStatusKind : std::uint8_t { Candidate, Up, Down, Error, RecordFailed, Abandoned };
enum class LinkError : std::uint8_t {
    None,
    InvalidIntent,
    UnknownLink,
    EndpointChanged,
    KeyProofFailed,
    SourceFailed,
    Unreachable, // No answer from the endpoint: a blocked network, a wrong address or a peer that is down.
    ProtocolViolation, // The peer broke the wire format or its flow-control credit.
    VersionMismatch // The peer runs another version of the network; its link keeps trying, in case one side is updated.
};

// Candidate carries the opaque peer key, RecordFailed names one record, Abandoned counts the cancelled ones.
struct LinkStatus {
    LinkStatusKind kind = LinkStatusKind::Error;
    LinkId link = 0;
    std::vector<std::byte> peer_key;
    LinkError error = LinkError::None;
    RecordId record = 0;
    TrafficKind traffic = TrafficKind::State;
    ChannelId channel = 0;
    std::uint64_t cancelled_records = 0;
};

// Data lane limits, where each shared total guarantees every link half an equal share.
struct DataLimits {
    std::size_t records_per_link = 0;
    std::size_t records_total = 0;
    std::size_t records_per_channel = 0;
    std::size_t channels_per_kind = 0; // Per data traffic kind, so one kind cannot use up the other's channels.
    std::size_t bytes_per_channel = 0; // Admission charge: the larger of the window and the retained bytes.
    std::size_t bytes_per_link = 0;
    std::size_t bytes_total = 0;
    std::size_t chunks_per_link = 0; // Fragments queued toward the receiver, not yet received.
    std::size_t chunk_bytes_per_link = 0;
    std::size_t chunk_bytes_total = 0;
};

// Event lane limits, for events that have no channels and form one FIFO per link.
struct EventLimits {
    std::size_t records_per_link = 0;
    std::size_t records_total = 0;
    std::size_t bytes_per_link = 0;
    std::size_t bytes_total = 0;
    std::size_t chunks_per_link = 0;
    std::size_t chunk_bytes_per_link = 0;
    std::size_t chunk_bytes_total = 0;
};

struct QueueLimits {
    std::size_t max_links = 0;
    std::size_t max_send_unit_bytes = 0; // The largest chunk one send unit carries, which is one packet in N1.
    std::size_t min_unit_cost = 0; // Least deficit charged per unit, so tiny records cannot starve others.
    std::size_t max_events_per_round = 0; // Event units before one data unit while data waits, also the receive ratio.
    std::size_t max_status_events = 0;
    std::uint64_t hash_seed = 0; // Zero draws a random seed per link.
    DataLimits data;
    EventLimits events;
};

// Most channel slots a sender or a receiver table may have.
inline constexpr std::size_t kMaxChannelSlots = std::size_t(1) << 24;

// Channel slots a sender can use at once, one receiver entry each, which is the stream limit a receiver grants.
inline std::size_t sender_channel_slots(const QueueLimits& limits) { return 2 * limits.data.channels_per_kind; }

enum class LimitProblem : std::uint8_t {
    None,
    Links,
    StatusEvents,
    SendUnit,
    UnitCost,
    EventRound,
    DataRecords,
    DataBytes,
    DataChunks,
    EventRecords,
    EventBytes,
    EventChunks
};

// Rejects limits that would strand accepted records, such as a chunk budget below one send unit.
LimitProblem check_limits(const QueueLimits& limits);
const char* limit_problem_name(LimitProblem problem);

enum class IntentResult : std::uint8_t { Accepted, Backpressured, Rejected };
enum class SendCode : std::uint8_t { Accepted, Backpressured, LinkDown, UnknownLink, InvalidRecord };

// Why a record was refused, from limits only and never from key hashes.
enum class RefusalReason : std::uint8_t {
    None,
    InvalidTraffic,
    InvalidDelivery,
    NoSource,
    ZeroWeight,
    EventLatest,
    MixedBatch,
    TooLarge,
    RecordSlots,
    RecordSlotsTotal,
    ChannelSlots,
    ChannelTable,
    ChannelWeight,
    BytesChannel,
    BytesLink,
    BytesTotal
};

// Accepts the longest prefix that fits, giving record i of it the id first_id + i.
struct SendResult {
    SendCode code = SendCode::Accepted;
    std::size_t accepted_records = 0;
    std::size_t replaced_records = 0;
    RefusalReason reason = RefusalReason::None;
    RecordId first_id = 0;
};

enum class ReceiveCode : std::uint8_t { Data, Empty, BufferTooSmall, LinkDown, UnknownLink };

struct ReceiveResult {
    ReceiveCode code = ReceiveCode::Empty;
    std::size_t fragments = 0;
    std::size_t bytes = 0;
    std::size_t discarded_fragments = 0; // Fragments of replaced or cancelled records, dropped by the stack.
    LinkEpoch epoch = 0; // The sender's epoch from the connection handshake, set whenever fragments are returned.
};

// Implementations never block, and the upper stack serializes calls and polls status on its ECS thread.
class Stack {
public:
    virtual ~Stack() = default;
    // Close and Abandon free the link, and a Close that would drop accepted records returns Backpressured.
    virtual IntentResult apply(const LinkIntent& intent) = 0;
    virtual std::size_t poll_status(std::span<LinkStatus> into) = 0;
    // A batch is all events or all data, so a refused data record never holds back an event.
    virtual SendResult send(LinkId link, std::span<const Record> records) = 0;
    // Events first, at most max_events_per_round in a row while data waits, and what it returns counts as taken.
    virtual ReceiveResult receive(LinkId link, std::span<RecordFragment> into) = 0;
};

} // namespace dv::net
