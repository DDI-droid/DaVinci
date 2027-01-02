#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "davinci/net/stack.hpp"

namespace dv::net {

class StreamCarrier;

enum class CongestionControl : std::uint8_t { Bbr, Cubic, C4 };

// The SHA-256 of a peer's public key as lowercase hex, which is what an endpoint's "#" pin carries.
std::string key_fingerprint(std::span<const std::byte> key);

// The version of DaVinci's network, offered in every handshake as the ALPN "davinci/<version>"; machines on different versions do not connect.
inline constexpr std::uint32_t kNetworkVersion = 12;

// The DaVinci commit this build was made from, in hex, or "unknown".
const char* build_commit();

// This machine's key and certificate as PEM files, which is what the TLS library loads; the certificate is only a carrier for the key.
struct QuicIdentity {
    std::string certificate_file;
    std::string key_file;
};

// Called on the stack's key thread with the peer's public key (a DER SubjectPublicKeyInfo); false refuses the connection. A handshake waits for it at most a few milliseconds: a later answer is kept for the peer's next attempt, which the dialer makes by itself.
using PeerKeyHook = std::function<bool(std::span<const std::byte> peer_public_key)>;

// Called on the network thread with each packet that is not QUIC but arrived on its socket, such as a STUN reply or a hole-punching probe.
using ProbeHook = std::function<void(const std::string& from, std::span<const std::byte> packet)>;

// Turns a host name into numeric addresses, in the order to try them; called on a thread of its own, never the network loop.
using HostResolver = std::function<std::vector<std::string>(const std::string& host)>;

struct PortMappingConfig {
    bool enabled = false;
    std::string gateway; // The router's address, or empty to read the default route.
    std::uint16_t gateway_port = 5351; // PCP and NAT-PMP's port.
    std::uint32_t lifetime_seconds = 600; // A router that restarted has the port again within half of it.
    bool upnp = true; // Ask an Internet Gateway Device found by discovery, when the router speaks neither PCP nor NAT-PMP.
    std::string upnp_root_url; // The device description of a router known to speak UPnP, which is asked first and without discovery.
};

struct QuicConfig {
    QueueLimits limits;
    QuicIdentity identity;
    PeerKeyHook accept_peer;
    ProbeHook on_probe_packet;
    std::vector<std::string> listen; // "ip:port" or "[ip6]:port"; empty means this machine only dials out.
    CongestionControl congestion = CongestionControl::Bbr;
    std::uint8_t bypass_priority_limit = 0; // Streams of a priority under this skip picoquic's congestion window and pacer (its experimental bypass); zero is off.
    bool probe = false; // Bench only: keeps the transport's and the credit's counters for QuicStackTesting::probe.
    bool stamp_events = false; // Bench only: keeps when the network thread took each event from picoquic, and its longest busy pass, for QuicStackTesting::stamps.
    std::size_t first_window_bytes = 0; // Bench only: every channel stream's first credit window; zero leaves it to the stack.
    bool packet_train_mode = true; // Bench only when false: picoquic paces packet by packet instead of in trains.
    std::string congestion_options; // Bench only: picoquic's option letters for the congestion control; empty gives BBR "R", its quick re-probing off (D3).
    std::uint8_t events_dscp = 0; // Unmarked by default (D2 off); 46 marks Expedited Forwarding on the packets of a connection that has an event staged.
    std::uint8_t data_dscp = 0;
    std::size_t socket_buffer_bytes = 32u << 20; // Each socket's receive and send buffer; less granted gives one warning.
    std::size_t stream_window_bytes = 64u << 20; // The most credit one channel's stream is given; it grows toward this with the path's bandwidth-delay product.
    std::size_t connection_window_bytes = 128u << 20;
    std::uint32_t handshake_timeout_ms = 5000;
    std::uint32_t idle_timeout_ms = 30000;
    std::uint32_t reconnect_min_ms = 250;
    std::uint32_t reconnect_max_ms = 5000;
    std::uint32_t max_train_packets = 32;
    bool gso = true;
    bool gro = true;
    bool epoll_pwait2 = true; // False times the loop's waits through a timer descriptor, as on a kernel without epoll_pwait2 (Linux; Apple's wait is always timed).
    bool own_thread = true; // False leaves the network loop to the caller, one step() at a time.
    bool watch_network = true; // Moves connections to a new source address when the system's addresses or routes change.
    HostResolver resolve; // Empty uses the system's resolver.
    PortMappingConfig port_mapping;
    std::uint32_t network_version = kNetworkVersion;
    std::uint64_t board = 0; // Zero is the cluster, otherwise this board's id.
    std::string commit = build_commit(); // Named, with the network version, to a peer this stack turns away for its version.
};

// Counters of one link, read with its connection's numbers at the moment of the call.
struct QuicLinkStats {
    std::uint64_t packets_sent = 0;
    std::uint64_t packets_received = 0;
    std::uint64_t bytes_sent = 0;
    std::uint64_t sends = 0; // Packets or trains of them handed to the socket in one call.
    std::uint64_t marked_packets = 0; // Packets sent with events_dscp.
    std::uint64_t record_stream_bytes = 0; // Bytes the records' streams gave the transport: prefaces, one header each, and the records.
    std::uint64_t event_units = 0;
    std::uint64_t data_units = 0;
    std::uint64_t datagrams_sent = 0;
    std::uint64_t datagrams_acked = 0;
    std::uint64_t datagrams_lost = 0;
    std::uint64_t datagrams_received = 0;
    std::uint64_t datagrams_stale = 0;
    std::uint64_t datagrams_refused = 0; // Arrived while the receiver held its limit of them; the sender sends them again.
    std::uint64_t datagrams_requeued = 0; // Sent again after the transport lost them or the receiver did not report them in time.
    std::uint64_t datagrams_dropped = 0; // Staged values a newer one replaced, or the receiver handed up, before the transport took them; they are not sent.
    std::uint64_t data_ahead_of_datagram_max_bytes = 0; // The most channel stream data the transport took while a staged value waited.
    std::uint64_t streams_opened = 0;
    std::uint64_t tx_streams_open = 0; // Streams this side still holds to send on.
    std::uint64_t rx_streams_open = 0; // Streams of the peer this side still holds, reset ones until they are handed up.
    std::uint64_t resets_in_band = 0;
    std::uint64_t resets_by_stream = 0;
    std::uint64_t resumes_applied = 0;
    std::uint64_t resumes_stale = 0;
    std::uint64_t connections = 0;
    std::uint64_t migrations = 0;
    std::uint64_t pending_peak_bytes = 0;
    std::uint64_t data_ahead_of_event_max_bytes = 0; // The most data the transport took while an event waited to be taken.
    std::uint64_t progress_messages = 0; // Control-stream writes carrying progress, at most one per min(RTT / 4, 10 ms).
    std::uint64_t in_flight_bytes = 0;
    std::uint64_t rtt_min_us = 0;
    std::uint64_t rtt_us = 0;
    std::uint64_t cwin_bytes = 0;
    std::uint64_t pacing_rate = 0;
    std::uint64_t lost_packets = 0; // Packets the sender counted lost.
    std::uint64_t spurious_losses = 0; // Those that were acknowledged afterwards.
    std::uint64_t datagram_max_bytes = 0;
    std::uint64_t peer_epoch = 0;
    std::uint64_t own_epoch = 0;
    std::uint64_t held_records = 0; // Records the sender still holds, delivered ones excluded.
    std::uint64_t held_data_records = 0; // The same, events excluded.
    std::uint64_t inbound_bytes = 0; // Bytes read off the wire that the upper stack has not yet taken.
    std::uint64_t credit_held_bytes = 0; // Credit the peer holds on record streams beyond what the upper stack took.
    std::string last_violation; // What the peer did that closed its connection, as the receiver saw it.
    std::uint64_t network_errors = 0; // ICMP unreachable reports the network sent about this link's packets.
    std::uint64_t slow_source_reads = 0; // Reads of a record's source that took over a millisecond on the network thread; the stack's lock is let go meanwhile.
    std::uint64_t slow_source_max_us = 0;
    std::uint64_t network_changes = 0; // Times the connection moved to a new source address because the system's addresses or routes changed.
    std::string last_probe_local; // The address the last probe of a new path was sent from.
    std::int64_t last_probe_result = 0; // What the transport answered the last request to probe a new path: zero when it started one.
    std::uint64_t path_switches = 0; // Times the connection's path changed its local or peer address.
    std::uint64_t paths_deleted = 0; // Paths the transport has dropped, such as the old one after a migration.
    std::string local_path; // The connection's current local and peer addresses.
    std::string peer_path;
    std::string path_history; // The last path changes and dropped paths, each with the stack's clock in milliseconds.
    std::string last_failure; // Why the last connection attempt or connection failed, in words.
    bool key_refused = false; // The peer ended the last connection because it doesn't take this machine's key, or no longer does.
    std::string state; // Where the link's connection stands, in words.
    std::string last_close; // The close codes of the last connection that ended, as the transport reported them.
};

// Counters of the whole loop and its sockets.
struct QuicTotals {
    std::uint64_t loop_iterations = 0;
    std::uint64_t wakeups = 0;
    std::uint64_t send_calls = 0;
    std::uint64_t segments_sent = 0;
    std::uint64_t gso_calls = 0;
    std::uint64_t send_would_block = 0;
    std::uint64_t receive_calls = 0;
    std::uint64_t datagrams_received = 0;
    std::uint64_t gro_buffers = 0;
    std::uint64_t probe_packets = 0; // Packets that were not QUIC, handed to the probe hook.
    std::uint64_t loop_cpu_ns = 0; // The network thread's own CPU time, read from its clock when the totals are taken.
    std::uint64_t last_reaped_age_us = 0; // How old the last such socket was when it was closed, and what it had sent and received.
    std::uint64_t last_reaped_sent = 0;
    std::uint64_t last_reaped_received = 0;
    std::uint64_t sockets_closed = 0; // Sockets made for a new path and closed again when no path used them.
    std::uint64_t socket_errors = 0; // Reports taken from the sockets' error queues.
    std::uint64_t network_notices = 0; // Times the system said its addresses, links or routes changed: netlink on Linux, the path monitor on Apple.
    std::uint64_t socket_receive_buffer = 0; // Bytes the kernel granted, to receive and to send.
    std::uint64_t socket_send_buffer = 0;
    std::uint64_t keys_undecided = 0; // Peer keys refused for now because the key thread had not answered within its wait.
    std::uint64_t connections = 0; // Connections the transport still holds, closing ones included.
    std::uint64_t retired_links = 0; // Closed or abandoned links still waiting for their connection to end.
    bool gso = false;
    bool gro = false;
};

// What one socket of the stack has done.
struct QuicSocketStats {
    std::string local;
    bool listening = false;
    std::uint64_t datagrams_received = 0;
    std::uint64_t segments_sent = 0;
    std::uint64_t send_errors = 0;
    int last_send_errno = 0; // The system's reason for the last send that failed outright.
    std::uint64_t errors_received = 0;
};

// The lower stack over QUIC: one ordered stream for events, a stream per record, datagrams for small latest-only records, the contract's scheduler on every packet.
class QuicStack final : public Stack {
public:
    explicit QuicStack(QuicConfig config);
    ~QuicStack() override;
    QuicStack(const QuicStack&) = delete;
    QuicStack& operator=(const QuicStack&) = delete;

