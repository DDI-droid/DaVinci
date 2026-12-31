#pragma once

#include <picoquic.h>
#include <time.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "davinci/net/datagram_guard.hpp"
#include "davinci/net/quic/quic_stack.hpp"
#include "davinci/net/quic/quic_testing.hpp"
#include "davinci/net/quic/udp.hpp"
#include "davinci/net/scheduler.hpp"
#include "davinci/net/wire.hpp"
#include "platform.hpp"
#include "port_mapping.hpp"
#include "resolver.hpp"
#include "stream_queue.hpp"
#include "tls.hpp"

namespace dv::net {

inline constexpr std::uint64_t kNoStream = std::numeric_limits<std::uint64_t>::max();
inline constexpr std::size_t kPacketBytes = 1500;
inline constexpr std::size_t kDatagramBudget = 1200;
inline constexpr std::size_t kMinRecordWindow = wire::kMaxPreface + wire::kMaxFrameHeader + 1; // A record's first window carries its preface and one frame.
inline constexpr std::uint8_t kControlPriority = 0;
inline constexpr std::uint8_t kEventPriority = 2;
inline constexpr std::uint8_t kDatagramPriority = 7; // Small latest-only values go before the records' streams, after events.
inline constexpr std::uint8_t kChannelPriority = 8; // Even, so picoquic takes the records' streams in turns.
inline constexpr std::uint64_t kAckDelayMinUs = 1000; // picoquic's PICOQUIC_ACK_DELAY_MIN, the min_ack_delay a connection announces unless told otherwise.
inline constexpr std::uint64_t kRefusedClose = 5; // The application close of a peer that doesn't take this machine's key, or no longer does.
inline constexpr std::uint64_t kRefusedHandshake = 0x100 | 42; // How the listener's key hook refuses this machine's key: TLS bad_certificate.
inline constexpr std::uint64_t kVersionClose = 4; // The application close of a listener that turns a peer away for its network version; its reason names the listener's.
inline constexpr std::size_t kPunchTagBytes = 12; // A probe names its sender by this much of its key hash, in a STUN header's transaction id.
inline constexpr std::size_t kPunchBytes = 20; // A STUN binding header with no attributes, which routers and the stack's probe check take as not QUIC.
inline constexpr std::uint64_t kPunchEveryUs = 100000;
inline constexpr std::uint32_t kFastPunches = 50; // Rounds at kPunchEveryUs before a peer that stays away is probed once a second.
inline constexpr std::uint64_t kSlowPunchEveryUs = 1000000;

// An address, or else a host name and a port that a resolver turns into addresses at dial time.
bool parse_endpoint(const std::string& text, sockaddr_storage& address, std::string& host, std::uint16_t& port);

// The bench stamps' clock, the bench's own.
inline std::uint64_t steady_ns() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

inline void cpu_relax() {
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    asm volatile("isb" ::: "memory");
#endif
}

// The stack's lock, which spins a little before it sleeps, as glibc's adaptive mutexes do: holders keep it for short spells, and a sleeping waiter costs the holder a wake.
class SpinningMutex {
public:
    void lock() {
        for (int tries = 0; tries < kSpins; ++tries) {
            if (mutex_.try_lock()) return;
            cpu_relax();
        }
        mutex_.lock();
    }
    bool try_lock() { return mutex_.try_lock(); }
    void unlock() { mutex_.unlock(); }

private:
    static constexpr int kSpins = 100; // glibc's default spin count for adaptive mutexes.
    std::recursive_mutex mutex_;
};

struct QuicStack::Impl {
    using Lock = std::lock_guard<SpinningMutex>;

    enum class Phase : std::uint8_t { Idle, Dialing, Connected, Failed };
    enum class RxStage : std::uint8_t { Preface, Frames, Control };
    enum class Resolution : std::uint8_t { Idle, Pending, Ready, Failed };
    enum class RxRead : std::uint8_t { Dry, More, Ended, Broken }; // What a read left of a record's stream.

    // One unit staged for a stream: its framing bytes, then a view of the payload that is copied once, into the packet.
    struct TxUnit {
        std::array<std::byte, wire::kMaxFrameHeader + wire::kMaxPreface> head{};
        std::uint8_t head_size = 0;
        std::uint8_t head_sent = 0;
        BufferHandle payload;
        std::uint32_t payload_size = 0;
        std::uint32_t payload_sent = 0;

