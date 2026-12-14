#include <picoquic_utils.h>

#include <algorithm>
#include <cstring>

#include "quic_impl.hpp"

namespace dv::net {

namespace {

constexpr char kServerName[] = "davinci";
constexpr std::uint64_t kRetireGraceUs = 3000000;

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
    case picoquic_callback_stream_fin: stack.on_stream_data(*link, cnx, stream_id, bytes, length); break;
    case picoquic_callback_stream_reset: stack.on_stream_reset(*link, cnx, stream_id); break;
    case picoquic_callback_prepare_to_send: return stack.on_prepare(*link, stream_id, bytes, length);
    case picoquic_callback_datagram: stack.on_datagram(*link, bytes, length); break;
    case picoquic_callback_prepare_datagram: return stack.on_prepare_datagram(*link, bytes, length);
    case picoquic_callback_datagram_acked: stack.on_datagram_done(*link, bytes, length, true); break;
    case picoquic_callback_datagram_lost: stack.on_datagram_done(*link, bytes, length, false); break;
    case picoquic_callback_close:
    case picoquic_callback_application_close:
    case picoquic_callback_stateless_reset: stack.on_connection_end(*link, cnx); break;
    default: break;
    }
    return 0;
}

QuicStack::Impl::Link* QuicStack::Impl::bind_inbound(picoquic_cnx_t* cnx) {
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
            picoquic_set_callback(link->cnx, &Impl::on_event, &default_binding);
            on_connection_end(*link, link->cnx);
            end_connection(*link, picoquic_current_time());
        }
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
    link.cap.reset();
    const picoquic_tp_t* remote = picoquic_get_transport_parameters(link.cnx, 0);
    link.datagram_ok = remote != nullptr && remote->max_datagram_frame_size >= kDatagramBudget;
    link.stats.datagram_max_bytes = link.datagram_ok ? kDatagramBudget : 0;
    picoquic_enable_keep_alive(link.cnx, std::uint64_t(config.idle_timeout_ms) * 1000 / 3);
    link.needs_start = true;
    ++link.stats.connections;
}

void QuicStack::Impl::confirm_session(Link& link) {
    if (link.session_confirmed || !verify_peer(link)) return;
    link.session_confirmed = true;
    link.failure_reported = false;
    link.backoff_ms = config.reconnect_min_ms;
    LinkStatus candidate;
    candidate.kind = LinkStatusKind::Candidate;
    candidate.link = link.id;
    candidate.peer_key = link.peer_key;
    push_status(link, std::move(candidate));
    LinkStatus up;
    up.kind = LinkStatusKind::Up;
    up.link = link.id;
    push_status(link, std::move(up));
    link.up = true;
}

void QuicStack::Impl::on_connection_end(Link& link, picoquic_cnx_t* cnx) {
    if (link.cnx != cnx) return;
    link.ended_cnx = cnx;
    link.cnx = nullptr;
    link.connection_ended = true;
    if (!link.session_confirmed) {
        std::uint64_t local = 0;
        std::uint64_t remote = 0;
        std::uint64_t local_application = 0;
        std::uint64_t remote_application = 0;
        picoquic_get_close_reasons(cnx, &local, &remote, &local_application, &remote_application);
        if (verifier->take_rejection(cnx)) link.handshake_rejected = true;
        link.ended_error = link.handshake_rejected || picoquic_is_handshake_error(local) || picoquic_is_handshake_error(remote) ? LinkError::KeyProofFailed
                                                                                                                                 : LinkError::Unreachable;
    }
}

void QuicStack::Impl::end_connection(Link& link, std::uint64_t now_us) {
    link.connection_ended = false;
    picoquic_cnx_t* ended = link.ended_cnx;
    link.ended_cnx = nullptr;
    if (ended != nullptr) {
        verifier->forget(ended);
        if (!link.inbound) picoquic_delete_cnx(ended);
    }
    const bool established = link.session_confirmed;
    link.connection_ready = false;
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
    link.phase = Phase::Idle;
    if (link.inbound) return;
    if (established) {
        link.backoff_ms = config.reconnect_min_ms;
        link.failure_reported = false;
    } else {
        if (!link.failure_reported) push_error(link, link.ended_error);
        link.failure_reported = true;
        link.backoff_ms = std::min<std::uint32_t>(std::max<std::uint32_t>(link.backoff_ms, 1) * 2, config.reconnect_max_ms);
    }
    if (link.handshake_rejected) link.phase = Phase::Failed;
    link.dial_at_us = now_us + std::uint64_t(link.backoff_ms) * 1000;
}

void QuicStack::Impl::start_dial(Link& link, std::uint64_t now_us) {
    quic::UdpSocket* socket = dial_socket(link.peer.ss_family);
    picoquic_cnx_t* cnx = nullptr;
    if (socket != nullptr)
        cnx = picoquic_create_cnx(quic, picoquic_null_connection_id, picoquic_null_connection_id, reinterpret_cast<sockaddr*>(&link.peer), now_us, 0,
                                  kServerName, config.alpn.c_str(), 1);
    if (cnx == nullptr) {
        if (!link.failure_reported) push_error(link, LinkError::Unreachable);
        link.failure_reported = true;
        link.backoff_ms = std::min<std::uint32_t>(std::max<std::uint32_t>(link.backoff_ms, 1) * 2, config.reconnect_max_ms);
        link.dial_at_us = now_us + std::uint64_t(link.backoff_ms) * 1000;
        return;
    }
    picoquic_set_callback(cnx, &Impl::on_event, &link.binding);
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

void QuicStack::Impl::do_migrate(Link& link, std::uint64_t now_us) {
    const std::string address = link.migrate_request.find(':') == std::string::npos ? link.migrate_request + ":0" : "[" + link.migrate_request + "]:0";
    link.migrate_request.clear();
    sockaddr_storage local{};
    if (!quic::parse_address(address, local) || local.ss_family != link.peer.ss_family) return;
    quic::UdpSocket* socket = socket_on(local);
    if (socket == nullptr) return;
    if (picoquic_probe_new_path(link.cnx, reinterpret_cast<sockaddr*>(&link.peer), reinterpret_cast<const sockaddr*>(&socket->local()), now_us) == 0)
        ++link.stats.migrations;
}

void QuicStack::Impl::drive_link(Link& link, std::uint64_t now_us) {
    if (link.connection_ended) end_connection(link, now_us);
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
        picoquic_close(link.cnx, 77);
        return;
    }
    if (!link.migrate_request.empty() && link.connection_ready) do_migrate(link, now_us);
    if (link.needs_start) start_session(link);
    if (link.control_stream != kNoStream) {
        send_control(link);
        grant_credit(link);
    }
}

void QuicStack::Impl::drive(std::uint64_t now_us) {
    Lock lock(mutex);
    for (const ProbeOut& probe : probes) {
        quic::UdpSocket* socket = socket_for(probe.peer, sockaddr_storage{});
        std::size_t offset = 0;
        if (socket != nullptr)
            socket->send(reinterpret_cast<const std::uint8_t*>(probe.bytes.data()), probe.bytes.size(), 0, probe.peer, sockaddr_storage{}, 0, offset);
    }
    probes.clear();
    for (auto& entry : links) drive_link(*entry.second, now_us);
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
                picoquic_close(link.cnx, 0);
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