    // Open's endpoint is "host:port", "ip:port" or "[ip6]:port" (a host name is resolved before every dial), then optionally "#" and the peer's hex SHA-256 key hash.
    IntentResult apply(const LinkIntent& intent) override;
    std::size_t poll_status(std::span<LinkStatus> into) override;
    SendResult send(LinkId link, std::span<const Record> records) override;
    ReceiveResult receive(LinkId link, std::span<RecordFragment> into) override;

    // Reaches the machine with this key hash at these endpoints ("ip:port", "[ip6]:port", "host:port") until the link closes: probes from this stack's port open the routers on the way, a side that dials tries where it heard the peer from, else each endpoint in turn, and the other side takes the peer's connection. The key needs no key hook; a second call changes the endpoints and keeps the connection.
    IntentResult reach(const std::string& key, std::span<const std::string> endpoints, bool dial);
    // Names the board before this stack reaches it.
    void board(std::uint64_t id);
    // Abandons the link and tells the peer that this machine doesn't take its key.
    void refuse(LinkId link);
    // The link reach() uses for a key: one that dials it, or one that takes its connections, which is the link the stack makes for that key's inbound connection.
    static LinkId reach_link(const std::string& key, bool dial);
    // This stack's own key hash, as a peer's pin names it.
    const std::string& key() const;
    const QueueLimits& limits() const;
    // Where a peer can reach this stack: every interface address with the port it listens on, then the address a router's port mapping made reachable.
    std::vector<std::string> addresses() const;