        std::size_t remaining() const { return head_size - head_sent + payload_size - payload_sent; }
        bool done() const { return head_sent == head_size && payload_sent == payload_size; }
        std::size_t copy_into(std::uint8_t* out, std::size_t room);
    };

    struct TxStream {
        std::uint64_t id = kNoStream;
        bool event = false;
        std::uint32_t slot = 0;
        RecordId record = 0; // The record a channel's stream carries.
        quic::StreamQueue<TxUnit> units;
        std::uint64_t pending = 0;
        std::uint64_t provided = 0; // Bytes handed to the transport.
        std::uint8_t preface_size = 0;
        bool fin = false; // The record's last frame is staged; the stream ends after it.
        bool headed = false; // The record's one header is staged, so the rest of a record's stream is its bytes.
        bool active = false;
        bool queued = false;
        std::uint64_t blocked_bytes = 0; // The staged bytes, counted while the stream has no room for more.
        bool open_record = false; // The last frame left its record unfinished, so the next may continue it.
        RecordId last_id = 0;
        std::uint64_t next_offset = 0;
        bool stalled = false; // The peer has given no more credit, so the staged bytes wait for it and hold nothing else back.
        bool listed = false; // On the link's list of channel streams with staged bytes that are not stalled.
    };

    struct DatagramUnit {
        std::array<std::byte, wire::kMaxDatagramHeader> head{};
        std::uint8_t head_size = 0;
        RecordId id = 0;
        BufferHandle payload;
        std::uint64_t channel_bytes_at_staging = 0;
        std::size_t size() const { return head_size + (payload ? payload->size() : 0); }
    };

    // The stream of a latest-only record, kept so a newer value can cancel it.
    struct LatestStream {
        std::uint64_t stream = kNoStream;
        std::uint8_t preface_size = 0;
    };

    // A latest-only record sent as a datagram, kept under watch until the receiver reports it handed up.
    struct DatagramWatch {
        std::uint64_t deadline_us = 0;
        std::uint32_t attempts = 0;
    };

    // Bytes that came off the wire, kept in the slab they were copied into until the upper stack asks for them.
    struct RxChunk {
        std::shared_ptr<std::byte[]> slab; // The bytes and their reference count in one allocation.
        std::size_t offset = 0;
        std::size_t length = 0;
        std::uint64_t taken_ns = 0; // Bench only (stamp_events): when the network thread took these bytes from picoquic, on the events stream.
    };

    // One stream of the peer: its preface is read at once, its frames only when the upper stack reads, so what a stream holds is exactly the credit it was given.
    struct RxStream {
        explicit RxStream(std::size_t control_limit) : control(control_limit) {}

        std::uint64_t id = kNoStream;
        RxStage stage = RxStage::Preface;
        wire::Preface preface;
        std::vector<std::byte> carry; // The preface so far, then a frame header cut by the end of the bytes.
        wire::ControlReader control;
        quic::StreamQueue<RxChunk> queue;
        std::uint64_t queued = 0;
        bool in_payload = false;
        bool headed = false; // A record's stream has given its one header; every later byte is the record's.
        wire::FrameHeader frame;
        std::uint64_t payload_left = 0;
        bool context_open = false;
        wire::FrameHeader context;
        std::uint64_t next_offset = 0;
        bool reset_pending = false; // The peer reset the stream; the reset is handed up once what came before it has been.
        std::uint64_t reset_code = 0;
        std::uint64_t received = 0;
        std::uint64_t consumed = 0;
        std::uint64_t granted = 0;
        std::uint64_t window = 0; // The credit kept open ahead of what the upper stack took.
        ChannelWeight weight = 1; // The sender's weight for the channel, from its frames.
        bool hit_limit = false; // The peer used all the credit it was given since the last raise.
        std::uint64_t held_at = 0; // The limit the peer used all of, until the reader has taken it all, which shows the window held the peer.
        std::uint64_t raised_us = 0; // When the credit was last raised.
        std::uint64_t read_us = 0; // When the upper stack last emptied the stream, and the smoothed time between those reads.
        std::uint64_t read_gap_us = 0;
        bool counted = false; // A channel stream, counted in the link's credit totals.
        bool sharing = false; // Carrying a record, so it shares the link's credit by weight.
        bool changed = false; // On the link's list of streams the next credit pass looks at.
        bool ready = false; // On the link's list of streams the upper stack can read.
        bool dead = false; // Reset and fully handed up, to be erased.
        bool fin = false; // The peer ended the stream.
        bool current = false; // The oldest stream of its channel, the only one the upper stack reads.
        bool sorted = false; // Its header has said whether the carrier takes it, on this channel, or the step.
        bool carried = false;
        ChannelId carried_channel = 0;
    };

