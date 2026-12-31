#include <picoquic_utils.h>

#include <arpa/inet.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "quic_impl.hpp"

extern "C" void picoquic_reinsert_by_wake_time(picoquic_quic_t* quic, picoquic_cnx_t* cnx, uint64_t next_time); // Not in the public header; a probed path is sent on at the next wake, which an idle connection puts far off.

namespace dv::net {

namespace {

constexpr char kServerName[] = "davinci";
constexpr std::uint64_t kRetireGraceUs = 3000000;
constexpr std::uint64_t kTrackPathEveryUs = 20000; // The connection's addresses are looked at this often, not at every pass of the loop.
constexpr std::uint64_t kPathSocketGraceUs = 3000000; // A socket made for a new path is kept this long before it can be closed as unused.

int ignore_event(picoquic_cnx_t*, std::uint64_t, std::uint8_t*, std::size_t, picoquic_call_back_event_t, void*, void*) { return 0; }

LinkId inbound_link_id(const std::vector<std::byte>& key) {
    const std::string fingerprint = key_fingerprint(key);
    return (std::stoull(fingerprint.substr(0, 16), nullptr, 16) | (std::uint64_t(1) << 63));
}

} // namespace

int QuicStack::Impl::on_event(picoquic_cnx_t* cnx, std::uint64_t stream_id, std::uint8_t* bytes, std::size_t length, picoquic_call_back_event_t event,
                              void* callback_context, void*) {
    Binding* binding = static_cast<Binding*>(callback_context);
    Impl& stack = *binding->impl;
    Lock lock(stack.mutex);
    Link* link = binding->link;
    const bool ending = event == picoquic_callback_close || event == picoquic_callback_application_close || event == picoquic_callback_stateless_reset;
    if (link == nullptr) {
        if (ending) {
            stack.verifier->forget(cnx);
            return 0;
        }
        const bool established = event == picoquic_callback_ready || event == picoquic_callback_stream_data || event == picoquic_callback_stream_fin ||
                                 event == picoquic_callback_datagram;
        if (!established) return 0;
        link = stack.bind_inbound(cnx);
        if (link == nullptr) return 0;
    }
    if (link->cnx != cnx) return 0;
    switch (event) {
    case picoquic_callback_ready: stack.on_ready(*link); break;
    case picoquic_callback_stream_data:
    case picoquic_callback_stream_fin:
        stack.on_stream_data(*link, cnx, stream_id, bytes, length, event == picoquic_callback_stream_fin);
        stack.sort_arrived(*link, true);
        break;
    case picoquic_callback_stream_reset:
        stack.on_stream_reset(*link, cnx, stream_id);
        stack.sort_arrived(*link, true);
        break;
    case picoquic_callback_prepare_to_send: return stack.on_prepare(*link, stream_id, bytes, length);
    case picoquic_callback_datagram: stack.on_datagram(*link, bytes, length); break;
    case picoquic_callback_prepare_datagram: return stack.on_prepare_datagram(*link, bytes, length);
    case picoquic_callback_datagram_acked: stack.on_datagram_done(*link, bytes, length, true); break;
    case picoquic_callback_datagram_lost: stack.on_datagram_done(*link, bytes, length, false); break;
    case picoquic_callback_path_deleted:
        ++link->stats.paths_deleted;
        stack.note_path(*link, "path dropped");
        break;
    case picoquic_callback_close:
    case picoquic_callback_application_close:
    case picoquic_callback_stateless_reset: stack.on_connection_end(*link, cnx); break;
    default: break;
    }
    return 0;
}

QuicStack::Impl::Link* QuicStack::Impl::bind_inbound(picoquic_cnx_t* cnx) {
    if (picoquic_get_cnx_state(cnx) >= picoquic_state_disconnecting) return nullptr;
    const char* offered = picoquic_tls_get_negotiated_alpn(cnx);
    if (offered == nullptr || alpn != offered) {
        verifier->forget(cnx);
        picoquic_close_ex(cnx, kVersionClose, version_reason.c_str());
        return nullptr;
    }
    std::vector<std::byte> key;
    if (!verifier->take_key(cnx, key)) {
        picoquic_close(cnx, 1);
        return nullptr;
    }
    const LinkId id = inbound_link_id(key);
    Link* link = nullptr;
    const auto found = links.find(id);
    if (found != links.end()) {
        link = found->second.get();
        if (link->cnx != nullptr) {
            picoquic_cnx_t* replaced = link->cnx;
            on_connection_end(*link, replaced);
            picoquic_close(replaced, 0);
        }
        if (link->connection_ended) end_connection(*link, picoquic_current_time());
    } else {
        if (links.size() >= config.limits.max_links) {
            picoquic_close(cnx, 3);
            return nullptr;
        }
        link = make_link(id, true);
    }
    link->peer_key = std::move(key);
    link->cnx = cnx;
    link->connection_ready = false;
    link->peer_verified = false;
    link->phase = Phase::Dialing;
    picoquic_set_callback(cnx, &Impl::on_event, &link->binding);
    if (config.bypass_priority_limit) picoquic_set_priority_limit_for_bypass(cnx, config.bypass_priority_limit);
    return link;
}

bool QuicStack::Impl::verify_peer(Link& link) {
    if (link.peer_verified) return true;
    if (!link.inbound && !verifier->take_key(link.cnx, link.peer_key)) {
        picoquic_close(link.cnx, 1);
        return false;
    }
    if (!link.pin.empty() && key_fingerprint(link.peer_key) != link.pin) {
        link.handshake_rejected = true;
        link.ended_error = LinkError::KeyProofFailed;
        picoquic_close(link.cnx, 2);
        return false;
    }
    link.peer_verified = true;
    return true;
}

void QuicStack::Impl::on_ready(Link& link) {
    if (link.connection_ready || !verify_peer(link)) return;
    link.connection_ready = true;
    link.phase = Phase::Connected;
    link.gate_open = !link.had_connection;
    link.had_connection = true;
    link.epoch_adopted = false;
    const picoquic_tp_t* remote = picoquic_get_transport_parameters(link.cnx, 0);
    link.datagram_ok = remote != nullptr && remote->max_datagram_frame_size >= kDatagramBudget;
    link.stats.datagram_max_bytes = link.datagram_ok ? kDatagramBudget : 0;
    picoquic_enable_keep_alive(link.cnx, std::uint64_t(config.idle_timeout_ms) * 1000 / 3);
    read_settings(link);
    link.needs_start = true;
    ++link.stats.connections;
}

void QuicStack::Impl::confirm_session(Link& link) {
    if (link.session_confirmed || !verify_peer(link)) return;
    link.session_confirmed = true;
    link.answered = true;
    link.failure_reported = false;
    link.backoff_ms = config.reconnect_min_ms;
    LinkStatus candidate;
    candidate.kind = LinkStatusKind::Candidate;
    candidate.link = link.id;
    candidate.peer_key = link.peer_key;
    push_status(link, std::move(candidate));
    // Who hears that the link is up may ask at once where it goes.
    track_path(link);
    LinkStatus up;
    up.kind = LinkStatusKind::Up;
    up.link = link.id;
    push_status(link, std::move(up));
    link.up = true;
}

void QuicStack::Impl::on_connection_end(Link& link, picoquic_cnx_t* cnx) {
    if (link.cnx != cnx) return;
    picoquic_set_callback(cnx, &Impl::on_event, &default_binding); // picoquic may report on it after the link is gone.
    link.ended_cnx = cnx;
    link.cnx = nullptr;
    link.connection_ended = true;
    std::uint64_t local = 0;
    std::uint64_t remote = 0;
    std::uint64_t local_application = 0;
    std::uint64_t remote_application = 0;
    picoquic_get_close_reasons(cnx, &local, &remote, &local_application, &remote_application);
    char reasons[160];
    std::snprintf(reasons, sizeof(reasons), "transport local=0x%llx remote=0x%llx, application local=0x%llx remote=0x%llx", static_cast<unsigned long long>(local),
                  static_cast<unsigned long long>(remote), static_cast<unsigned long long>(local_application), static_cast<unsigned long long>(remote_application));
    link.stats.last_close = reasons;
    link.undecided = false;
    if (!link.session_confirmed) {
        if (verifier->take_rejection(cnx)) link.handshake_rejected = true;
        const bool other_version = !link.inbound && remote_application == kVersionClose;
        link.undecided = !link.handshake_rejected && (local == quic::kUndecidedClose || remote == quic::kUndecidedClose);
        link.ended_error = other_version ? LinkError::VersionMismatch
                           : link.handshake_rejected || picoquic_is_handshake_error(local) || picoquic_is_handshake_error(remote) ? LinkError::KeyProofFailed
                                                                                                                                   : LinkError::Unreachable;
        link.stats.last_failure = other_version                                    ? version_refusal(cnx)
                                  : link.undecided                                 ? "a key hook had not answered yet; dialing again for its answer"
                                  : link.ended_error == LinkError::KeyProofFailed ? "the handshake was refused: the peer's key is not accepted"
                                                                                  : "no answer from the peer within the handshake time";
        picoquic_path_quality_t path{};
        picoquic_get_path_quality(cnx, 0, &path);
        char handshake[512];
        std::snprintf(handshake, sizeof(handshake),
                      "; before the session: state=%d after_ms=%llu path_sent=%llu lost=%llu timer_losses=%llu bytes_sent=%llu bytes_received=%llu rtt_us=%llu; "
                      "the link's datagrams sent=%llu received=%llu furthest_state=%d incoming_errors=%d last_incoming_error=0x%x; keys the key thread had not answered "
                      "within its wait, stack-wide=%llu",
                      int(picoquic_get_cnx_state(cnx)), static_cast<unsigned long long>((picoquic_current_time() - picoquic_get_cnx_start_time(cnx)) / 1000),
                      static_cast<unsigned long long>(path.sent), static_cast<unsigned long long>(path.lost), static_cast<unsigned long long>(path.timer_losses),
                      static_cast<unsigned long long>(path.bytes_sent), static_cast<unsigned long long>(path.bytes_received), static_cast<unsigned long long>(path.rtt),
                      static_cast<unsigned long long>(link.stats.packets_sent), static_cast<unsigned long long>(link.stats.packets_received), link.furthest_state,
                      link.incoming_errors, static_cast<unsigned>(link.last_incoming_error), static_cast<unsigned long long>(verifier->undecided()));
        link.stats.last_close += handshake;
    }
    link.stats.key_refused = !link.inbound && (remote_application == kRefusedClose || (!link.session_confirmed && remote == kRefusedHandshake));
    if (!link.stats.key_refused) return;
    link.ended_error = LinkError::KeyProofFailed;
    link.stats.last_failure = "the peer refused this machine's key: this machine is not paired with it";
}

// What a dialer reports when a listener turned it away for its network version: the listener's version and commit from its close reason, then its own.
std::string QuicStack::Impl::version_refusal(picoquic_cnx_t* cnx) const {
    const char* reason = picoquic_get_remote_error_reason(cnx);
    std::string theirs;
    for (const char* c = reason; c != nullptr && *c != '\0' && theirs.size() < 120; ++c) theirs.push_back(*c >= 0x20 && *c < 0x7f ? *c : '?');
    if (theirs.empty()) theirs = "another DaVinci network version";
    return "the peer runs " + theirs + "; this machine runs DaVinci network version " + std::to_string(config.network_version) + ", commit " + config.commit;
}

void QuicStack::Impl::end_connection(Link& link, std::uint64_t now_us) {
    link.connection_ended = false;
    picoquic_cnx_t* ended = link.ended_cnx;
    link.ended_cnx = nullptr;
    if (ended != nullptr) {
        verifier->forget(ended);
        if (!link.inbound) picoquic_delete_cnx(ended);
    }
    const bool refused = link.session_confirmed && link.stats.key_refused;
    const bool established = link.session_confirmed && !refused;
    link.connection_ready = false;
    link.closing = false;
    link.session_confirmed = false;
    link.peer_verified = false;
    link.gate_open = false;
    link.epoch_adopted = false;
    link.resume_to_send = false;
    link.needs_start = false;
    reset_transmit_state(link);
    reset_receive_state(link);
    if (link.up) {
        link.up = false;
        LinkStatus down;
        down.kind = LinkStatusKind::Down;
        down.link = link.id;
        push_status(link, std::move(down));
    }
    const bool turned_away = !established && link.ended_error != LinkError::Unreachable;
    link.answered = link.answered && turned_away; // A peer that turns this side away is there: only the wait brings the next attempt.
    if (link.reach && established) {
        link.punches = 0;
        link.punch_at_us = 0;
    } else if (link.reach && !link.inbound && !turned_away && quic::same_address(link.peer, link.heard)) {
        link.heard = {}; // The address it heard the peer from failed; the next attempt goes to the endpoints, or wherever the peer is heard next.
    }
    link.phase = Phase::Idle;
    if (link.inbound) return;
    if (established) {
        link.backoff_ms = config.reconnect_min_ms;
        link.failure_reported = false;
    } else if (!link.undecided) {
        if (!link.failure_reported || link.stats.key_refused) push_error(link, link.ended_error);
        link.failure_reported = true;
        link.backoff_ms = refused ? config.reconnect_max_ms : std::min<std::uint32_t>(std::max<std::uint32_t>(link.backoff_ms, 1) * 2, config.reconnect_max_ms);
    }
    if (link.handshake_rejected && !link.reach) link.phase = Phase::Failed; // A reach keeps trying: another of the peer's addresses may be the peer.
    // A key hook still deciding is no failure: the next attempt comes soon for its answer, and leaves the wait after a refusal as long as it was.
    link.dial_at_us = now_us + std::uint64_t(link.undecided ? config.reconnect_min_ms : link.backoff_ms) * 1000;
}

void QuicStack::Impl::dial_failed(Link& link, std::uint64_t now_us, const char* why) {
    link.stats.last_failure = why;
    if (!link.failure_reported) push_error(link, LinkError::Unreachable);
    link.failure_reported = true;
    link.backoff_ms = std::min<std::uint32_t>(std::max<std::uint32_t>(link.backoff_ms, 1) * 2, config.reconnect_max_ms);
    link.dial_at_us = now_us + std::uint64_t(link.backoff_ms) * 1000;
}

// A host name is resolved again before every dial, off the loop; false until the answer is in.
bool QuicStack::Impl::resolve_peer(Link& link, std::uint64_t now_us) {
    if (link.host.empty()) return true;
    if (link.resolution == Resolution::Idle) {
        link.resolution = Resolution::Pending;
        link.resolve_ticket = ++resolve_tickets;
        resolver->submit(link.host, [this, id = link.id, ticket = link.resolve_ticket](std::vector<std::string> addresses) { on_resolved(id, ticket, std::move(addresses)); });
    }
    if (link.resolution == Resolution::Pending) {
        link.dial_at_us = now_us + 50000;
        return false;
    }
    const bool failed = link.resolution == Resolution::Failed;
    link.resolution = Resolution::Idle;
    if (failed) {
        dial_failed(link, now_us, "the host name does not resolve");
        return false;
    }
    const std::string& text = link.resolved[link.resolved_next++ % link.resolved.size()];
    const std::string address = (text.find(':') != std::string::npos ? "[" + text + "]" : text) + ":" + std::to_string(link.port);
    if (!quic::parse_address(address, link.peer)) {
        dial_failed(link, now_us, "the resolver returned something that is not an address");
        return false;
    }
    return true;
}

void QuicStack::Impl::on_resolved(std::uint64_t id, std::uint64_t ticket, std::vector<std::string> addresses) {
    {
        Lock lock(mutex);
        const auto found = links.find(id);
        if (found == links.end()) return;
        Link& link = *found->second;
        if (link.resolve_ticket != ticket || link.resolution != Resolution::Pending) return;
        link.resolved = std::move(addresses);
        link.resolution = link.resolved.empty() ? Resolution::Failed : Resolution::Ready;
        link.dial_at_us = 0;
    }
    wake();
}

void QuicStack::Impl::start_dial(Link& link, std::uint64_t now_us) {
    if (link.reach && link.resolution == Resolution::Idle) choose_endpoint(link);
    if (!resolve_peer(link, now_us)) return;
    quic::UdpSocket* socket = dial_socket(link.peer.ss_family);
    picoquic_cnx_t* cnx = nullptr;
    if (socket != nullptr)
        cnx = picoquic_create_cnx(quic, picoquic_null_connection_id, picoquic_null_connection_id, reinterpret_cast<sockaddr*>(&link.peer), now_us, 0,
                                  kServerName, alpn.c_str(), 1);
    if (cnx == nullptr) {
        dial_failed(link, now_us, "the connection could not be created");
        return;
    }
    picoquic_set_callback(cnx, &Impl::on_event, &link.binding);
    if (config.bypass_priority_limit) picoquic_set_priority_limit_for_bypass(cnx, config.bypass_priority_limit);
    if (!link.pin.empty()) verifier->expect(cnx, link.pin);
    link.cnx = cnx;
    link.phase = Phase::Dialing;
    link.connection_ready = false;
    link.connection_ended = false;
    link.handshake_rejected = false;
    if (picoquic_start_client_cnx(cnx) < 0) {
        link.cnx = nullptr;
        verifier->forget(cnx);
        picoquic_delete_cnx(cnx);
        link.phase = Phase::Idle;
        link.dial_at_us = now_us + std::uint64_t(config.reconnect_max_ms) * 1000;
    }
}

// A dialing reach tries where it last heard the peer from, else its endpoints in turn.
void QuicStack::Impl::choose_endpoint(Link& link) {
    if (link.heard.ss_family != AF_UNSPEC) {
        link.peer = link.heard;
        link.host.clear();
        return;
    }
    if (link.endpoints.empty()) return;
    sockaddr_storage address{};
    std::string host;
    std::uint16_t port = 0;
    if (!parse_endpoint(link.endpoints[link.next_endpoint++ % link.endpoints.size()], address, host, port)) return;
    link.peer = address;
    link.host = std::move(host);
    link.port = port;
}

// Probes every address the peer may be at from this stack's own port, so the routers on the way let its connection through; quick at first, then once a second.
void QuicStack::Impl::punch(Link& link, std::uint64_t now_us) {
    // Where an IPv4 address leads over IPv6 is probed once that is known.
    const auto also_probe = [this, id = link.id](const sockaddr_storage& over_ipv6) {
        Lock lock(mutex);
        const auto found = links.find(id);
        if (found == links.end()) return;
        std::vector<sockaddr_storage>& all = found->second->punch_to;
        if (std::any_of(all.begin(), all.end(), [&](const sockaddr_storage& to) { return quic::same_address(to, over_ipv6); })) return;
        all.push_back(over_ipv6);
        found->second->punch_at_us = 0;
        wake();
    };
    for (const sockaddr_storage& to : link.punch_to) {
        send_punch(to, false);
        if (link.punches == 0 && !link.inbound && to.ss_family == AF_INET) resolver->translate(to, also_probe);
    }
    const bool heard_elsewhere = std::none_of(link.punch_to.begin(), link.punch_to.end(), [&](const sockaddr_storage& to) { return quic::same_address(to, link.heard); });
    if (link.heard.ss_family != AF_UNSPEC && heard_elsewhere) send_punch(link.heard, false);
    ++link.punches;
    link.punch_at_us = now_us + (link.punches < kFastPunches ? kPunchEveryUs : kSlowPunchEveryUs);
}

// A STUN binding request or answer that carries the start of this stack's key hash as its transaction id.
void QuicStack::Impl::send_punch(const sockaddr_storage& to, bool answer) {
    std::uint8_t packet[kPunchBytes] = {static_cast<std::uint8_t>(answer ? 0x01 : 0x00), 0x01, 0x00, 0x00, 0x21, 0x12, 0xA4, 0x42};
    std::memcpy(packet + 8, own_tag.data(), own_tag.size());
    quic::UdpSocket* socket = dial_socket(to.ss_family);
    if (socket == nullptr) return;
    // A refusal of an earlier packet, to another address, fails the next send once.
    std::size_t offset = 0;
    for (int tries = 0; tries < 2 && socket->send(packet, sizeof(packet), 0, to, sockaddr_storage{}, 0, offset) == quic::UdpSend::Failed; ++tries) {}
}

// A probe: a request is answered at once, and where a peer this stack reaches sent it from is where that peer can be dialed. A stack that listens answers any machine, whose dial it would answer too, and keeps nothing of one it does not reach.
void QuicStack::Impl::on_punch(const quic::UdpDatagram& datagram) {
    if (datagram.size < kPunchBytes) return;
    const std::uint8_t* bytes = datagram.data;
    const bool request = bytes[0] == 0x00 && bytes[1] == 0x01;
    if (!request && !(bytes[0] == 0x01 && bytes[1] == 0x01)) return;
    for (auto& entry : links) {
        Link& link = *entry.second;
        if (!link.reach || std::memcmp(link.peer_tag.data(), bytes + 8, kPunchTagBytes) != 0) continue;
        if (request) send_punch(datagram.peer, true);
        heard_from(link, datagram.peer);
        return;
    }
    if (request && !listening.empty()) send_punch(datagram.peer, true);
}

// A dialing side whose attempt has not reached the peer moves it to the first address the peer is heard from, and an idle one dials there now; other addresses wait until that attempt ends, unless they are named before that one. A connection on another network than before is dialed anew where the peer is heard first, unless that is where it is.
void QuicStack::Impl::heard_from(Link& link, const sockaddr_storage& from) {
    const auto place = [&](const sockaddr_storage& address) {
        return std::find_if(link.punch_to.begin(), link.punch_to.end(), [&](const sockaddr_storage& to) { return quic::same_address(to, address); });
    };
    if (link.answered && (link.session_confirmed || place(from) >= place(link.heard))) return;
    // After a change of network the address named first has the first round of probes to itself, as at home a router that turns traffic round may answer sooner.
    if (link.session_confirmed && link.punches < 2 && place(from) != link.punch_to.begin()) return;
    if (link.session_confirmed && !quic::same_address(from, link.path_peer)) {
        if (link.cnx != nullptr) on_connection_end(link, link.cnx);
        end_connection(link, picoquic_current_time());
    }
    link.answered = !link.inbound;
    if (quic::same_address(link.heard, from)) return;
    link.heard = from;
    link.punches = 0;
    if (link.inbound || link.connection_ready || link.closing) return;
    if (link.cnx == nullptr) {
        if (link.phase == Phase::Idle) link.dial_at_us = 0;
        return;
    }
    sockaddr* peer = nullptr;
    picoquic_get_peer_addr(link.cnx, &peer);
    if (peer != nullptr && peer->sa_family == from.ss_family) {
        sockaddr_storage current{};
        std::memcpy(&current, peer, quic::address_size(from));
        if (quic::same_address(current, from)) return;
    }
    picoquic_cnx_t* dropped = link.cnx;
    picoquic_set_callback(dropped, &ignore_event, nullptr); // Deleting it reports its close at once, while this thread holds the stack's lock.
    verifier->forget(dropped);
    link.cnx = nullptr;
    picoquic_delete_cnx(dropped);
    link.phase = Phase::Idle;
    link.resolution = Resolution::Idle;
    link.dial_at_us = 0;
    note_path(link, "dialing where the peer was heard: " + quic::format_address(from));
}

void QuicStack::Impl::start_session(Link& link) {
    link.needs_start = false;
    std::vector<std::byte> bytes(wire::kMaxPreface);
    wire::Preface preface;
    preface.kind = wire::StreamKind::Control;
    bytes.resize(wire::put_preface(bytes.data(), preface));
    wire::Hello hello;
    hello.epoch = link.epoch;
    hello.channel_slots = link.sender->channel_slots();
    wire::append_hello(bytes, hello);
    link.control_stream = picoquic_get_next_local_stream_id(link.cnx, 1);
    picoquic_add_to_stream(link.cnx, link.control_stream, reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size(), 0);
    picoquic_set_stream_priority(link.cnx, link.control_stream, kControlPriority);
}

// Probes the connection's peer from another source address; the new path replaces the old one when the peer has answered on it.
bool QuicStack::Impl::probe_from(Link& link, const sockaddr_storage& source, std::uint64_t now_us) {
    sockaddr* peer = nullptr;
    picoquic_get_peer_addr(link.cnx, &peer);
    if (peer == nullptr || peer->sa_family != source.ss_family) return false;
    quic::UdpSocket* socket = socket_for_source(source);
    if (socket == nullptr) {
        link.stats.last_probe_result = -1;
        return false;
    }
    sockaddr_storage local = source;
    quic::set_port(local, socket->port());
    link.stats.last_probe_local = quic::format_address(local);
    const int result = picoquic_probe_new_path(link.cnx, peer, reinterpret_cast<const sockaddr*>(&local), now_us);
    link.stats.last_probe_result = result;
    if (result != 0) return false;
    picoquic_reinsert_by_wake_time(quic, link.cnx, now_us);
    ++link.stats.migrations;
    return true;
}

void QuicStack::Impl::do_migrate(Link& link, std::uint64_t now_us) {
    const std::string address = link.migrate_request.find(':') == std::string::npos ? link.migrate_request + ":0" : "[" + link.migrate_request + "]:0";
    link.migrate_request.clear();
    sockaddr_storage local{};
    if (quic::parse_address(address, local)) probe_from(link, local, now_us);
}

// After the system's addresses or routes changed: if the source address now used to reach the peer is not the connection's, move the connection to it. From another network the peer may only be reached at another of its addresses, so all are probed again; and so they are when a faster card leads to one of them.
void QuicStack::Impl::follow_network(Link& link, std::uint64_t now_us) {
    if (link.inbound || link.cnx == nullptr || !link.connection_ready) return;
    sockaddr* peer = nullptr;
    sockaddr* current = nullptr;
    picoquic_get_peer_addr(link.cnx, &peer);
    picoquic_get_local_addr(link.cnx, &current);
    if (peer == nullptr || current == nullptr) return;
    sockaddr_storage peer_address{};
    sockaddr_storage current_address{};
    std::memcpy(&peer_address, peer, peer->sa_family == AF_INET ? sizeof(sockaddr_in) : sizeof(sockaddr_in6));
    std::memcpy(&current_address, current, current->sa_family == AF_INET ? sizeof(sockaddr_in) : sizeof(sockaddr_in6));
    sockaddr_storage source{};
    const bool leads_there = quic::source_for(peer_address, source);
    const bool moved = !quic::is_wildcard(current_address) && !(leads_there && quic::same_ip(source, current_address));
    if (!moved && !faster_named(link)) return;
    link.answered = false;
    link.punches = 0;
    link.punch_at_us = 0;
    if (moved && leads_there && probe_from(link, source, now_us)) ++link.stats.network_changes;
}

void QuicStack::Impl::track_path(Link& link) {
    sockaddr* local = nullptr;
    sockaddr* peer = nullptr;
    picoquic_get_local_addr(link.cnx, &local);
    picoquic_get_peer_addr(link.cnx, &peer);
    if (local == nullptr || peer == nullptr) return;
    sockaddr_storage local_address{};
    sockaddr_storage peer_address{};
    std::memcpy(&local_address, local, local->sa_family == AF_INET ? sizeof(sockaddr_in) : sizeof(sockaddr_in6));
    std::memcpy(&peer_address, peer, peer->sa_family == AF_INET ? sizeof(sockaddr_in) : sizeof(sockaddr_in6));
    if (quic::same_address(local_address, link.path_local) && quic::same_address(peer_address, link.path_peer)) return;
    if (link.path_local.ss_family != AF_UNSPEC && !quic::is_wildcard(link.path_local)) ++link.stats.path_switches;
    link.path_local = local_address;
    link.path_peer = peer_address;
    link.stats.local_path = quic::format_address(local_address);
    link.stats.peer_path = quic::format_address(peer_address);
    note_path(link, link.stats.local_path + " > " + link.stats.peer_path);
}

void QuicStack::Impl::note_path(Link& link, const std::string& what) {
    constexpr std::size_t kHistoryBytes = 600;
    link.stats.path_history += std::to_string(picoquic_current_time() / 1000) + " " + what + "; ";
    if (link.stats.path_history.size() > kHistoryBytes) link.stats.path_history.erase(0, link.stats.path_history.size() - kHistoryBytes);
}

void QuicStack::Impl::reap_path_sockets(std::uint64_t now_us) {
    if (path_sockets.empty() || now_us < reaped_at_us + 1000000) return;
    reaped_at_us = now_us;
    for (auto it = path_sockets.begin(); it != path_sockets.end();) {
        bool used = it->created_us + kPathSocketGraceUs > now_us || (stalled.active && stalled.socket == it->socket);
        for (const auto& entry : links) {
            sockaddr* local = nullptr;
            if (used || entry.second->cnx == nullptr) continue;
            picoquic_get_local_addr(entry.second->cnx, &local);
            if (local == nullptr) continue;
            sockaddr_storage address{};
            std::memcpy(&address, local, local->sa_family == AF_INET ? sizeof(sockaddr_in) : sizeof(sockaddr_in6));
            used = quic::same_ip(address, it->socket->local()) && address.ss_family == it->socket->family() &&
                   (it->socket->port() == ntohs(address.ss_family == AF_INET ? reinterpret_cast<sockaddr_in*>(&address)->sin_port
                                                                              : reinterpret_cast<sockaddr_in6*>(&address)->sin6_port));
        }
        if (used) {
            ++it;
            continue;
        }
        counters.last_reaped_age_us = now_us > it->created_us ? now_us - it->created_us : 0;
        counters.last_reaped_sent = it->socket->counters().segments_sent;
        counters.last_reaped_received = it->socket->counters().datagrams_received;
        const quic::UdpSocket* gone = it->socket;
        it = path_sockets.erase(it);
        sockets.erase(std::remove_if(sockets.begin(), sockets.end(), [gone](const std::unique_ptr<quic::UdpSocket>& s) { return s.get() == gone; }), sockets.end());
        ++counters.sockets_closed;
    }
}

void QuicStack::Impl::drive_link(Link& link, std::uint64_t now_us) {
    if (link.connection_ended) end_connection(link, now_us);
    if (link.reach && !(link.session_confirmed && link.answered) && now_us >= link.punch_at_us) punch(link, now_us);
    if (link.cnx == nullptr) {
        if (!link.inbound && link.phase == Phase::Idle && !link.close_requested && now_us >= link.dial_at_us) start_dial(link, now_us);
        return;
    }
    if (link.violation_pending) {
        link.violation_pending = false;
        violation(link, link.violation_text.c_str());
        return;
    }
    if (link.break_request) {
        link.break_request = false;
        link.closing = true;
        picoquic_close(link.cnx, 77);
        return;
    }
    if (link.closing) return;
    if (!link.migrate_request.empty() && link.connection_ready) do_migrate(link, now_us);
    if (network_changed) follow_network(link, now_us);
    if (link.connection_ready && now_us >= link.track_at_us) {
        link.track_at_us = now_us + kTrackPathEveryUs;
        track_path(link);
    }
    if (link.needs_start) start_session(link);
    if (link.control_stream != kNoStream) {
        sort_arrived(link, true); // What the carrier had no room for, or the step's reading brought up.
        send_control(link, now_us);
        grant_credit(link, now_us);
    }
}

void QuicStack::Impl::drive(std::uint64_t now_us) {
    network_changed = net_change_at_us != 0 && now_us >= net_change_at_us;
    if (network_changed) {
        net_change_at_us = 0;
        refresh_interfaces();
    }
    Lock lock(mutex);
    for (const ProbeOut& probe : probes) {
        quic::UdpSocket* socket = socket_for(probe.peer, sockaddr_storage{});
        std::size_t offset = 0;
        if (socket != nullptr)
            socket->send(reinterpret_cast<const std::uint8_t*>(probe.bytes.data()), probe.bytes.size(), 0, probe.peer, sockaddr_storage{}, 0, offset);
    }
    probes.clear();
    for (auto& entry : links) drive_link(*entry.second, now_us);
    feed_streams();
    network_changed = false;
    reap_path_sockets(now_us);
    teardown_retired(now_us);
}

void QuicStack::Impl::teardown_retired(std::uint64_t now_us) {
    for (auto it = retired.begin(); it != retired.end();) {
        Link& link = **it;
        if (link.connection_ended) {
            link.connection_ended = false;
            picoquic_cnx_t* ended = link.ended_cnx;
            link.ended_cnx = nullptr;
            if (ended != nullptr) {
                verifier->forget(ended);
                if (!link.inbound) picoquic_delete_cnx(ended);
            }
        }
        if (link.cnx != nullptr) {
            if (!link.close_sent) {
                link.close_sent = true;
                link.retired_at_us = now_us;
                picoquic_close(link.cnx, link.close_code);
            } else if (now_us - link.retired_at_us > kRetireGraceUs) {
                picoquic_close_immediate(link.cnx);
                link.retired_at_us = now_us;
            }
            ++it;
            continue;
        }
        it = retired.erase(it);
    }
}

} // namespace dv::net