    // Takes what arrives of streams' records on the network thread, instead of receive(), and feeds it what goes out; see Links::carry_streams.
    void carry_streams(StreamCarrier* carrier);
    // Runs a pass of the loop soon; from any thread.
    void wake();

    // Closes every connection and socket and stops the loop, for an app about to be suspended; links, epochs and records stay, so the upper stack sees a short drop.
    void pause();
    // Opens new sockets and dials every link again at once; when it cannot, error() says why and the next call tries again.
    void unpause();

    // Empty when the stack started; otherwise why it could not, in which case every call does nothing.
    const std::string& error() const;
    // Empty unless the stack runs with less than it asked for, such as a socket buffer the kernel clipped; the stack works, slower.
    std::string warning() const;
    // The addresses the stack listens on, with the ports the system chose.
    std::vector<std::string> local_addresses() const;
    // The address a router's port mapping made reachable from outside, once it has answered.
    std::optional<std::string> external_address() const;
    // This machine's own IPv6 address and port, once a router lets others in there.
    std::optional<std::string> opened_address() const;
    // The device description of the router that made it so, if it speaks UPnP; another stack on this machine needn't look for the router then.
    std::string upnp_root_url() const;
    std::optional<QuicLinkStats> link_stats(LinkId link) const;
    QuicTotals totals() const;
    // The stack's sockets, each with its address and counters as the loop last published them, for finding where a path's packets went.
    std::vector<QuicSocketStats> socket_stats() const;
    // Moves the link's connection to a socket bound to the local address, keeping the session; false if it cannot start.
    bool migrate(LinkId link, const std::string& local_ip);
    // Sends a packet that is not QUIC from the listening socket, so a NAT maps the QUIC port; for hole punching.
    bool send_probe(const std::string& peer, std::span<const std::byte> packet);
    // Runs one pass of the loop for callers that own the thread; waits at most the given time.
    void step(std::chrono::microseconds max_wait);
    // The links the stack has made for connections that came in, which the upper stack learns of as Candidate statuses.
    static bool is_inbound(LinkId link) { return (link >> 63) != 0; }

private:
    friend struct QuicStackTesting;
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace dv::net