    // A latest-only record that arrived whole, held until the upper stack reads it.
    struct HeldDatagram {
        RecordFragment fragment;
        std::uint64_t charge = 0;
    };

    // What the receiving upper stack took of the peer's records, kept across the connections of one session.
    struct RxSlot {
        bool open = false;
        RecordId id = 0;
        std::uint64_t offset = 0;
        RecordId last_done = 0;
    };

    struct Link;

    struct Binding {
        Impl* impl = nullptr;
        Link* link = nullptr;
    };

    struct Link {
        Link(Impl& stack, LinkId link_id, bool from_peer);

        Impl& owner;
        const LinkId id;
        const bool inbound;
        Binding binding;
        std::vector<std::byte> endpoint;
        sockaddr_storage peer{};
        std::string host; // The endpoint's host name when it is not an address; resolved again before every dial.
        std::uint16_t port = 0;
        Resolution resolution = Resolution::Idle;
        std::uint64_t resolve_ticket = 0;
        std::vector<std::string> resolved;
        std::size_t resolved_next = 0;
        std::string pin;
        std::unique_ptr<LinkSender> sender;
        LinkEpoch epoch = 0;

        Phase phase = Phase::Idle;
        picoquic_cnx_t* cnx = nullptr;
        picoquic_cnx_t* ended_cnx = nullptr;
        bool connection_ended = false;
        bool connection_ready = false;
        bool session_confirmed = false;
        bool peer_verified = false;
        bool needs_start = false;
        bool up = false;
        bool had_connection = false;
        bool gate_open = false;
        bool epoch_adopted = false;
        bool resume_to_send = false;
        bool close_requested = false;
        bool close_sent = false;
        bool status_resync = false;
        bool hello_pending = false;
        std::uint64_t dial_at_us = 0;
        std::uint64_t retired_at_us = 0;
        std::uint64_t close_code = 0; // What the peer is told when the link is retired.
        std::uint32_t backoff_ms = 0;
        bool failure_reported = false;
        bool handshake_rejected = false;
        bool undecided = false; // The last handshake ended because a key hook had not answered yet.
        int furthest_state = 0; // Diagnosis: the furthest transport state the link's connections reached after a received datagram.
        int incoming_errors = 0; // Diagnosis: received datagrams of this link the transport returned an error for, and the last error.
        int last_incoming_error = 0;
        LinkError ended_error = LinkError::Unreachable;
        std::vector<std::byte> peer_key;
        std::string migrate_request;
        sockaddr_storage path_local{}; // The addresses of the connection's current path, as last seen.
        sockaddr_storage path_peer{};
        bool break_request = false;
        bool closing = false; // This side has asked the connection to close; nothing more is sent on it.
        std::vector<std::byte> injected_control; // Control bytes a test asked to be sent ahead of the next message.

        std::unordered_map<std::uint64_t, std::unique_ptr<TxStream>> tx_streams;
        std::unordered_map<std::uint32_t, TxStream*> channel_streams;
        TxStream* event_stream = nullptr;
        std::vector<TxStream*> activation;
        std::uint64_t control_stream = kNoStream;
        std::deque<DatagramUnit> datagrams;
        std::vector<std::uint32_t> channel_room;
        std::vector<std::uint64_t> tx_seq; // The next record stream's place, per channel slot.
        std::unordered_map<RecordId, LatestStream> latest_streams;
        std::vector<RecordId> cancels; // Replaced latest-only records whose streams are still to be cancelled.
        std::uint64_t pending_bytes = 0;
        std::uint64_t pending_data_bytes = 0;
        std::uint64_t blocked_bytes = 0;
        std::size_t packet_capacity = 1100;
        std::uint64_t track_at_us = 0;
        std::vector<TxStream*> staged; // Channel streams with staged bytes that are not stalled.
        std::uint64_t data_taken_while_event_waits = 0; // Data bytes the transport took since an event began to wait.
        std::size_t events_since_data_taken = 0; // Event units staged since the transport last took data, which the event budget bounds while data can go.
        std::unordered_map<RecordId, DatagramWatch> datagram_watch;
        std::uint64_t watch_swept_us = 0;
        bool has_event_staged = false;
        bool datagram_ok = false;

