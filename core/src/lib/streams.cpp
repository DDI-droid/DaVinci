#include "davinci/net/streams.hpp"

namespace dv::streams {

class Flows {};
struct Inbox {};

bool Producer::put(Record) { return false; }
bool Producer::ready() const { return false; }
bool Producer::beginning_wanted() const { return false; }

std::optional<Record> Consumer::next(std::chrono::microseconds) { return std::nullopt; }
std::optional<Record> Consumer::newest(std::chrono::microseconds) { return std::nullopt; }
void Consumer::begin_again() {}

void register_types(World& w) {
    w.type<StreamSource>();
    w.type<StreamSink>();
    w.type<StreamEnd>();
    w.type<StreamState>();
}

Streams::Streams(World& w, net::Links& links) : w_(w), links_(links) { register_types(w_); }
Streams::~Streams() = default;

Producer Streams::producer(Id stream) { return {flows_, stream}; }
Consumer Streams::consumer(Id) { return {flows_, nullptr}; }
uint64_t Streams::copied_bytes() const { return 0; }

} // namespace dv::streams
