#pragma once

#include "davinci/net/stack.hpp"

namespace dv::net {

// The queue limits every machine's stack runs with, the main node's and an iPad's alike; enough for a main node serving a few dozen machines.
inline QueueLimits default_limits() {
    constexpr std::size_t kMiB = std::size_t(1) << 20;
    QueueLimits q;
    q.max_links = 64;
    q.max_send_unit_bytes = 1100;
    q.min_unit_cost = 256;
    q.max_events_per_round = 4;
    q.max_status_events = 256;
    q.data.records_per_link = 64;
    q.data.records_total = 1024;
    q.data.records_per_channel = 32;
    q.data.channels_per_kind = 64;
    q.data.bytes_per_channel = 4 * kMiB;
    q.data.bytes_per_link = 32 * kMiB;
    q.data.bytes_total = 256 * kMiB;
    q.data.chunks_per_link = 1024;
    q.data.chunk_bytes_per_link = 64 * kMiB;
    q.data.chunk_bytes_total = 512 * kMiB;
    q.events.records_per_link = 4096;
    q.events.records_total = 16384;
    q.events.bytes_per_link = kMiB;
    q.events.bytes_total = 16 * kMiB;
    q.events.chunks_per_link = 1024;
    q.events.chunk_bytes_per_link = 4 * kMiB;
    q.events.chunk_bytes_total = 64 * kMiB;
    return q;
}

} // namespace dv::net