        LinkEpoch peer_epoch = 0;
        std::unordered_map<std::uint64_t, std::unique_ptr<RxStream>> rx_streams;
        std::uint64_t event_rx = kNoStream; // The peer's events stream, once it has opened one.
        std::deque<std::uint64_t> ready_streams; // Channel streams holding bytes, in the order the upper stack reads them.
        std::vector<std::uint64_t> arrived; // With a carrier: those not sorted yet, and those it has no room for.
        std::vector<std::uint64_t> next_seq; // The place of the stream each channel slot reads next.
        std::unordered_map<std::uint64_t, std::uint64_t> parked; // Streams that wait for an older one of their channel, by slot and place.
        std::vector<std::uint64_t> slot_window; // The credit window a channel's last stream grew to, which its next one starts from.
        std::deque<HeldDatagram> datagram_ring;
        std::uint64_t datagram_bytes = 0;
        bool datagram_turn = false;
        std::size_t events_received = 0;
        std::vector<EventStamp> event_stamps; // Bench only (stamp_events).
        std::vector<RxSlot> rx_slots;
        RxSlot rx_events;
        std::vector<wire::ProgressEntry> progress_out;
        std::uint64_t progress_sent_us = 0;
        std::uint64_t progress_floor_us = kAckDelayMinUs; // The min_ack_delay this end announced, under which picoquic never times an acknowledgement.
        DatagramGuard guard;
        std::vector<std::uint64_t> credit_changed; // Streams whose consumption or credit state changed since the last credit pass.
        std::vector<std::uint64_t> credit_scratch;
        std::vector<std::uint64_t> sharing_streams; // Channel streams carrying a record, which split the link's credit by weight.
        std::uint64_t channel_held = 0; // Credit open on channel streams ahead of what the upper stack took, in all and on the sharing ones.
        std::uint64_t sharing_held = 0;
        std::size_t rx_channel_streams = 0;
        double credit_level = 0; // Credit per unit of weight a sharing stream may hold, when the budget is short.
        bool credit_level_stale = true;
        bool violation_pending = false;
        std::string violation_text;
        bool reach = false; // Made or named by reach(): the peer is known by its key and the endpoints it may be at.
        std::vector<std::string> endpoints; // Where a dialing reach tries the peer, in turn.
        std::vector<sockaddr_storage> punch_to; // The endpoints that are addresses, which get its probes.
        sockaddr_storage heard{}; // Where the peer's probes last came from, which a dial tries first.
        bool answered = false; // A dialing side has heard the peer since its last connection or attempt ended or it came to another network, and dials where that was.
        std::size_t next_endpoint = 0;
        std::uint64_t punch_at_us = 0;
        std::uint32_t punches = 0; // Probe rounds since the link was last up, heard the peer or came to another network: fast at first, then slow while the peer stays away.
        std::array<std::uint8_t, kPunchTagBytes> peer_tag{}; // The start of the peer's key hash, which its probes carry.
        QuicLinkStats stats;
        QuicProbe probe; // Bench only, kept with config.probe.
        std::uint64_t probe_at_us = 0;
        std::uint8_t probe_held = 0;
        bool probe_stalled = false;
        bool probe_min_fresh = true;
    };

    // Hands the messages of a peer's control stream to the link they belong to.
    struct ControlSink final : wire::ControlHandler {
        ControlSink(Impl& stack_ref, Link& link_ref) : stack(stack_ref), link(link_ref) {}
        void hello(const wire::Hello& value) override;
        void progress(const wire::ProgressEntry& entry) override;
        void resume(const wire::Resume& value) override;
        Impl& stack;
        Link& link;
    };

    struct ProbeOut {
        sockaddr_storage peer{};
        std::vector<std::byte> bytes;
    };

