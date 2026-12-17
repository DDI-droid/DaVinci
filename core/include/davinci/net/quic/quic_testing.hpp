#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "davinci/net/quic/quic_stack.hpp"

namespace dv::net {

// What one link's transport and credit did, for the queue measurements; kept only with QuicConfig::probe, except the settings, read when a connection comes up. Times are cumulative microseconds.
struct QuicProbe {
    std::uint64_t at_us = 0; // When the network thread last planned the link, in picoquic's clock.
    std::uint64_t in_transit = 0;
    std::uint64_t cwin = 0;
    std::uint64_t pacing_rate = 0; // Bytes per second.
    std::uint64_t rtt_us = 0;
    std::uint64_t cc_state = 0; // The congestion controller's own state word; for BBR the low byte is its state.
    std::uint64_t cc_bw = 0;
    std::uint64_t stream_sent = 0; // The channel stream that sent the most: picoquic's sent offset and the peer's limit for it.
    std::uint64_t stream_limit = 0;
    std::uint64_t stream_headroom_min = 0; // The least headroom that stream had since the last read.
    std::uint64_t connection_sent = 0;
    std::uint64_t connection_limit = 0;
    std::uint64_t credit_us = 0; // Data waiting and the window open, held by the stream's credit.
    std::uint64_t connection_credit_us = 0;
    std::uint64_t cwin_us = 0; // Data waiting, the congestion window full.
    std::uint64_t open_us = 0; // Data waiting, neither credit nor the window holding it: pacing, or the loop.
    std::uint64_t idle_us = 0; // No data waiting.
    std::uint64_t stalled_us = 0; // A channel stream set aside for want of credit, whatever else held.
    std::uint64_t acks = 0; // ACK frames that acknowledged new packets, as the congestion controller heard them.
    std::uint64_t acks_app_limited = 0;
    std::uint64_t acked_bytes = 0;
    std::uint64_t packets_sent = 0;
    std::uint64_t packets_received = 0;
    std::uint64_t trains = 0;
    std::uint64_t trains_short = 0;
    std::uint64_t trains_cwin = 0;
    std::uint64_t trains_pacing = 0;
    std::uint64_t trains_other = 0;
    std::uint64_t ack_gap = 0; // How often this side acknowledges: packets and microseconds, as picoquic set them.
    std::uint64_t ack_delay_us = 0;
    bool ack_frequency = false;
    std::uint64_t rx_received = 0; // The channel stream that received the most, on this side as receiver.
    std::uint64_t rx_consumed = 0;
    std::uint64_t rx_granted = 0;
    std::uint64_t rx_window = 0;
    bool rx_sharing = false;
    std::string congestion; // The settings the connection runs with, as picoquic holds them.
    std::string congestion_options;
    std::uint64_t max_ack_delay_us = 0;
    std::uint64_t peer_max_ack_delay_us = 0;
    std::uint64_t max_streams_uni = 0;
    bool reset_stream_at = false;
    bool pmtud_required = false;
    bool packet_train_mode = false;
    std::uint64_t datagram_priority = 0;
    std::uint64_t grants = 0; // Credit raises on channel streams, and the window doublings by their two rules.
    std::uint64_t doublings_held = 0;
    std::uint64_t doublings_quick = 0;
};

// When the receiving network thread took one event from picoquic, on the clock of std::chrono::steady_clock.
struct EventStamp {
    RecordId id = 0;
    std::uint64_t taken_ns = 0;
};

// The network thread's longest pass between two waits, when it ended, and how many passes took 5 ms or more.
struct LoopBusy {
    std::uint64_t longest_ns = 0;
    std::uint64_t ended_ns = 0;
    std::uint64_t over_5ms = 0;
};

// What tests and benchmarks do to a running stack that production code never does.
struct QuicStackTesting {
    // Closes the link's connection from this side as a lost network would; the dialing side reconnects and both resume.
    static bool break_connection(QuicStack& stack, LinkId link);
    // Makes the next control message this side sends carry a resume that names another session's epoch, as a late message from an old connection would.
    static bool send_stale_resume(QuicStack& stack, LinkId link);
    // The link's probe as of now; reading starts the headroom minimum over.
    static std::optional<QuicProbe> probe(QuicStack& stack, LinkId link);
    // With QuicConfig::stamp_events: the link's events as the network thread took them, handed over once, and the loop's longest busy pass.
    static std::vector<EventStamp> stamps(QuicStack& stack, LinkId link);
    static LoopBusy loop_busy(QuicStack& stack);
};

} // namespace dv::net
