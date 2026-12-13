#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "davinci/net/buffer.hpp"

namespace dv::net {

using LinkId = std::uint64_t;
using ChannelId = std::uint64_t; // Opaque ordering scope, distinct within each traffic kind.
using RecordKey = std::uint64_t;
using RecordId = std::uint64_t;

enum class TrafficKind : std::uint8_t { State, Event, Stream };
enum class TrafficPriority : std::uint8_t { Events = 0, StateAndStreams = 1 };
enum class DeliveryRule : std::uint8_t { Ordered, LatestOnly };

constexpr TrafficPriority priority(TrafficKind traffic) {
    switch (traffic) {
    case TrafficKind::Event: return TrafficPriority::Events;
    case TrafficKind::State:
    case TrafficKind::Stream: return TrafficPriority::StateAndStreams;
    }
    return TrafficPriority::StateAndStreams;
}

// Payloads use immutable shared storage; copying a record copies only the handle.
struct Record {
    TrafficKind traffic = TrafficKind::State;
    DeliveryRule delivery = DeliveryRule::Ordered;
    ChannelId channel = 0;
    RecordKey key = 0;
    BufferSlice payload;
};

// A receive fragment is transport framing; id associates fragments, and first/last delimit the logical record.
struct RecordFragment {
    RecordId id = 0;
    TrafficKind traffic = TrafficKind::State;
    DeliveryRule delivery = DeliveryRule::Ordered;
    ChannelId channel = 0;
    RecordKey key = 0;
    std::size_t record_offset = 0;
    std::size_t record_size = 0;
    BufferSlice payload;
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

// max_links and max_status_events bound the stack; record, batch and fragment limits apply per link or call.
struct QueueLimits {
    std::size_t max_links = 0;
    std::size_t max_records = 0;
    std::size_t max_batch_records = 0;
    std::size_t max_in_flight_bytes = 0;
    std::size_t max_status_events = 0;
};

enum class IntentResult : std::uint8_t { Accepted, Backpressured, Rejected };
enum class SendCode : std::uint8_t { Accepted, Backpressured, LinkDown, UnknownLink, InvalidRecord };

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
};

// Implementations are non-blocking; the upper stack serializes calls and polls status on its ECS thread.
class Stack {
public:
    virtual ~Stack() = default;
    // A close that cannot preserve accepted records returns Backpressured and remains unapplied.
    virtual IntentResult apply(const LinkIntent& intent) = 0;
    virtual std::size_t poll_status(std::span<LinkStatus> into) = 0;
    // A non-Accepted result accepts none; ordered records keep per-kind/channel order and latest-only replaces matching unsent records.
    // A partial latest-only record finishes and is never replaced after its first fragment.
    virtual SendResult send(LinkId link, std::span<const Record> records) = 0;
    // Receive exposes fragments as shared slices and never copies payload bytes.
    virtual ReceiveResult receive(LinkId link, std::span<RecordFragment> into) = 0;
};

} // namespace dv::net