    struct Stalled {
        bool active = false;
        std::vector<std::uint8_t> bytes;
        std::size_t offset = 0;
        std::size_t segment = 0;
        sockaddr_storage peer{};
        sockaddr_storage source{};
        std::uint8_t tos = 0;
        quic::UdpSocket* socket = nullptr;
    };

    explicit Impl(QuicConfig config);
    ~Impl();

    // The public operations, which the stack forwards to.
    IntentResult apply(const LinkIntent& intent);
    std::size_t poll_status(std::span<LinkStatus> into);
    SendResult send(LinkId link, std::span<const Record> records);
    ReceiveResult receive(LinkId link, std::span<RecordFragment> into);
    std::optional<QuicLinkStats> link_stats(LinkId link) const;
    QuicTotals totals() const;
    std::vector<QuicSocketStats> socket_stats() const;
    void add_warning(const std::string& text);
    std::vector<std::string> local_addresses() const;
    std::optional<std::string> external_address() const;
    bool migrate(LinkId link, const std::string& local_ip);
    void publish_counters();
    bool break_connection(LinkId link);
    bool send_probe(const std::string& peer, std::span<const std::byte> packet);
    IntentResult reach(const std::string& key, std::span<const std::string> endpoints, bool dial);
    std::vector<std::string> addresses() const;
    bool send_stale_resume(LinkId link);
    std::optional<QuicProbe> take_probe(LinkId link);
    std::vector<EventStamp> take_stamps(LinkId link);

    // Links and statuses.
    Link* make_link(LinkId id, bool inbound);
    void push_status(Link& link, LinkStatus status);
    void push_error(Link& link, LinkError error);
    IntentResult report_error(LinkId id, LinkError error);
    void retire(std::unordered_map<LinkId, std::unique_ptr<Link>>::iterator found);

    // Streams' records on the network thread, in carry.cpp.
    void carry_streams(StreamCarrier* taker);
    void feed_streams();
    static bool sort_stream(RxStream& stream);
    void sort_arrived(Link& link, bool carrying);
    bool carry_record(Link& link, RxStream& stream);

    // The loop, its sockets and the connections, in loop.cpp.
    void start();
    void shutdown();
    void start_loop();
    void stop_loop();
    void pause();
    void unpause();
    void close_connections();
    void run();
    void step(std::int64_t max_wait_us);
    void note_busy();
    void wake();
    bool open_sockets();
    quic::UdpSocket* socket_for(const sockaddr_storage& peer, const sockaddr_storage& source);
    quic::UdpSocket* dial_socket(int family);
    quic::UdpSocket* socket_on(const sockaddr_storage& local_ip);
    void register_socket(quic::UdpSocket& socket);
    void on_readable(quic::UdpSocket& socket);
    void on_socket_errors(quic::UdpSocket& socket);
    void on_network_error(const quic::UdpError& error);
    void incoming(const quic::UdpDatagram& datagram);
    bool send_pending();
    bool transmit(quic::UdpSocket& socket, const std::uint8_t* data, std::size_t size, std::size_t segment, const sockaddr_storage& peer,
                  const sockaddr_storage& source, std::uint8_t tos, std::size_t offset);
    void flush_stalled();
    void set_writable(quic::UdpSocket& socket, bool wanted);
    void drive(std::uint64_t now_us);
    void drive_link(Link& link, std::uint64_t now_us);
    void start_dial(Link& link, std::uint64_t now_us);
    void choose_endpoint(Link& link);
    void punch(Link& link, std::uint64_t now_us);
    void send_punch(const sockaddr_storage& to, bool answer);
    void on_punch(const quic::UdpDatagram& datagram);
    void heard_from(Link& link, const sockaddr_storage& from);
    void refresh_interfaces();
    long speed_to(const sockaddr_storage& address) const { return quic::speed_to(address, cards); }
    void order_by_card(Link& link);
    bool faster_named(const Link& link) const;
    bool resolve_peer(Link& link, std::uint64_t now_us);
    void dial_failed(Link& link, std::uint64_t now_us, const char* why);
    void on_resolved(std::uint64_t link, std::uint64_t ticket, std::vector<std::string> addresses);
    Link* bind_inbound(picoquic_cnx_t* cnx);
    bool verify_peer(Link& link);
    void on_ready(Link& link);
    void confirm_session(Link& link);
    void on_connection_end(Link& link, picoquic_cnx_t* cnx);
    std::string version_refusal(picoquic_cnx_t* cnx) const;
    void end_connection(Link& link, std::uint64_t now_us);
    void start_session(Link& link);
    void do_migrate(Link& link, std::uint64_t now_us);
    bool probe_from(Link& link, const sockaddr_storage& source, std::uint64_t now_us);
    void follow_network(Link& link, std::uint64_t now_us);
    void track_path(Link& link);
    void note_path(Link& link, const std::string& what);
    void reap_path_sockets(std::uint64_t now_us);
    quic::UdpSocket* socket_for_source(const sockaddr_storage& source);
    void teardown_retired(std::uint64_t now_us);
    std::int64_t next_timer_delay(std::uint64_t now_us, std::int64_t max_wait_us);

