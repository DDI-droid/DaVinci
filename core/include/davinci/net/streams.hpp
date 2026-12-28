#pragma once
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

#include "davinci/net/buffer.hpp"
#include "davinci/net/links.hpp"
#include "davinci/world.hpp"

// Streams: endless flows of records, such as a picture or a voice. The world holds the wiring and how it is doing, never a record.
namespace dv {

// On a stream's entity, a child of what produces it, in the tree of the machine its records are made on.
struct StreamSource {
    // Ordered: whoever keeps up gets every record, and one that falls 32 records or 4 MiB behind loses what waits for it and goes on at the next that begins. LatestOnly: a record that isn't on its way yet when a newer one comes is dropped.
    net::DeliveryRule delivery = net::DeliveryRule::Ordered;
    // A relay, whose entity also has a StreamSink: that stream's records go straight on as this one's, neither decoded nor copied.
    uint8_t passes_on = 0;
    uint8_t pad[6] = {};
};

// On each entity that shows a stream: the stream's entity, on another machine or on this one.
struct StreamSink {
    Id stream;
};

// The other machine of a stream's way: on a sink, where its records come from; on a child of the stream's entity, one for each machine they go to. Written by dv.streams on the main node.
struct StreamEnd {
    Id machine;
    // On a sink; an end that is no sink's is a child of its own, made and deleted with it.
    uint8_t receives = 0;
    uint8_t pad[7] = {};
};

// How that way is doing, beside each StreamEnd and on each sink; written by the machine whose tree it is in, twice a second at most.
struct StreamState {
    float records_per_second = 0;
    float bytes_per_second = 0;
    uint64_t dropped = 0;
    uint64_t newest = 0; // The newest record's number.
};

namespace streams {

struct Record {
    // Shared with every consumer, so it is never written again.
    net::BufferHandle bytes;
    // The producer's own clock, such as the step a picture shows; it arrives as it was put.
    uint64_t time = 0;
    // It needs no record before it, so a new consumer can begin with it.
    bool begins = true;
    // Later records need it, so only one that begins can replace it; an encoder's key frame is needed too.
    bool needed = false;
    // Which record of the stream it is, counted by the stream; where numbers are missing, records were dropped.
    uint64_t number = 0;
};

class Flows;
struct Inbox;

// Puts a stream's records, from any thread. A machine's sinks get each record once over the network, and nothing of it runs in a step.
class Producer {
public:
    Producer() = default;
    // False takes nothing: the stream is Ordered and even its fastest consumer has no room yet, so put it again later. With no consumer it takes the record and drops it.
    bool put(Record record);
    // Whether a record put now would go to some consumer at once, and then put takes it; code that makes records on demand waits until then.
    bool ready() const;
    // Whether a consumer waits for a record that begins: a new one, or one that lost records it needed and could take one now. It gets nothing before one.
    bool beginning_wanted() const;

private:
    friend class Streams;
    Producer(std::shared_ptr<Flows> flows, Id stream) : flows_(std::move(flows)), stream_(stream) {}
    std::shared_ptr<Flows> flows_;
    Id stream_;
};

// Takes the records of the stream that a sink names, on any thread, whichever stream that is at the time; the first one begins. Destroying it stops them.
class Consumer {
public:
    Consumer() = default;
    // The oldest record not taken yet, waiting at most that long for one.
    std::optional<Record> next(std::chrono::microseconds wait = {});
    // The same after skipping to the last one that begins, for code that only wants the newest.
    std::optional<Record> newest(std::chrono::microseconds wait = {});
    // Drops what is waiting and asks the producer for a record that begins, for a decoder that lost its way.
    void begin_again();

private:
    friend class Streams;
    Consumer(std::shared_ptr<Flows> flows, std::shared_ptr<Inbox> inbox) : flows_(std::move(flows)), inbox_(std::move(inbox)) {}
    std::shared_ptr<Flows> flows_;
    std::shared_ptr<Inbox> inbox_;
};

// Registers the four components and PictureState, so every machine can wire a stream and say how it shows one.
void register_types(World& w);

// A machine's streams: the system dv.streams matches sinks to sources when the wiring changes, and records then go from thread to thread without it.
class Streams {
public:
    Streams(World& w, net::Links& links);
    ~Streams();
    Streams(const Streams&) = delete;
    Streams& operator=(const Streams&) = delete;

    // Before or after the entity is wired; both stay valid when it is wired differently, and do nothing once this object is gone.
    Producer producer(Id stream);
    Consumer consumer(Id sink);
    // Bytes of records this machine has copied to send them and to put them together, besides the network's own copy into and out of packets.
    uint64_t copied_bytes() const;

private:
    void step();
    void match();
    void wire(Id here);
    void write_states();

    World& w_;
    net::Links& links_;
    std::shared_ptr<Flows> flows_;
    // Set by the system dv.streams.changed: the wiring is looked at in the next step.
    bool changed_ = true;
    // The links it was wired with.
    std::vector<net::LinkId> open_;
    std::chrono::steady_clock::time_point states_at_;
};

} // namespace streams
} // namespace dv

DV_FIELDS(dv::StreamSource, delivery, passes_on, pad)
DV_SPARSE(dv::StreamSource)
DV_FIELDS(dv::StreamSink, stream)
DV_SPARSE(dv::StreamSink)
DV_FIELDS(dv::StreamEnd, machine, receives, pad)
DV_SPARSE(dv::StreamEnd)
DV_FIELDS(dv::StreamState, records_per_second, bytes_per_second, dropped, newest)
DV_SPARSE(dv::StreamState)
