#include <algorithm>
#include <cerrno>
#include <cstring>
#include <mutex>

#include "probe.h"
#include "quic_impl.hpp"

namespace dv::net {

namespace {

constexpr std::size_t kMinConnectionTable = 256; // Above the 128 half-open connections after which the transport demands a retry token, so spoofed Initials cannot fill it.
constexpr std::uint64_t kNetworkSettleUs = 150000; // A change in addresses or routes is acted on after it has been quiet this long.
constexpr std::uint64_t kPublishEveryUs = 2000; // The counters are published when the loop is about to sleep for long, or at most this often.
constexpr std::int64_t kStalledWaitUs = 1000; // While a send waits for room, the loop sleeps at least this long, so a full socket buffer is waited out and not spun on.
constexpr std::uint64_t kGoodbyeUs = 50000; // A stopping stack gives its closes at most this long to leave.
constexpr std::uint64_t kSendSliceUs = 200; // Sending stops after this long so what the peer sent is read between slices.

std::once_flag algorithms_registered;

picoquic_cnx_t* no_connection() { return nullptr; }

// A listener takes any DaVinci network version here; one that is not its own is turned away once the connection is up, so the dialer learns the listener's.
std::size_t any_davinci_version(picoquic_quic_t*, picoquic_iovec_t* list, std::size_t count) {
    static constexpr char kPrefix[] = "davinci/";
    for (std::size_t i = 0; i < count; ++i)
        if (list[i].len >= sizeof(kPrefix) - 1 && std::memcmp(list[i].base, kPrefix, sizeof(kPrefix) - 1) == 0) return i;
    return count;
}

} // namespace

bool QuicStack::Impl::open_sockets() {
    quic::UdpOptions options;
    options.receive_buffer_bytes = config.socket_buffer_bytes;
    options.send_buffer_bytes = config.socket_buffer_bytes;
    options.gso = config.gso;
    options.gro = config.gro;
    for (const std::string& text : config.listen) {
        sockaddr_storage address{};
        if (!quic::parse_address(text, address)) {
            failure = "cannot read the listen address " + text;
            return false;
        }
        std::string reason;
        std::unique_ptr<quic::UdpSocket> socket = quic::UdpSocket::open(address, options, &reason);
        if (!socket) {
            failure = "cannot listen on " + text + ": " + reason;
            return false;
        }
        register_socket(*socket);
        listening.push_back(static_cast<int>(sockets.size()));
        sockets.push_back(std::move(socket));
    }
    return true;
}

void QuicStack::Impl::register_socket(quic::UdpSocket& socket) {
    const std::size_t asked = quic::asked_buffer_bytes(config.socket_buffer_bytes);
    if (socket.receive_buffer_bytes() < asked || socket.send_buffer_bytes() < asked)
        add_warning("socket buffers of " + std::to_string(asked) + " bytes asked for, " + std::to_string(socket.receive_buffer_bytes()) + " granted to receive and " +
                    std::to_string(socket.send_buffer_bytes()) + " to send: " + quic::socket_buffer_advice());
    poller->add(socket.fd());
}

void QuicStack::Impl::set_writable(quic::UdpSocket& socket, bool wanted) { poller->set_writable(socket.fd(), wanted); }

quic::UdpSocket* QuicStack::Impl::dial_socket(int family) {
    for (const auto& socket : sockets)
        if (socket->family() == family) return socket.get();
    sockaddr_storage any{};
    any.ss_family = static_cast<sa_family_t>(family);
    quic::UdpOptions options;
    options.receive_buffer_bytes = config.socket_buffer_bytes;
    options.send_buffer_bytes = config.socket_buffer_bytes;
    options.gso = config.gso;
    options.gro = config.gro;
    std::unique_ptr<quic::UdpSocket> socket = quic::UdpSocket::open(any, options, nullptr);
    if (!socket) return nullptr;
    register_socket(*socket);
    sockets.push_back(std::move(socket));
    return sockets.back().get();
}

quic::UdpSocket* QuicStack::Impl::socket_on(const sockaddr_storage& local) {
    quic::UdpOptions options;
    options.receive_buffer_bytes = config.socket_buffer_bytes;
    options.send_buffer_bytes = config.socket_buffer_bytes;
    options.gso = config.gso;
    options.gro = config.gro;
    std::unique_ptr<quic::UdpSocket> socket = quic::UdpSocket::open(local, options, nullptr);
    if (!socket) return nullptr;
    register_socket(*socket);
    sockets.push_back(std::move(socket));
    return sockets.back().get();
}

// The socket that receives on the source address: one that listens on every address, one bound to it, or a new one that is closed when no path uses it.
quic::UdpSocket* QuicStack::Impl::socket_for_source(const sockaddr_storage& source) {
    for (const auto& socket : sockets)
        if (socket->family() == source.ss_family && (quic::is_wildcard(socket->local()) || quic::same_ip(socket->local(), source))) return socket.get();
    sockaddr_storage bind_to = source;
    quic::set_port(bind_to, 0);
    quic::UdpSocket* created = socket_on(bind_to);
    if (created != nullptr) path_sockets.push_back(PathSocket{created, picoquic_current_time()});
    return created;
}

quic::UdpSocket* QuicStack::Impl::socket_for(const sockaddr_storage& peer, const sockaddr_storage& source) {
    std::uint16_t port = 0;
    if (source.ss_family == AF_INET) port = ntohs(reinterpret_cast<const sockaddr_in*>(&source)->sin_port);
    else if (source.ss_family == AF_INET6) port = ntohs(reinterpret_cast<const sockaddr_in6*>(&source)->sin6_port);
    quic::UdpSocket* fallback = nullptr;
    for (const auto& socket : sockets) {
        if (socket->family() != peer.ss_family) continue;
        if (port != 0 && socket->port() == port) return socket.get();
        if (!fallback) fallback = socket.get();
    }
    return fallback;
}

void QuicStack::Impl::start() {
    poller = quic::Poller::open(config.watch_network, config.epoll_pwait2);
    if (poller == nullptr) {
        failure = "cannot create the event loop";
        return;
    }
    if (!open_sockets()) return;
    resolver = std::make_unique<quic::Resolver>(config.resolve);

    std::call_once(algorithms_registered, [] { picoquic_register_all_congestion_control_algorithms(); });
    const std::uint16_t port = listening.empty() ? 0 : sockets[static_cast<std::size_t>(listening.front())]->port();
    std::optional<quic::ResetSeed> seed = quic::reset_seed(config.identity.key_file, port);
    if (seed)
        quic = picoquic_create(static_cast<std::uint32_t>(std::max<std::size_t>(2 * config.limits.max_links + 8, kMinConnectionTable)), config.identity.certificate_file.c_str(),
                               config.identity.key_file.c_str(), nullptr, nullptr, &Impl::on_event, &default_binding, nullptr, nullptr, seed->data(),
                               picoquic_current_time(), nullptr, nullptr, nullptr, 0);
    if (quic == nullptr) {
        failure = "cannot create the QUIC context: " + config.identity.certificate_file + " or " + config.identity.key_file + " is unreadable";
        return;
    }
    picoquic_set_alpn_select_fn_v2(quic, &any_davinci_version);
    refresh_interfaces();
    picoquic_enable_path_callbacks_default(quic, 1);
    verifier = std::make_unique<quic::PeerVerifier>(config.accept_peer);
    picoquic_set_verify_certificate_callback(quic, verifier->verifier(), nullptr);
    picoquic_set_client_authentication(quic, 1);
    if (config.listen.empty()) picoquic_enforce_client_only(quic, 1);
    const char* algorithm = config.congestion == CongestionControl::Cubic ? "cubic" : config.congestion == CongestionControl::C4 ? "c4" : "bbr";
    if (picoquic_set_default_congestion_algorithm_by_name(quic, algorithm) != 0) {
        failure = std::string("picoquic has no congestion control named ") + algorithm;
        return;
    }
    std::string& options = config.congestion_options; // picoquic keeps the pointer, so the text lives in the config.
    if (options.empty() && config.congestion == CongestionControl::Bbr) options = "R"; // BBR's quick re-probing off (D3).
    picoquic_congestion_algorithm_t const* chosen = picoquic_get_congestion_algorithm(algorithm);
    if (config.probe) chosen = dv_probe_wrap(chosen);
    if (config.probe || !options.empty()) picoquic_set_default_congestion_algorithm_ex(quic, chosen, options.empty() ? nullptr : options.c_str());
    picoquic_set_cookie_mode(quic, 2);
    picoquic_set_packet_train_mode(quic, config.packet_train_mode ? 1 : 0);
    picoquic_set_default_idle_timeout(quic, config.idle_timeout_ms);
    picoquic_set_default_handshake_timeout(quic, std::uint64_t(config.handshake_timeout_ms) * 1000);
    picoquic_set_max_data_control(quic, config.connection_window_bytes);
    picoquic_set_mtu_max(quic, 1500);
    picoquic_set_default_pmtud_policy(quic, picoquic_pmtud_required); // Packets return to full size after losses.
    picoquic_set_default_datagram_priority(quic, kDatagramPriority);
    const picoquic_tp_t* defaults = picoquic_get_default_tp(quic);
    if (defaults != nullptr) {
        picoquic_tp_t parameters;
        std::memcpy(&parameters, defaults, sizeof(parameters));
        parameters.initial_max_data = config.connection_window_bytes;
        parameters.initial_max_stream_data_uni = initial_window();
        parameters.initial_max_streams_uni = 65536; // A stream per record (D1).
        parameters.is_reset_stream_at_enabled = 1; // A cancelled record's stream keeps its preface.
        parameters.initial_max_streams_bidi = 0;
        parameters.max_idle_timeout = config.idle_timeout_ms;
        parameters.max_datagram_frame_size = 1500;
        parameters.max_ack_delay = 1000; // A lone lost packet is noticed fast.
        picoquic_set_default_tp(quic, &parameters);
    }
    send_buffer.resize(std::max<std::size_t>(kPacketBytes, std::size_t(config.max_train_packets) * kPacketBytes));
    start_loop();
}

// Asks the router for the listening port, and runs the loop on the stack's own thread unless the caller steps it.
void QuicStack::Impl::start_loop() {
    if (config.port_mapping.enabled && !listening.empty())
        port_mapper = std::make_unique<quic::PortMapper>(config.port_mapping, sockets[static_cast<std::size_t>(listening.front())]->port());
    if (config.own_thread)
        thread = std::thread([this] {
            quic::name_this_thread("dv-net");
            run();
        });
}

QuicStack::Impl::~Impl() { shutdown(); }

void QuicStack::Impl::shutdown() {
    stop_loop();
    resolver.reset();
    if (quic != nullptr) {
        picoquic_free(quic);
        quic = nullptr;
    }
    links.clear();
    retired.clear();
    sockets.clear();
    poller.reset();
}

void QuicStack::Impl::stop_loop() {
    stopping = true;
    wake();
    if (thread.joinable()) {
        thread.join();
        loop_clock.forget();
    }
    if (quic != nullptr) close_connections();
    port_mapper.reset();
}

// Each link ends its connection as after any drop, so it goes on from its epoch and records once it dials again.
void QuicStack::Impl::pause() {
    if (stopping || !failure.empty()) return;
    stop_loop();
    Lock lock(mutex);
    const std::uint64_t now = picoquic_current_time();
    for (auto& entry : links) {
        Link& link = *entry.second;
        link.failure_reported = true; // A dial cut short is no failure.
        if (link.cnx != nullptr) on_connection_end(link, link.cnx);
        if (link.connection_ended) end_connection(link, now);
        link.answered = false;
        // The machine may be somewhere else by then, so it asks again where its addresses lead, and probes them quickly.
        link.punches = 0;
        link.punch_at_us = 0;
    }
    stalled = {};
    path_sockets.clear();
    listening.clear();
    sockets.clear();
}

void QuicStack::Impl::unpause() {
    if (!stopping) return;
    refresh_interfaces();
    {
        Lock lock(mutex);
        listening.clear(); // An unpause that failed left these.
        sockets.clear();
        failure.clear();
        if (!open_sockets()) return;
        for (auto& entry : links) {
            Link& link = *entry.second;
            link.failure_reported = false;
            link.backoff_ms = config.reconnect_min_ms;
            link.dial_at_us = 0;
        }
    }
    stopping = false;
    start_loop();
}

// Tells every peer that this stack stops, so none waits for its idle timeout. No answer is awaited, and what was not sent yet stays here.
void QuicStack::Impl::close_connections() {
    {
        Lock lock(mutex);
        for (picoquic_cnx_t* cnx = picoquic_get_first_cnx(quic); cnx != nullptr; cnx = picoquic_get_next_cnx(cnx)) picoquic_close(cnx, 0);
    }
    for (const std::uint64_t until = picoquic_current_time() + kGoodbyeUs;;) {
        const bool more = send_pending();
        const std::uint64_t now = picoquic_current_time(); // Read after sending: planning a waiting record makes its connection due only then.
        if (now >= until || (!more && !stalled.active && picoquic_get_next_wake_time(quic, now) > now)) return;
        if (stalled.active) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

void QuicStack::Impl::wake() {
    dirty.store(true);
    if (idle.load() && poller != nullptr) poller->wake();
}

void QuicStack::Impl::run() {
    loop_clock.note_this_thread();
    while (!stopping.load()) step(100000);
    timespec cpu{};
    ::clock_gettime(CLOCK_THREAD_CPUTIME_ID, &cpu);
    Lock lock(mutex);
    counters.loop_cpu_ns = static_cast<std::uint64_t>(cpu.tv_sec) * 1000000000ull + static_cast<std::uint64_t>(cpu.tv_nsec); // The thread's clock ends with it.
}

std::int64_t QuicStack::Impl::next_timer_delay(std::uint64_t now_us, std::int64_t max_wait_us) {
    std::int64_t delay = picoquic_get_next_wake_delay(quic, now_us, max_wait_us);
    for (const auto& entry : links) {
        const Link& link = *entry.second;
        if (!link.inbound && link.cnx == nullptr && link.phase == Phase::Idle && !link.close_requested)
            delay = std::min<std::int64_t>(delay, link.dial_at_us > now_us ? static_cast<std::int64_t>(link.dial_at_us - now_us) : 0);
    }
    if (net_change_at_us != 0) delay = std::min<std::int64_t>(delay, net_change_at_us > now_us ? static_cast<std::int64_t>(net_change_at_us - now_us) : 0);
    for (const auto& entry : links) {
        const Link& link = *entry.second;
        if (link.reach && !(link.session_confirmed && link.answered) && (!link.punch_to.empty() || link.heard.ss_family != AF_UNSPEC))
            delay = std::min<std::int64_t>(delay, link.punch_at_us > now_us ? static_cast<std::int64_t>(link.punch_at_us - now_us) : 0);
    }
    for (const auto& entry : links) {
        const Link& link = *entry.second;
        if (link.progress_out.empty() || link.cnx == nullptr || link.closing || link.control_stream == kNoStream) continue;
        const std::uint64_t due = progress_due_us(link);
        delay = std::min<std::int64_t>(delay, due > now_us ? static_cast<std::int64_t>(due - now_us) : 0);
    }
    if (!path_sockets.empty()) delay = std::min<std::int64_t>(delay, 1000000);
    if (!retired.empty()) delay = std::min<std::int64_t>(delay, 20000);
    return std::max<std::int64_t>(delay, 0);
}

void QuicStack::Impl::note_busy() {
    constexpr std::uint64_t kLongPassNs = 5000000;
    const std::uint64_t now = steady_ns();
    const std::uint64_t pass = woke_ns == 0 ? 0 : now - woke_ns;
    if (pass < kLongPassNs && pass <= busy.longest_ns) return;
    Lock lock(mutex);
    if (pass >= kLongPassNs) ++busy.over_5ms;
    if (pass <= busy.longest_ns) return;
    busy.longest_ns = pass;
    busy.ended_ns = now;
}

void QuicStack::Impl::step(std::int64_t max_wait_us) {
    if (quic == nullptr || stopping.load()) return;
    if (!loop_clock.known()) loop_clock.note_this_thread();
    drive(picoquic_current_time());
    const bool more = send_pending();
    std::int64_t delay;
    std::uint64_t now;
    {
        Lock lock(mutex);
        feed_streams(); // A record that began to go out made room for the next one, which wakes the loop for another pass.
        now = picoquic_current_time();
        delay = more ? 0 : next_timer_delay(now, max_wait_us);
        if (stalled.active && delay < kStalledWaitUs) delay = kStalledWaitUs;
        loop_wake_us = now + static_cast<std::uint64_t>(delay);
        ++counters.loop_iterations;
    }
    if (delay > static_cast<std::int64_t>(kPublishEveryUs) || (delay > 0 && now >= last_publish_us + kPublishEveryUs)) {
        publish_counters();
        last_publish_us = now;
    }
    if (config.stamp_events) note_busy();
    idle.store(true);
    if (dirty.exchange(false)) delay = 0;
    quic::SocketReady ready[quic::Poller::kMaxReady];
    quic::LoopWoken woken;
    const int count = poller->wait(delay, ready, woken);
    idle.store(false);
    if (config.stamp_events) woke_ns = steady_ns();
    if (woken.woken || woken.network) {
        Lock lock(mutex);
        if (woken.woken) ++counters.wakeups;
        if (woken.network) {
            ++counters.network_notices;
            net_change_at_us = picoquic_current_time() + kNetworkSettleUs;
        }
    }
    for (int i = 0; i < count; ++i) {
        quic::UdpSocket* socket = nullptr;
        for (const auto& candidate : sockets)
            if (candidate->fd() == ready[i].fd) socket = candidate.get();
        if (socket == nullptr) continue;
        if (ready[i].errors) on_socket_errors(*socket);
        if (ready[i].writable) flush_stalled();
        if (ready[i].readable) on_readable(*socket);
    }
}

void QuicStack::Impl::on_socket_errors(quic::UdpSocket& socket) {
    socket.receive_errors([](void* context, const quic::UdpError& error) { static_cast<Impl*>(context)->on_network_error(error); }, this);
}

namespace {

const char* describe_unreachable(int error) {
    switch (error) {
    case ECONNREFUSED: return "refused: nothing listens at that port";
    case EHOSTUNREACH: return "unreachable: no route to the host";
    case ENETUNREACH: return "unreachable: no route to the network";
    case EHOSTDOWN: return "unreachable: the host is down";
    case ENETDOWN: return "unreachable: the network is down";
    case EACCES:
    case EPERM: return "unreachable: the network refuses the traffic";
    default: return nullptr;
    }
}

} // namespace

void QuicStack::Impl::on_network_error(const quic::UdpError& error) {
    Lock lock(mutex);
    ++counters.socket_errors;
    const char* reason = describe_unreachable(error.error);
    if (reason == nullptr) return;
    const std::uint64_t now = picoquic_current_time();
    for (auto& entry : links) {
        Link& link = *entry.second;
        sockaddr* peer = nullptr;
        if (link.cnx == nullptr) continue;
        picoquic_get_peer_addr(link.cnx, &peer);
        if (peer == nullptr || peer->sa_family != error.peer.ss_family) continue;
        sockaddr_storage current{};
        std::memcpy(&current, peer, peer->sa_family == AF_INET ? sizeof(sockaddr_in) : sizeof(sockaddr_in6));
        if (!quic::same_address(current, error.peer)) continue;
        ++link.stats.network_errors;
        const std::string text = std::string(reason) + " (" + quic::format_address(error.peer) + ")";
        if (link.session_confirmed || link.inbound) {
            link.stats.last_failure = text;
            sockaddr* local = nullptr;
            picoquic_get_local_addr(link.cnx, &local);
            picoquic_notify_destination_unreachable(link.cnx, now, peer, local, 0, error.error);
            continue;
        }
        on_connection_end(link, link.cnx);
        link.stats.last_failure = text;
        end_connection(link, now);
    }
}

void QuicStack::Impl::on_readable(quic::UdpSocket& socket) {
    socket.receive(
        [](void* context, const quic::UdpDatagram& datagram) { static_cast<Impl*>(context)->incoming(datagram); }, this, 8);
}

void QuicStack::Impl::incoming(const quic::UdpDatagram& datagram) {
    const std::uint8_t* bytes = datagram.data;
    if (datagram.size >= 20 && (bytes[0] & 0xC0) == 0 && bytes[4] == 0x21 && bytes[5] == 0x12 && bytes[6] == 0xA4 && bytes[7] == 0x42) {
        {
            Lock lock(mutex);
            ++counters.probe_packets;
            on_punch(datagram);
        }
        if (config.on_probe_packet)
            config.on_probe_packet(quic::format_address(datagram.peer), std::span<const std::byte>(reinterpret_cast<const std::byte*>(bytes), datagram.size));
        return;
    }
    picoquic_cnx_t* first = no_connection();
    const int result = picoquic_incoming_packet_ex(quic, datagram.data, datagram.size, const_cast<sockaddr*>(reinterpret_cast<const sockaddr*>(&datagram.peer)),
                                                   const_cast<sockaddr*>(reinterpret_cast<const sockaddr*>(&datagram.local)), 0, 0, &first, picoquic_current_time());
    if (first != nullptr) {
        auto* binding = static_cast<Binding*>(picoquic_get_callback_context(first));
        if (binding != nullptr && binding->link != nullptr) {
            Lock lock(mutex);
            Link& link = *binding->link;
            ++link.stats.packets_received;
            link.furthest_state = std::max(link.furthest_state, static_cast<int>(picoquic_get_cnx_state(first)));
            if (result != 0) {
                ++link.incoming_errors;
                link.last_incoming_error = result;
            }
        }
    }
}

bool QuicStack::Impl::transmit(quic::UdpSocket& socket, const std::uint8_t* data, std::size_t size, std::size_t segment, const sockaddr_storage& peer,
                               const sockaddr_storage& source, std::uint8_t tos, std::size_t offset) {
    const quic::UdpSend result = socket.send(data, size, segment, peer, source, tos, offset);
    if (result != quic::UdpSend::WouldBlock) return true;
    stalled.active = true;
    stalled.bytes.assign(data, data + size);
    stalled.offset = offset;
    stalled.segment = segment;
    stalled.peer = peer;
    stalled.source = source;
    stalled.tos = tos;
    stalled.socket = &socket;
    set_writable(socket, true);
    return false;
}

void QuicStack::Impl::flush_stalled() {
    if (!stalled.active) return;
    const quic::UdpSend result = stalled.socket->send(stalled.bytes.data(), stalled.bytes.size(), stalled.segment, stalled.peer, stalled.source, stalled.tos,
                                                      stalled.offset);
    if (result == quic::UdpSend::WouldBlock) return;
    set_writable(*stalled.socket, false);
    stalled.active = false;
    stalled.bytes.clear();
}

bool QuicStack::Impl::send_pending() {
    if (stalled.active) {
        flush_stalled();
        if (stalled.active) return false;
    }
    const bool train = config.gso && !sockets.empty();
    const std::size_t buffer_size = train ? send_buffer.size() : kPacketBytes;
    const std::uint64_t started = picoquic_current_time();
    for (int trains = 0; trains < 256; ++trains) {
        const std::uint64_t now = picoquic_current_time();
        if (now - started > kSendSliceUs) return true;
        picoquic_cnx_t* marked = nullptr; // The connection picoquic serves next, when it has an event staged: its next packet goes alone and marked.
        {
            Lock lock(mutex);
            plan_all(now);
            if (config.events_dscp != config.data_dscp) {
                picoquic_cnx_t* next = picoquic_get_earliest_cnx_to_wake(quic, now);
                const auto* binding = next != nullptr ? static_cast<const Binding*>(picoquic_get_callback_context(next)) : nullptr;
                if (binding != nullptr && binding->link != nullptr && binding->link->has_event_staged) marked = next;
            }
        }
        if (trains > 0 && picoquic_get_next_wake_time(quic, now) > now) return false;
        std::size_t send_length = 0;
        std::size_t segment = 0;
        sockaddr_storage peer{};
        sockaddr_storage source{};
        int interface_index = 0;
        picoquic_connection_id_t connection_id;
        picoquic_cnx_t* last = no_connection();
        const int result = picoquic_prepare_next_packet_ex(quic, now, send_buffer.data(), marked != nullptr ? kPacketBytes : buffer_size, &send_length, &peer, &source,
                                                           &interface_index, &connection_id, &last, train ? &segment : nullptr);
        if (result != 0 || send_length == 0) return false;
        const bool marked_packet = marked != nullptr && last == marked;
        const std::uint8_t tos = static_cast<std::uint8_t>((marked_packet ? config.events_dscp : config.data_dscp) << 2);
        if (last != nullptr) {
            auto* binding = static_cast<Binding*>(picoquic_get_callback_context(last));
            if (binding != nullptr && binding->link != nullptr) {
                Lock lock(mutex);
                Link& link = *binding->link;
                const std::size_t packets = segment ? (send_length + segment - 1) / segment : 1;
                link.stats.packets_sent += packets;
                link.stats.bytes_sent += send_length;
                ++link.stats.sends;
                if (marked_packet) link.stats.marked_packets += packets;
                link.has_event_staged = false;
            }
        }
        quic::UdpSocket* socket = socket_for(peer, source);
        if (socket == nullptr) continue;
        if (!transmit(*socket, send_buffer.data(), send_length, segment, peer, source, tos, 0)) return false;
    }
    return true;
}

} // namespace dv::net