    // Transmit planning, in transmit.cpp.
    void plan_all(std::uint64_t now_us);
    void plan(Link& link, std::uint64_t now_us);
    void probe_link(Link& link, std::uint64_t now_us, const picoquic_path_quality_t& quality);
    void read_settings(Link& link);
    void stage_until(Link& link, std::uint64_t wanted);
    PickKind timed_pick(Link& link, const LaneRooms& rooms, SendUnit& unit);
    void set_aside_blocked(Link& link);
    void list_staged(Link& link, TxStream& stream);
    void unlist_staged(Link& link, TxStream& stream);
    void note_data_taken(Link& link, std::size_t bytes);
    void sweep_datagram_watch(Link& link, std::uint64_t now_us);
    void stage(Link& link, SendUnit& unit);
    void stage_datagram(Link& link, const RecordFragment& fragment);
    TxStream& open_tx_stream(Link& link, bool event, const RecordFragment& fragment);
    void drop_tx_stream(Link& link, TxStream& stream);
    void reset_record_stream(Link& link, TxStream& stream, RecordId id);
    void cancel_record(Link& link, RecordId id);
    void keep_preface_only(Link& link, TxStream& stream);
    void activate(Link& link);
    void refresh_room(Link& link, TxStream& stream);
    int on_prepare(Link& link, std::uint64_t stream_id, void* context, std::size_t length);
    int on_prepare_datagram(Link& link, void* context, std::size_t length);
    void drop_released_datagrams(Link& link);
    void on_datagram_done(Link& link, const std::uint8_t* bytes, std::size_t length, bool acked);
    void reset_transmit_state(Link& link);

    // Receiving, in receive.cpp.
    void on_stream_data(Link& link, picoquic_cnx_t* cnx, std::uint64_t stream_id, const std::uint8_t* bytes, std::size_t length, bool fin);
    void on_stream_reset(Link& link, picoquic_cnx_t* cnx, std::uint64_t stream_id);
    void on_datagram(Link& link, const std::uint8_t* bytes, std::size_t length);
    static void copy_front(const RxStream& stream, std::byte* out, std::size_t bytes);
    bool read_preface(Link& link, RxStream& stream, const std::uint8_t*& data, std::size_t& length);
    bool pull(Link& link, RxStream& stream, std::span<RecordFragment> into, std::size_t& produced, std::size_t limit);
    bool handle_header(Link& link, RxStream& stream);
    void drop_front(RxStream& stream, std::size_t bytes);
    RxRead read_stream(Link& link, RxStream& stream, std::span<RecordFragment> into, std::size_t& produced);
    void make_ready(Link& link, RxStream& stream);
    void make_current(Link& link, RxStream& stream);
    void finish_rx_stream(Link& link, std::uint64_t stream_id);
    bool adopt_epoch(Link& link, LinkEpoch epoch);
    void violation(Link& link, const char* what);
    void request_violation(Link& link, const char* what);
    void reset_receive_state(Link& link);
    void track_handed_up(Link& link, const RecordFragment& fragment, std::size_t bytes);
    void send_control(Link& link, std::uint64_t now_us);
    std::uint64_t progress_due_us(const Link& link) const;
    void grant_credit(Link& link, std::uint64_t now);
    bool credit_wanted(const Link& link) const;
    std::uint64_t events_window() const;
    void note_credit(Link& link, RxStream& stream);
    static std::uint64_t credit_held(const RxStream& stream);
    void unaccount(Link& link, RxStream& stream);
    void account(Link& link, RxStream& stream);
    void level_credit(Link& link);
    void apply_resume(Link& link, const wire::Resume& resume);
    void on_hello(Link& link, const wire::Hello& hello);
    bool has_unread(const Link& link) const;
    std::uint64_t initial_window() const;
    std::uint64_t held_bytes(const Link& link) const;

