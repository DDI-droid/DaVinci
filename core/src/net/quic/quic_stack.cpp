#include "davinci/net/quic/quic_stack.hpp"
#include "davinci/net/quic/quic_testing.hpp"

#include <time.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <random>

#include "davinci/base.hpp"
#include "davinci/net/links.hpp"
#include "quic_impl.hpp"

namespace dv::net {

namespace {

const QueueLimits& checked(const QueueLimits& limits) {
    const LimitProblem problem = check_limits(limits);
    DV_CHECK(problem == LimitProblem::None, "invalid network queue limits: %s", limit_problem_name(problem));
    DV_CHECK(limits.data.chunk_bytes_per_link / 2 / limits.data.records_per_link >= kMinRecordWindow,
             "invalid network queue limits: data.chunk_bytes_per_link / 2 gives each of data.records_per_link records under %zu bytes, a preface and one frame",
             kMinRecordWindow);
    return limits;
}

LinkStatus failure_status(LinkId link, const RecordFailure& failure) {
    LinkStatus status;
    status.kind = LinkStatusKind::RecordFailed;
    status.link = link;
    status.error = failure.error;
    status.record = failure.id;
    status.traffic = failure.traffic;
    status.channel = failure.channel;
    return status;
}

} // namespace

bool parse_endpoint(const std::string& text, sockaddr_storage& address, std::string& host, std::uint16_t& port) {
    if (quic::parse_address(text, address)) return true;
    const std::size_t colon = text.rfind(':');
    if (colon == std::string::npos || colon == 0 || colon + 1 >= text.size()) return false;
    const std::string name = text.substr(0, colon);
    for (const unsigned char c : name)
        if (!std::isalnum(c) && c != '-' && c != '.' && c != '_') return false;
    char* end = nullptr;
    const unsigned long value = std::strtoul(text.c_str() + colon + 1, &end, 10);
    if (*end != '\0' || value == 0 || value > 65535) return false;
    host = name;
    port = static_cast<std::uint16_t>(value);
    return true;
}

namespace {

std::uint32_t room_ceiling(const QueueLimits& limits) {
    return static_cast<std::uint32_t>(std::min<std::uint64_t>(4 * std::uint64_t(limits.max_send_unit_bytes), std::numeric_limits<std::uint32_t>::max()));
}

int hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool valid_key(const std::string& key) { return key.size() == 64 && std::all_of(key.begin(), key.end(), [](char c) { return hex_digit(c) >= 0; }); }

void tag_of(const std::string& key, std::array<std::uint8_t, kPunchTagBytes>& tag) {
    if (!valid_key(key)) return;
    for (std::size_t i = 0; i < tag.size(); ++i) tag[i] = static_cast<std::uint8_t>((hex_digit(key[2 * i]) << 4) | hex_digit(key[2 * i + 1]));
}

std::string lowercase(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return text;
}

} // namespace

#ifndef DV_COMMIT
#define DV_COMMIT ""
#endif

const char* build_commit() { return DV_COMMIT[0] != '\0' ? DV_COMMIT : "unknown"; }

QuicStack::QuicStack(QuicConfig config) : impl_(std::make_unique<Impl>(std::move(config))) {}
QuicStack::~QuicStack() = default;

IntentResult QuicStack::apply(const LinkIntent& intent) { return impl_->apply(intent); }
std::size_t QuicStack::poll_status(std::span<LinkStatus> into) { return impl_->poll_status(into); }
SendResult QuicStack::send(LinkId link, std::span<const Record> records) { return impl_->send(link, records); }
ReceiveResult QuicStack::receive(LinkId link, std::span<RecordFragment> into) { return impl_->receive(link, into); }
std::vector<std::string> QuicStack::local_addresses() const { return impl_->local_addresses(); }
std::optional<std::string> QuicStack::external_address() const { return impl_->external_address(); }
std::optional<QuicLinkStats> QuicStack::link_stats(LinkId link) const { return impl_->link_stats(link); }
QuicTotals QuicStack::totals() const { return impl_->totals(); }
std::vector<QuicSocketStats> QuicStack::socket_stats() const { return impl_->socket_stats(); }
bool QuicStack::migrate(LinkId link, const std::string& local_ip) { return impl_->migrate(link, local_ip); }
void QuicStack::step(std::chrono::microseconds max_wait) { impl_->step(max_wait.count()); }
void QuicStack::carry_streams(StreamCarrier* carrier) { impl_->carry_streams(carrier); }
void QuicStack::wake() { impl_->wake(); }
void QuicStack::pause() { impl_->pause(); }
void QuicStack::unpause() { impl_->unpause(); }
const std::string& QuicStack::error() const { return impl_->failure; }
std::string QuicStack::warning() const {
    QuicStack::Impl::Lock lock(impl_->mutex);
    return impl_->warning_text;
}
bool QuicStack::send_probe(const std::string& peer, std::span<const std::byte> packet) { return impl_->send_probe(peer, packet); }
IntentResult QuicStack::reach(const std::string& key, std::span<const std::string> endpoints, bool dial) { return impl_->reach(key, endpoints, dial); }
const std::string& QuicStack::key() const { return impl_->own_key; }

void QuicStack::refuse(LinkId link) {
    const Impl::Lock lock(impl_->mutex);
    const auto found = impl_->links.find(link);
    if (found == impl_->links.end()) return;
    found->second->close_code = kRefusedClose;
    impl_->apply(LinkIntent{LinkIntentKind::Abandon, link, {}});
}

const QueueLimits& QuicStack::limits() const { return impl_->config.limits; }
std::vector<std::string> QuicStack::addresses() const { return impl_->addresses(); }

std::string QuicStack::upnp_root_url() const {
    const Impl::Lock lock(impl_->mutex);
    const auto mapped = impl_->port_mapper ? impl_->port_mapper->mapped() : std::nullopt;
    return mapped ? mapped->upnp_root_url : std::string();
}

std::optional<std::string> QuicStack::opened_address() const {
    const Impl::Lock lock(impl_->mutex);
    const auto opened = impl_->port_mapper ? impl_->port_mapper->opened() : std::nullopt;
    return opened ? std::optional(opened->address + ":" + std::to_string(opened->port)) : std::nullopt;
}

LinkId QuicStack::reach_link(const std::string& key, bool dial) {
    if (!valid_key(key)) return 0;
    std::uint64_t value = 0;
    for (std::size_t i = 0; i < 16; ++i) value = (value << 4) | static_cast<std::uint64_t>(hex_digit(key[i]));
    const std::uint64_t inbound = std::uint64_t(1) << 63;
    return dial ? std::max<LinkId>(value & ~inbound, 1) : (value | inbound);
}

bool QuicStackTesting::break_connection(QuicStack& stack, LinkId link) { return stack.impl_->break_connection(link); }
bool QuicStackTesting::send_stale_resume(QuicStack& stack, LinkId link) { return stack.impl_->send_stale_resume(link); }
std::optional<QuicProbe> QuicStackTesting::probe(QuicStack& stack, LinkId link) { return stack.impl_->take_probe(link); }
std::vector<EventStamp> QuicStackTesting::stamps(QuicStack& stack, LinkId link) { return stack.impl_->take_stamps(link); }

LoopBusy QuicStackTesting::loop_busy(QuicStack& stack) {
    QuicStack::Impl::Lock lock(stack.impl_->mutex);
    return stack.impl_->busy;
}

std::vector<EventStamp> QuicStack::Impl::take_stamps(LinkId id) {
    Lock lock(mutex);
    const auto found = links.find(id);
    if (found == links.end()) return {};
    return std::move(found->second->event_stamps);
}

std::optional<QuicProbe> QuicStack::Impl::take_probe(LinkId id) {
    Lock lock(mutex);
    const auto found = links.find(id);
    if (found == links.end()) return std::nullopt;
    found->second->probe_min_fresh = true;
    return found->second->probe;
}

QuicStack::Impl::Impl(QuicConfig cfg) : config(std::move(cfg)), pools(checked(config.limits)) {
    DV_CHECK(config.accept_peer != nullptr, "the QUIC stack needs a peer key hook");
    DV_CHECK(!config.identity.certificate_file.empty() && !config.identity.key_file.empty(), "the QUIC stack needs its certificate and key files");
    default_binding.impl = this;
    room_cap = room_ceiling(config.limits);
    alpn = "davinci/" + std::to_string(config.network_version);
    version_reason = "DaVinci network version " + std::to_string(config.network_version) + ", commit " + config.commit;
    own_key = quic::certificate_key(config.identity.certificate_file);
    tag_of(own_key, own_tag);
    if (config.limits.max_send_unit_bytes > kDatagramBudget) {
        failure = "max_send_unit_bytes must fit in one packet, at most " + std::to_string(kDatagramBudget) + " bytes";
        return;
    }
    start();
}

QuicStack::Impl::Link::Link(Impl& stack, LinkId link_id, bool from_peer)
    : owner(stack), id(link_id), inbound(from_peer), guard(std::max<std::size_t>(1024, 4 * stack.config.limits.data.records_per_link)) {
    binding.impl = &stack;
    binding.link = this;
    sender = std::make_unique<LinkSender>(stack.config.limits, stack.pools);
    sender->set_reader(&stack.reader);
    std::random_device device;
    do {
        epoch = (std::uint64_t(device()) << 32) ^ device();
    } while (epoch == 0);
    channel_room.assign(sender->channel_slots(), stack.room_cap);
    tx_seq.assign(sender->channel_slots(), 0);
    rx_slots.resize(sender_channel_slots(stack.config.limits));
    next_seq.assign(rx_slots.size(), 0);
    slot_window.assign(rx_slots.size(), 0);
    backoff_ms = stack.config.reconnect_min_ms;
}

QuicStack::Impl::Link* QuicStack::Impl::make_link(LinkId id, bool inbound) {
    auto link = std::make_unique<Link>(*this, id, inbound);
    Link* raw = link.get();
    links[id] = std::move(link);
    return raw;
}

void QuicStack::Impl::push_status(Link& link, LinkStatus status) {
    if (statuses.size() >= config.limits.max_status_events) {
        link.status_resync = true;
        if (status.kind == LinkStatusKind::Abandoned) abandoned_overflow.push_back(std::move(status));
        return;
    }
    statuses.push_back(std::move(status));
}

void QuicStack::Impl::push_error(Link& link, LinkError error) {
    LinkStatus status;
    status.kind = LinkStatusKind::Error;
    status.link = link.id;
    status.error = error;
    push_status(link, std::move(status));
}

IntentResult QuicStack::Impl::report_error(LinkId id, LinkError error) {
    if (statuses.size() >= config.limits.max_status_events) return IntentResult::Backpressured;
    LinkStatus status;
    status.kind = LinkStatusKind::Error;
    status.link = id;
    status.error = error;
    statuses.push_back(std::move(status));
    return IntentResult::Rejected;
}

IntentResult QuicStack::Impl::apply(const LinkIntent& intent) {
    Lock lock(mutex);
    if (!failure.empty() && intent.kind == LinkIntentKind::Open) return report_error(intent.link, LinkError::Unreachable);
    switch (intent.kind) {
    case LinkIntentKind::Open: {
        if (!intent.link || intent.endpoint.empty() || QuicStack::is_inbound(intent.link)) return report_error(intent.link, LinkError::InvalidIntent);
        const std::string text(reinterpret_cast<const char*>(intent.endpoint.data()), intent.endpoint.size());
        const std::size_t hash = text.find('#');
        sockaddr_storage peer{};
        std::string host;
        std::uint16_t port = 0;
        if (!parse_endpoint(text.substr(0, hash), peer, host, port)) return report_error(intent.link, LinkError::InvalidIntent);
        std::string pin = hash == std::string::npos ? std::string() : text.substr(hash + 1);
        std::transform(pin.begin(), pin.end(), pin.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        const auto found = links.find(intent.link);
        if (found != links.end()) {
            const auto& endpoint = found->second->endpoint;
            if (endpoint.size() != intent.endpoint.size() || !std::equal(endpoint.begin(), endpoint.end(), intent.endpoint.begin()))
                return report_error(intent.link, LinkError::EndpointChanged);
            return IntentResult::Accepted;
        }
        if (links.size() >= config.limits.max_links) return IntentResult::Backpressured;
        Link* link = make_link(intent.link, false);
        link->endpoint.assign(intent.endpoint.begin(), intent.endpoint.end());
        link->peer = peer;
        link->host = std::move(host);
        link->port = port;
        link->pin = std::move(pin);
        link->dial_at_us = 0;
        wake();
        return IntentResult::Accepted;
    }
    case LinkIntentKind::Close: {
        const auto found = links.find(intent.link);
        if (found == links.end()) return report_error(intent.link, LinkError::UnknownLink);
        Link& link = *found->second;
        if (link.sender->records() || has_unread(link)) return IntentResult::Backpressured;
        if (link.up) {
            LinkStatus down;
            down.kind = LinkStatusKind::Down;
            down.link = link.id;
            push_status(link, std::move(down));
        }
        retire(found);
        return IntentResult::Accepted;
    }
    case LinkIntentKind::Abandon: {
        const auto found = links.find(intent.link);
        if (found == links.end()) return report_error(intent.link, LinkError::UnknownLink);
        Link& link = *found->second;
        const std::size_t cancelled = link.sender->cancel_all();
        reset_receive_state(link);
        link.datagram_ring.clear();
        link.datagram_bytes = 0;
        if (link.up) {
            LinkStatus down;
            down.kind = LinkStatusKind::Down;
            down.link = link.id;
            push_status(link, std::move(down));
        }
        LinkStatus status;
        status.kind = LinkStatusKind::Abandoned;
        status.link = link.id;
        status.cancelled_records = cancelled;
        push_status(link, std::move(status));
        retire(found);
        return IntentResult::Accepted;
    }
    }
    return report_error(intent.link, LinkError::InvalidIntent);
}

void QuicStack::Impl::retire(std::unordered_map<LinkId, std::unique_ptr<Link>>::iterator found) {
    if (found->second->reach && verifier) verifier->untrust(found->second->pin);
    found->second->close_requested = true;
    found->second->up = false;
    if (carrier != nullptr) carrier->gone(found->first);
    retired.push_back(std::move(found->second));
    links.erase(found);
    wake();
}

std::size_t QuicStack::Impl::poll_status(std::span<LinkStatus> into) {
    Lock lock(mutex);
    std::size_t count = std::min(into.size(), statuses.size());
    for (std::size_t i = 0; i < count; ++i) {
        into[i] = std::move(statuses.front());
        statuses.pop_front();
    }
    while (count < into.size() && !abandoned_overflow.empty()) {
        into[count++] = std::move(abandoned_overflow.front());
        abandoned_overflow.pop_front();
    }
    RecordFailure failure;
    for (auto& entry : links) {
        while (count < into.size() && entry.second->sender->pop_failure(failure)) into[count++] = failure_status(entry.first, failure);
        if (count == into.size()) return count;
    }
    for (auto& entry : links) {
        Link& link = *entry.second;
        if (!link.status_resync || count + 2 > into.size()) continue;
        link.status_resync = false;
        if (link.up) {
            into[count].kind = LinkStatusKind::Candidate;
            into[count].link = link.id;
            into[count].peer_key = link.peer_key;
            into[count].error = LinkError::None;
            ++count;
            into[count] = LinkStatus{};
            into[count].kind = LinkStatusKind::Up;
            into[count].link = link.id;
            ++count;
        } else {
            into[count] = LinkStatus{};
            into[count].kind = LinkStatusKind::Down;
            into[count].link = link.id;
            ++count;
        }
    }
    return count;
}

SendResult QuicStack::Impl::send(LinkId id, std::span<const Record> records) {
    Lock lock(mutex);
    SendResult result;
    const auto found = links.find(id);
    if (found == links.end()) {
        result.code = SendCode::UnknownLink;
        return result;
    }
    Link& link = *found->second;
    if (!link.up) {
        result.code = SendCode::LinkDown;
        return result;
    }
    const bool first_is_event = !records.empty() && records.front().traffic == TrafficKind::Event;
    for (const Record& record : records) {
        if ((record.traffic == TrafficKind::Event) != first_is_event) {
            result.code = SendCode::InvalidRecord;
            result.reason = RefusalReason::MixedBatch;
            return result;
        }
    }
    for (const Record& record : records) {
        if (record.source && record.source->size() > wire::kMaxVarint) {
            result.code = SendCode::InvalidRecord;
            result.reason = RefusalReason::TooLarge;
            return result;
        }
        const Admission admission = link.sender->admit(record);
        if (admission.code != SendCode::Accepted) {
            result.code = admission.code;
            result.reason = admission.reason;
            break;
        }
        if (result.accepted_records == 0) result.first_id = admission.id;
        ++result.accepted_records;
        if (admission.replaced) {
            ++result.replaced_records;
            if (link.latest_streams.count(admission.replaced_id) != 0) link.cancels.push_back(admission.replaced_id); // Cancelled on the network thread, before anything more is staged.
        }
    }
    if (result.accepted_records) wake();
    return result;
}

ReceiveResult QuicStack::Impl::receive(LinkId id, std::span<RecordFragment> into) {
    Lock lock(mutex);
    const auto found = links.find(id);
    if (found == links.end()) return {ReceiveCode::UnknownLink, 0, 0};
    Link& link = *found->second;
    if (!has_unread(link)) return {link.up ? ReceiveCode::Empty : ReceiveCode::LinkDown, 0, 0};
    if (into.empty()) return {ReceiveCode::BufferTooSmall, 0, 0};
    ReceiveResult result;
    std::size_t produced = 0;
    bool finished = false;
    bool events_dry = false;
    const bool progress_was_empty = link.progress_out.empty();
    const auto stream_of = [&](std::uint64_t stream_id) -> RxStream* {
        const auto stream = link.rx_streams.find(stream_id);
        return stream == link.rx_streams.end() ? nullptr : stream->second.get();
    };
    while (produced < into.size()) {
        RxStream* events = events_dry || link.event_rx == kNoStream ? nullptr : stream_of(link.event_rx);
        const bool events_ready = events != nullptr && (events->queued > 0 || events->reset_pending);
        const bool data_ready = !link.ready_streams.empty() || !link.datagram_ring.empty();
        if (!events_ready && !data_ready) break;
        const std::size_t round = config.limits.max_events_per_round;
        const bool events_turn = events_ready && (link.events_received < round || !data_ready);
        const std::size_t before = produced;
        if (events_turn) {
            const std::size_t room = data_ready ? std::max<std::size_t>(round - link.events_received, 1) : into.size();
            note_credit(link, *events);
            if (!pull(link, *events, into, produced, room)) {
                request_violation(link, "the peer's events stream held bytes that are not records");
                break;
            }
            if (data_ready) link.events_received += produced - before;
            if (produced == before) events_dry = true;
            continue;
        }
        if (!link.datagram_ring.empty() && (link.datagram_turn || link.ready_streams.empty())) {
            HeldDatagram& held = link.datagram_ring.front();
            link.datagram_bytes -= held.charge;
            into[produced++] = std::move(held.fragment);
            link.datagram_ring.pop_front();
            link.datagram_turn = false;
        } else {
            const std::uint64_t stream_id = link.ready_streams.front();
            link.ready_streams.pop_front();
            link.datagram_turn = true;
            RxStream* stream = stream_of(stream_id);
            if (stream == nullptr) continue;
            const RxRead read = read_stream(link, *stream, into, produced);
            if (read == RxRead::Broken) break;
            if (read == RxRead::Ended) {
                finished = true;
                sort_arrived(link, false);
            } else if (read == RxRead::More) {
                stream->ready = true;
                link.ready_streams.push_back(stream_id);
            }
        }
        if (produced > before) link.events_received = 0;
    }
    for (std::size_t i = 0; i < produced; ++i) {
        const std::size_t bytes = into[i].payload ? into[i].payload->size() : 0;
        track_handed_up(link, into[i], bytes);
        result.bytes += bytes;
    }
    result.fragments = produced;
    result.code = produced ? ReceiveCode::Data : ReceiveCode::Empty;
    result.epoch = link.peer_epoch;
    const bool progress_late = progress_was_empty && !link.progress_out.empty() && progress_due_us(link) < loop_wake_us; // The loop would sleep past it.
    if (finished || progress_late || credit_wanted(link)) wake();
    return result;
}

std::optional<QuicLinkStats> QuicStack::Impl::link_stats(LinkId id) const {
    Lock lock(mutex);
    const auto found = links.find(id);
    if (found == links.end()) return std::nullopt;
    QuicLinkStats copy = found->second->stats;
    copy.own_epoch = found->second->epoch;
    copy.peer_epoch = found->second->peer_epoch;
    copy.held_records = found->second->sender->records();
    copy.held_data_records = found->second->sender->records(kDataLane);
    copy.inbound_bytes = held_bytes(*found->second);
    copy.credit_held_bytes = found->second->channel_held;
    {
        const Link& link = *found->second;
        copy.state = "phase=" + std::to_string(static_cast<int>(link.phase)) + " connection=" + (link.cnx != nullptr ? "yes" : "no") + " ready=" + (link.connection_ready ? "yes" : "no") +
                     " verified=" + (link.peer_verified ? "yes" : "no") + " session=" + (link.session_confirmed ? "yes" : "no") + " needs_start=" + (link.needs_start ? "yes" : "no") +
                     " control_stream=" + (link.control_stream != kNoStream ? "open" : "none") + " epoch_adopted=" + (link.epoch_adopted ? "yes" : "no") +
                     " gate=" + (link.gate_open ? "open" : "shut") + " closing=" + (link.closing ? "yes" : "no") + " pending=" + std::to_string(link.pending_bytes) +
                     " pending_data=" + std::to_string(link.pending_data_bytes) + " blocked=" + std::to_string(link.blocked_bytes) +
                     " events_since_data=" + std::to_string(link.events_since_data_taken) + " events_staged=" +
                     std::to_string(link.event_stream != nullptr ? link.event_stream->pending : 0) + " events_waiting=" + (link.sender->events_waiting() ? "yes" : "no") +
                     " data_waiting=" + (link.sender->data_waiting() ? "yes" : "no") + " data_ready=" + (link.sender->data_ready(link.channel_room) ? "yes" : "no") +
                     " staged_streams=" + std::to_string(link.staged.size()) + " credit_level_kib=" +
                     (std::isinf(link.credit_level) ? std::string("inf") : std::to_string(static_cast<long long>(link.credit_level / 1024))) + " channel_held_kib=" +
                     std::to_string(link.channel_held / 1024) + " sharing_held_kib=" + std::to_string(link.sharing_held / 1024) + " changed=" +
                     std::to_string(link.credit_changed.size());
        for (const auto& entry : link.rx_streams) {
            const RxStream& stream = *entry.second;
            if (!stream.counted || !stream.current) continue;
            copy.state += " [slot " + std::to_string(stream.preface.slot) + " w=" + std::to_string(stream.weight) + " win=" + std::to_string(stream.window / 1024) +
                          " held=" + std::to_string((stream.granted - std::min(stream.granted, stream.consumed)) / 1024) + " q=" + std::to_string(stream.queued / 1024) +
                          " ahead=" + std::to_string((stream.granted - std::min(stream.granted, stream.received)) / 1024) + (stream.sharing ? " s" : "") +
                          (stream.hit_limit ? " hit" : "") + (stream.changed ? " c" : "") + (stream.ready ? " r" : "") + "]";
        }
    }
    copy.tx_streams_open = found->second->tx_streams.size();
    copy.rx_streams_open = found->second->rx_streams.size();
    return copy;
}

void QuicStack::Impl::add_warning(const std::string& text) {
    if (warning_text.find(text) != std::string::npos) return;
    if (!warning_text.empty()) warning_text += "; ";
    warning_text += text;
}

std::vector<QuicSocketStats> QuicStack::Impl::socket_stats() const {
    Lock lock(mutex);
    return socket_snapshot;
}

QuicTotals QuicStack::Impl::totals() const {
    QuicTotals copy;
    {
        Lock lock(mutex);
        copy = counters;
    }
    std::uint64_t cpu_ns = 0;
    if (loop_clock.read_ns(cpu_ns)) copy.loop_cpu_ns = cpu_ns; // Read from the outside, so the loop pays nothing for it.
    return copy;
}

void QuicStack::Impl::publish_counters() {
    Lock lock(mutex);
    QuicTotals fresh = counters;
    fresh.send_calls = fresh.segments_sent = fresh.gso_calls = fresh.send_would_block = fresh.receive_calls = fresh.datagrams_received = fresh.gro_buffers = 0;
    fresh.gso = fresh.gro = false;
    for (const auto& socket : sockets) {
        const quic::UdpCounters& c = socket->counters();
        fresh.send_calls += c.send_calls;
        fresh.segments_sent += c.segments_sent;
        fresh.gso_calls += c.gso_calls;
        fresh.send_would_block += c.send_would_block;
        fresh.receive_calls += c.receive_calls;
        fresh.datagrams_received += c.datagrams_received;
        fresh.gro_buffers += c.gro_buffers;
        fresh.socket_receive_buffer = std::max<std::uint64_t>(fresh.socket_receive_buffer, socket->receive_buffer_bytes());
        fresh.socket_send_buffer = std::max<std::uint64_t>(fresh.socket_send_buffer, socket->send_buffer_bytes());
        fresh.gso = fresh.gso || socket->gso();
        fresh.gro = fresh.gro || socket->gro();
    }
    fresh.keys_undecided = verifier != nullptr ? verifier->undecided() : 0;
    fresh.connections = quic != nullptr ? picoquic_current_number_connections(quic) : 0;
    fresh.retired_links = retired.size();
    if (verifier != nullptr && verifier->slow_hooks() != 0)
        add_warning("the peer key hook took over five milliseconds, which holds up every handshake and the whole loop; it must answer from memory");
    const bool same_sockets = socket_snapshot.size() == sockets.size() &&
                              std::equal(sockets.begin(), sockets.end(), socket_snapshot.begin(), [](const auto& socket, const QuicSocketStats& seen) { return socket->local_text() == seen.local; });
    if (!same_sockets) { // Names are copied only when the sockets change, so a publish allocates nothing.
        socket_snapshot.assign(sockets.size(), QuicSocketStats{});
        for (std::size_t i = 0; i < sockets.size(); ++i) {
            socket_snapshot[i].local = sockets[i]->local_text();
            socket_snapshot[i].listening = std::find(listening.begin(), listening.end(), static_cast<int>(i)) != listening.end();
        }
    }
    for (std::size_t i = 0; i < sockets.size(); ++i) {
        const quic::UdpCounters& c = sockets[i]->counters();
        QuicSocketStats& stats = socket_snapshot[i];
        stats.datagrams_received = c.datagrams_received;
        stats.segments_sent = c.segments_sent;
        stats.send_errors = c.send_errors;
        stats.last_send_errno = c.last_send_errno;
        stats.errors_received = c.errors_received;
    }
    counters = fresh;
}

std::vector<std::string> QuicStack::Impl::local_addresses() const {
    Lock lock(mutex);
    std::vector<std::string> out;
    for (int index : listening) out.push_back(quic::format_address(sockets[static_cast<std::size_t>(index)]->local()));
    return out;
}

std::optional<std::string> QuicStack::Impl::external_address() const {
    Lock lock(mutex);
    if (!port_mapper) return std::nullopt;
    const auto mapped = port_mapper->mapped();
    if (!mapped) return std::nullopt;
    return mapped->address + ":" + std::to_string(mapped->port);
}

bool QuicStack::Impl::migrate(LinkId id, const std::string& local_ip) {
    Lock lock(mutex);
    const auto found = links.find(id);
    if (found == links.end() || found->second->inbound || !found->second->connection_ready) return false;
    found->second->migrate_request = local_ip;
    wake();
    return true;
}

IntentResult QuicStack::Impl::reach(const std::string& key_text, std::span<const std::string> endpoints, bool dial) {
    const std::string key = lowercase(key_text);
    const LinkId id = QuicStack::reach_link(key, dial);
    Lock lock(mutex);
    if (!failure.empty()) return report_error(id, LinkError::Unreachable);
    std::vector<std::string> usable;
    std::vector<sockaddr_storage> addresses;
    for (const std::string& text : endpoints) {
        sockaddr_storage address{};
        std::string host;
        std::uint16_t port = 0;
        if (!parse_endpoint(text, address, host, port)) continue;
        usable.push_back(text);
        if (host.empty()) addresses.push_back(address);
    }
    if (!id || (dial && usable.empty())) return report_error(id, LinkError::InvalidIntent);
    Link* link = nullptr;
    const auto found = links.find(id);
    if (found != links.end()) {
        link = found->second.get();
    } else {
        if (links.size() >= config.limits.max_links) return IntentResult::Backpressured;
        link = make_link(id, !dial);
        link->dial_at_us = 0;
    }
    if (!link->reach) {
        link->reach = true;
        link->pin = key;
        verifier->trust(key);
        tag_of(key, link->peer_tag);
    }
    link->endpoints = std::move(usable);
    link->punch_to = std::move(addresses);
    link->punch_at_us = 0;
    link->punches = 0;
    order_by_card(*link);
    if (link->session_confirmed && faster_named(*link)) link->answered = false;
    wake();
    return IntentResult::Accepted;
}

// Addresses on the networks of this machine's own cards come first, the fastest card's before the others'; the rest stay as they are named, so the one outside last.
void QuicStack::Impl::order_by_card(Link& link) {
    std::ranges::stable_sort(link.punch_to, std::greater(), [this](const sockaddr_storage& to) { return speed_to(to); });
    std::ranges::stable_sort(link.endpoints, std::greater(), [this](const std::string& endpoint) {
        sockaddr_storage to{};
        return quic::parse_address(endpoint, to) ? speed_to(to) : 0;
    });
}

// Whether a faster card leads to the peer than the one its connection uses.
bool QuicStack::Impl::faster_named(const Link& link) const { return !link.punch_to.empty() && speed_to(link.punch_to.front()) > speed_to(link.path_peer); }

std::vector<std::string> QuicStack::Impl::addresses() const {
    Lock lock(mutex);
    std::vector<std::string> out;
    const auto add = [&](const std::string& text) {
        if (std::find(out.begin(), out.end(), text) == out.end()) out.push_back(text);
    };
    for (int index : listening) {
        const quic::UdpSocket& socket = *sockets[static_cast<std::size_t>(index)];
        if (!quic::is_wildcard(socket.local())) {
            add(quic::format_address(socket.local()));
            continue;
        }
        for (sockaddr_storage address : interfaces) {
            if (address.ss_family != socket.family()) continue;
            quic::set_port(address, socket.port());
            add(quic::format_address(address));
        }
    }
    if (port_mapper)
        if (const auto mapped = port_mapper->mapped()) add(mapped->address + ":" + std::to_string(mapped->port));
    return out;
}

void QuicStack::Impl::refresh_interfaces() {
    std::vector<sockaddr_storage> found = quic::interface_addresses();
    std::vector<quic::Card> own = quic::cards();
    Lock lock(mutex);
    interfaces = std::move(found);
    cards = std::move(own);
    for (auto& [id, link] : links) order_by_card(*link);
}

bool QuicStack::Impl::send_probe(const std::string& peer, std::span<const std::byte> packet) {
    ProbeOut probe;
    if (!quic::parse_address(peer, probe.peer)) return false;
    probe.bytes.assign(packet.begin(), packet.end());
    Lock lock(mutex);
    probes.push_back(std::move(probe));
    wake();
    return true;
}

bool QuicStack::Impl::send_stale_resume(LinkId id) {
    Lock lock(mutex);
    const auto found = links.find(id);
    if (found == links.end()) return false;
    wire::Resume stale;
    stale.epoch = found->second->peer_epoch ^ 0xA5A5A5A5A5A5A5A5ull;
    wire::append_resume(found->second->injected_control, stale);
    return true;
}

bool QuicStack::Impl::break_connection(LinkId id) {
    Lock lock(mutex);
    const auto found = links.find(id);
    if (found == links.end() || !found->second->connection_ready) return false;
    found->second->break_request = true;
    wake();
    return true;
}

} // namespace dv::net