    static int on_event(picoquic_cnx_t* cnx, std::uint64_t stream_id, std::uint8_t* bytes, std::size_t length, picoquic_call_back_event_t event,
                        void* callback_context, void* stream_context);

    // Reads a source that has been slow with the stack's lock let go, so it does not hold up the upper stack's calls; quick sources keep the lock.
    struct UnlockedReader final : SourceReader {
        explicit UnlockedReader(SpinningMutex& lock_ref) : lock(lock_ref) {}
        BufferHandle read(const RecordSourceHandle& source, std::uint64_t offset, std::size_t bytes) override;
        BufferHandle read_unlocked(const RecordSourceHandle& source, std::uint64_t offset, std::size_t bytes);
        SpinningMutex& lock;
        std::unordered_set<const RecordSource*> slow;
        std::uint64_t took_us = 0; // The last read's time, which the pick that asked for it checks.
    };

    QuicConfig config;
    SendPools pools;
    std::uint32_t room_cap = 0;
    mutable SpinningMutex mutex;
    UnlockedReader reader{mutex};
    StreamCarrier* carrier = nullptr; // Used under the lock.
    std::vector<Link*> planning; // The links of one planning pass, since a source read lets the upper stack open and close links meanwhile.
    picoquic_quic_t* quic = nullptr;
    std::unique_ptr<quic::PeerVerifier> verifier;
    Binding default_binding;
    std::vector<std::unique_ptr<quic::UdpSocket>> sockets;
    std::vector<int> listening;
    std::unique_ptr<quic::Poller> poller;
    std::unordered_map<LinkId, std::unique_ptr<Link>> links;
    std::vector<std::unique_ptr<Link>> retired;
    std::deque<LinkStatus> statuses;
    std::deque<LinkStatus> abandoned_overflow; // Abandoned statuses that found the queue full, which a resync of live links cannot restore.
    std::vector<ProbeOut> probes;
    std::thread thread;
    std::atomic<bool> stopping{false};
    std::atomic<bool> idle{false};
    std::atomic<bool> dirty{false};
    QuicTotals counters;
    Stalled stalled;
    std::vector<std::uint8_t> send_buffer;
    std::unique_ptr<quic::PortMapper> port_mapper;
    std::string warning_text;
    std::vector<QuicSocketStats> socket_snapshot; // The sockets' counters as the loop last published them.
    std::unique_ptr<quic::Resolver> resolver;
    std::uint64_t resolve_tickets = 0;
    std::uint64_t net_change_at_us = 0; // When the system's last address or route change has settled, so the links look at their paths.
    bool network_changed = false;
    struct PathSocket {
        quic::UdpSocket* socket = nullptr;
        std::uint64_t created_us = 0;
    };
    std::vector<PathSocket> path_sockets; // Sockets made for a connection's new path, closed when no path uses them.
    std::uint64_t reaped_at_us = 0;
    std::uint64_t last_publish_us = 0;
    std::uint64_t loop_wake_us = 0; // When the loop next wakes by itself, in picoquic's clock, so the reader wakes it only for what cannot wait that long.
    quic::ThreadClock loop_clock; // The loop thread's CPU clock, which totals reads from the outside.
    std::uint64_t woke_ns = 0; // Bench only (stamp_events): when the loop last came out of its wait.
    LoopBusy busy;
    std::string failure;
    std::string own_key; // This stack's key hash, from its certificate.
    std::array<std::uint8_t, kPunchTagBytes> own_tag{};
    std::string alpn; // "davinci/<network version>".
    std::string version_reason; // The close reason a listener sends a peer of another version; picoquic keeps only the pointer.
    std::vector<sockaddr_storage> interfaces; // The system's interface addresses, read on the network thread at start and after each network change.
    std::vector<quic::Card> cards; // Its cards, read then too.
};

} // namespace dv::net
