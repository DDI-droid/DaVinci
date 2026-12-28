#include "davinci/net/network.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>

#include "davinci/lib/machines.hpp"
#include "davinci/net/buffer.hpp"
#include "davinci/net/sources.hpp"

namespace dv::net {

namespace {

using Clock = std::chrono::steady_clock;

constexpr auto kEverySecond = std::chrono::seconds(1);
constexpr auto kWaitFails = std::chrono::seconds(5); // A side that waits for its peer's connection says it failed after this long without one.
constexpr char kFirstMessage = 'M';
constexpr const char* kNotPaired = "the device is not paired";
constexpr size_t kCommitAt = 2, kCodeAt = kCommitAt + sizeof(MachineArrived::commit);
static_assert(kCodeAt + sizeof(PairingCode) == kFirstMessageBytes);
// What is kept of what a device sends ahead of its first message: enough for its sync's request to join, which goes by another stream.
constexpr size_t kMostEarly = 8, kMostEarlyBytes = 1024;
// The most room a main node makes for a record on its header's word; past that, room comes with the bytes.
constexpr std::uint64_t kMostAhead = 1 << 20;

std::string hex_of(const uint8_t* bytes, size_t size) {
    static constexpr char kDigits[] = "0123456789abcdef";
    std::string text(size * 2, '0');
    for (size_t i = 0; i < size; ++i) {
        text[2 * i] = kDigits[bytes[i] >> 4];
        text[2 * i + 1] = kDigits[bytes[i] & 15];
    }
    return text;
}

int digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool bytes_of(const std::string& hex, uint8_t* out, size_t size) {
    if (hex.size() != size * 2) return false;
    for (size_t i = 0; i < size; ++i) {
        const int high = digit(hex[2 * i]);
        const int low = digit(hex[2 * i + 1]);
        if (high < 0 || low < 0) return false;
        out[i] = uint8_t((high << 4) | low);
    }
    return true;
}

std::string lowercase(std::string text) {
    for (char& c : text)
        if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
    return text;
}

Id machine_with(World& w, const std::string& key) {
    std::array<uint8_t, 32> bytes{};
    return bytes_of(key, bytes.data(), bytes.size()) ? machines::find(w, bytes) : Id{};
}

template <size_t N> void copy_text(char (&to)[N], const std::string& text) {
    std::memset(to, 0, N);
    std::memcpy(to, text.data(), std::min(text.size(), N - 1));
}

const char* error_words(LinkError error) {
    switch (error) {
    case LinkError::KeyProofFailed: return "the peer's key was refused, or it refused this machine's";
    case LinkError::VersionMismatch: return "the peer runs another version of DaVinci's network";
    case LinkError::Unreachable: return "no answer from the peer";
    default: return "the connection failed";
    }
}

} // namespace

Network::Network(World& w, QuicStack& stack, NetworkConfig config) : w_(w), stack_(stack), config_(std::move(config)) {
    const size_t hash = config_.main_endpoint.find('#');
    if (hash != std::string::npos) main_key_ = lowercase(config_.main_endpoint.substr(hash + 1));
    set_main_endpoint(config_.main_endpoint);
    uint8_t own_key[32] = {};
    if (!stack_.error().empty()) {
        error_ = "the network stack did not start: " + stack_.error();
    } else if (!bytes_of(stack_.key(), own_key, sizeof(own_key))) {
        error_ = "the network stack has no key";
    } else if (config_.main) {
        const bool fresh = w_.device() == kNodeDevice && w_.create_with_id(kMainMachine);
        if (w_.device() != kNodeDevice) {
            error_ = "the main node's world is not device 0";
        } else if (!fresh && !w_.has<MainNode>(kMainMachine)) {
            error_ = "the main node's machine element, the first id of device 0, is another element";
        } else {
            machine_ = kMainMachine;
            if (fresh) w_.add<MainNode>(machine_);
            MachineKey key;
            std::memcpy(key.sha256, own_key, sizeof(key.sha256));
            w_.set(machine_, key);
            Version version;
            copy_text(version.commit, config_.commit);
            w_.set(machine_, version);
            machines::install(w_);
        }
    } else {
        // A world kept from before holds this machine's element already, so what is done before the first step is done in its tree.
        find_machine(w_);
    }
    library_system(w_, "dv.network", [this](World& w) { step(w); });
}

Network::~Network() { w_.remove_system("dv.network"); }

bool Network::set_main_endpoint(const std::string& endpoint) {
    const size_t hash = endpoint.find('#');
    if (hash == std::string::npos || lowercase(endpoint.substr(hash + 1)) != main_key_) return false;
    main_endpoint_ = endpoint.substr(0, hash);
    return true;
}

LinkId Network::link_of(Id end) const {
    const auto found = ends_.find(end.v);
    if (found == ends_.end()) return 0;
    const LinkId link = found->second.link;
    if (!config_.paired) return link;
    const auto view = links_.find(link);
    return view != links_.end() && view->second.status == ConnectionStatus::Up ? link : 0;
}

LinkEpoch Network::epoch(LinkId link) const {
    const auto found = links_.find(link);
    return found == links_.end() || found->second.status != ConnectionStatus::Up ? 0 : found->second.epoch;
}

std::uint64_t Network::connection(LinkId link) const {
    const auto found = links_.find(link);
    return found == links_.end() || found->second.status != ConnectionStatus::Up ? 0 : found->second.connection;
}

void Network::handle(TrafficKind traffic, Handler handler) {
    const size_t kind = size_t(traffic);
    handlers_[kind] = std::move(handler);
    if (!handlers_[kind]) return;
    std::deque<Arrival> waiting = std::move(waiting_[kind]);
    waiting_[kind].clear();
    for (Arrival& arrival : waiting) handlers_[kind](std::move(arrival));
}

PeerKeyHook Network::peer_hook(bool main) {
    return [main](std::span<const std::byte>) { return main; };
}

PeerKeyHook Network::peer_hook(const PairedDevices& paired) {
    return [&paired](std::span<const std::byte> key) { return paired.has(key_fingerprint(key)) || paired.expects_one(); };
}

void Network::step(World& w) {
    if (!error_.empty()) return;
    const Clock::time_point now = Clock::now();
    poll();
    if (!config_.main) find_machine(w);
    receive();
    if (config_.paired) check_devices(w, now);
    reconcile(w);
    if (main_link_)
        if (const auto found = links_.find(main_link_); found != links_.end() && found->second.status == ConnectionStatus::Up && !found->second.hello_sent)
            send_first_message(main_link_);
    write_addresses(w, now);
    write_states(w, now);
}

// A machine's entity is the one with its own key, which reaches its world from the main node.
void Network::find_machine(World& w) {
    if (machine_ && w.alive(machine_)) return;
    machine_ = {};
    const Id found = machine_with(w, stack_.key());
    if (!found) return;
    machine_ = found;
    w.store().device = found.device();
}

void Network::poll() {
    std::array<LinkStatus, 64> statuses;
    for (;;) {
        const size_t count = stack_.poll_status(statuses);
        for (size_t i = 0; i < count; ++i) {
            const LinkStatus& status = statuses[i];
            if (status.kind == LinkStatusKind::Candidate) {
                const std::string key = key_fingerprint(status.peer_key);
                if (config_.paired && !config_.paired->has(key)) {
                    strangers_[status.link].key = key;
                    not_let_in(status.link);
                } else {
                    links_[status.link].key = key;
                }
                continue;
            }
            if (strangers_.count(status.link)) {
                // Its next connection starts afresh, so it says again what this one lost.
                if (status.kind == LinkStatusKind::Down) turn_away(status.link);
                continue;
            }
            const auto found = links_.find(status.link);
            if (found == links_.end() && !(config_.main && status.kind == LinkStatusKind::Up)) continue;
            LinkView& view = links_[status.link];
            if (status.kind == LinkStatusKind::Up) {
                came_up(status.link, view.key);
            } else if (status.kind == LinkStatusKind::Down) {
                if (view.status == ConnectionStatus::Failed) continue;
                view.status = ConnectionStatus::Down;
                view.reason = "the connection closed; reconnecting";
                view.since = Clock::now();
            } else if (status.kind == LinkStatusKind::Error) {
                const auto stats = stack_.link_stats(status.link);
                view.status = ConnectionStatus::Failed;
                view.reason = stats && !stats->last_failure.empty() ? stats->last_failure : error_words(status.error);
                view.since = Clock::now();
                if (stats && stats->key_refused && status.link == main_link_) not_paired_ = true;
            }
        }
        if (count < statuses.size()) break;
    }
}

void Network::came_up(LinkId link, const std::string& key) {
    const auto stats = stack_.link_stats(link);
    LinkView& view = links_[link];
    // A device that is let in again is reached again, as the link it had was closed.
    if (config_.paired && view.status == ConnectionStatus::Failed)
        for (auto& [id, end] : ends_)
            if (end.link == link) end.reached = false;
    view.key = key;
    view.status = ConnectionStatus::Up;
    view.reason.clear();
    view.hello_sent = false;
    view.epoch = stats ? stats->peer_epoch : 0;
    view.connection = ++connections_;
    view.since = Clock::now();
}

void Network::receive() {
    for (const auto& [link, view] : links_)
        if (view.status == ConnectionStatus::Up) read(link);
}

// Every record of the link goes whole to its handler, the reassembler holding no piece.
void Network::read(LinkId link) {
    std::array<RecordFragment, 32> fragments;
    auto& in = inbound_[link];
    if (!in) in = std::make_unique<Inbound>(*this, link, reassembly_limits_for(stack_.limits(), 0, 0));
    for (;;) {
        const ReceiveResult result = receive_records(stack_, link, fragments, in->reassembler, *in);
        if (result.code != ReceiveCode::Data || result.fragments < fragments.size()) break;
    }
}

// A stranger is let in by its first message or turned away, and so is every device that was taken off the list.
void Network::check_devices(World& w, Clock::time_point now) {
    std::vector<LinkId> strangers;
    for (const auto& entry : strangers_) strangers.push_back(entry.first);
    for (const LinkId link : strangers) {
        if (strangers_.at(link).first) let_in(link);
        else read(link);
        const auto found = strangers_.find(link);
        if (found == strangers_.end()) continue;
        if (found->second.refused || !(found->second.first || config_.paired->expects_one())) turn_away(link);
    }
    if (now - devices_at_ >= kEverySecond) {
        devices_at_ = now;
        config_.paired->refresh();
    }
    // One that is away too: its link still holds what was meant for it.
    for (const auto& [link, view] : links_) {
        if (config_.paired->has(view.key)) continue;
        if (view.reason != kNotPaired) turn_away(link);
        if (const Id machine = machine_with(w, view.key)) machines::disconnect(w, machine);
    }
}

// Lets a stranger in once the code in its first message has proved right and its key is saved.
void Network::let_in(LinkId link) {
    Stranger& device = strangers_.at(link);
    const std::vector<std::byte>& said = device.first->bytes;
    PairingCode code;
    std::memcpy(code.data(), said.data() + kCodeAt, sizeof(code));
    const PairResult result = config_.paired->pair(device.key, MachineKind(uint8_t(said[1])), code);
    device.refused = result == PairResult::Refused;
    if (result != PairResult::Paired) return;
    Stranger in = std::move(device);
    strangers_.erase(link);
    came_up(link, in.key);
    arrived(std::move(*in.first));
    for (Arrival& waited : in.early) arrived(std::move(waited));
}

void Network::turn_away(LinkId link) {
    stack_.refuse(link);
    strangers_.erase(link);
    inbound_.erase(link);
    not_let_in(link);
}

// The link's state, if the device had one from when it was paired.
void Network::not_let_in(LinkId link) {
    const auto view = links_.find(link);
    if (view == links_.end()) return;
    view->second.status = ConnectionStatus::Failed;
    view->second.reason = kNotPaired;
}

// The main node raises each machine's first message on its own entity, for the pairing system; the rest go to their handlers.
void Network::arrived(Arrival&& arrival) {
    const auto& bytes = arrival.bytes;
    const bool first = config_.main && arrival.traffic == TrafficKind::Event && bytes.size() == kFirstMessageBytes && bytes[0] == std::byte(kFirstMessage);
    if (const auto stranger = strangers_.find(arrival.link); stranger != strangers_.end()) {
        Stranger& device = stranger->second;
        if (device.refused) return;
        if (first && !device.first) {
            device.first = std::move(arrival);
            let_in(stranger->first);
        } else if (device.first || device.early.size() < kMostEarly) {
            device.early.push_back(std::move(arrival));
        }
        return;
    }
    if (first) {
        const auto view = links_.find(arrival.link);
        MachineArrived machine;
        if (view != links_.end() && bytes_of(view->second.key, machine.key, sizeof(machine.key))) {
            machine.kind = MachineKind(uint8_t(bytes[1]));
            std::memcpy(machine.commit, bytes.data() + kCommitAt, sizeof(machine.commit));
            w_.emit(kMainMachine, machine);
        }
        return;
    }
    // The main node sends nothing to a device before it has let it in, so what comes after the code was shown ends its use.
    if (arrival.link == main_link_ && links_[main_link_].hello_sent) {
        config_.code.clear();
        not_paired_ = false;
    }
    const size_t kind = size_t(arrival.traffic);
    if (kind >= handlers_.size()) return;
    if (handlers_[kind]) handlers_[kind](std::move(arrival));
    else waiting_[kind].push_back(std::move(arrival));
}

Network::Inbound::Inbound(Network& n, LinkId l, ReassemblyLimits limits) : net(n), link(l), reassembler(limits), records(limits.channels + 1) {}

// Events have one open record per link, after the channel slots.
Network::Inbound::Open& Network::Inbound::open(const RecordFragment& fragment) {
    const size_t slot = fragment.traffic == TrafficKind::Event ? records.size() - 1 : std::min<size_t>(fragment.channel_slot, records.size() - 2);
    return records[slot];
}

void Network::Inbound::chunk(const RecordFragment& fragment) {
    if (const auto stranger = net.strangers_.find(link); stranger != net.strangers_.end() && !stranger->second.first && fragment.record_size > kMostEarlyBytes) {
        stranger->second.refused = true;
        return;
    }
    if (fragment.standalone) return;
    Open& record = open(fragment);
    if (fragment.record_offset == 0) {
        record.traffic = fragment.traffic;
        record.channel = fragment.channel;
        record.bytes.clear();
        record.bytes.reserve(size_t(net.config_.main ? std::min(fragment.record_size, kMostAhead) : fragment.record_size));
    }
    if (fragment.payload) {
        const auto bytes = fragment.payload->bytes();
        record.bytes.insert(record.bytes.end(), bytes.begin(), bytes.end());
    }
}

void Network::Inbound::completed(const RecordFragment& last, std::span<const BufferHandle> pieces, bool) {
    Arrival arrival{link, last.traffic, last.delivery, last.channel, last.key, {}};
    if (last.standalone) {
        for (const BufferHandle& piece : pieces)
            if (piece) arrival.bytes.insert(arrival.bytes.end(), piece->bytes().begin(), piece->bytes().end());
    } else {
        arrival.bytes = std::move(open(last).bytes);
        open(last).bytes = {};
    }
    net.arrived(std::move(arrival));
}

void Network::Inbound::aborted(TrafficKind traffic, ChannelId channel, RecordId, AbortReason) {
    for (Open& record : records)
        if (record.traffic == traffic && record.channel == channel) record.bytes = {};
}

// Every end in this machine's tree is reached, a changed one again, and a deleted end's link closes; with no end to the main node, the config's address is dialed.
void Network::reconcile(World& w) {
    std::unordered_map<uint64_t, EndLink> wanted;
    LinkId to_main = 0;
    if (machine_ && w.alive(machine_)) {
        for (Handle kid : w.kids(machine_)) {
            const Connection* c = w.get<Connection>(kid);
            if (!c) continue;
            EndLink end;
            end.key = hex_of(c->key, sizeof(c->key));
            end.dial = c->dials != 0;
            end.endpoints = machines::endpoints(*c);
            if (c->peer == kMainMachine && !main_endpoint_.empty() && std::find(end.endpoints.begin(), end.endpoints.end(), main_endpoint_) == end.endpoints.end())
                end.endpoints.push_back(main_endpoint_);
            end.link = QuicStack::reach_link(end.key, end.dial);
            if (!end.link) continue;
            if (c->peer == kMainMachine) to_main = end.link;
            wanted[kid.id.v] = std::move(end);
        }
    }
    EndLink dial;
    if (!config_.main && !to_main && !main_key_.empty() && !main_endpoint_.empty()) {
        dial.key = main_key_;
        dial.dial = true;
        dial.endpoints = {main_endpoint_};
        dial.link = QuicStack::reach_link(main_key_, true);
        to_main = dial.link;
    }
    for (auto& [id, end] : wanted) {
        const auto old = ends_.find(id);
        if (old != ends_.end() && old->second.reached && old->second.link == end.link && old->second.endpoints == end.endpoints) {
            end.reached = true;
            continue;
        }
        end.reached = reach(end);
    }
    if (dial.link) dial.reached = config_dial_.reached && config_dial_.link == dial.link && config_dial_.endpoints == dial.endpoints ? true : reach(dial);
    const auto used = [&](LinkId link) {
        if (dial.link == link) return true;
        return std::any_of(wanted.begin(), wanted.end(), [&](const auto& entry) { return entry.second.link == link; });
    };
    for (const auto& [id, end] : ends_)
        if (!wanted.count(id) && !used(end.link)) forget(end.link);
    if (config_dial_.link && !used(config_dial_.link)) forget(config_dial_.link);
    ends_ = std::move(wanted);
    config_dial_ = std::move(dial);
    main_link_ = config_.main ? 0 : to_main;
}

// False leaves the end to be reached again next step.
bool Network::reach(const EndLink& end) {
    LinkView& view = links_[end.link];
    if (view.key.empty()) view.key = end.key;
    if (end.dial && end.endpoints.empty()) {
        view.status = ConnectionStatus::Failed;
        view.reason = "no address of the peer is known yet";
        return false;
    }
    if (config_.paired && !config_.paired->has(end.key)) {
        turn_away(end.link);
        return true;
    }
    const IntentResult result = stack_.reach(end.key, end.endpoints, end.dial);
    if (result == IntentResult::Accepted) {
        if (view.status == ConnectionStatus::Failed && view.reason == "no address of the peer is known yet") view.reason.clear();
        return true;
    }
    view.status = ConnectionStatus::Failed;
    view.reason = result == IntentResult::Backpressured ? "the network holds as many connections as it can" : "the network refused to reach this peer";
    return result != IntentResult::Backpressured;
}

void Network::send_first_message(LinkId link) {
    auto bytes = std::make_shared<std::array<std::byte, kFirstMessageBytes>>();
    bytes->fill(std::byte{0});
    (*bytes)[0] = std::byte(kFirstMessage);
    (*bytes)[1] = std::byte(uint8_t(config_.kind));
    std::memcpy(bytes->data() + kCommitAt, config_.commit.data(), std::min<size_t>(config_.commit.size(), kCodeAt - kCommitAt));
    bytes_of(config_.code, reinterpret_cast<uint8_t*>(bytes->data()) + kCodeAt, sizeof(PairingCode));
    const std::span<const std::byte> view(bytes->data(), bytes->size());
    Record record;
    record.traffic = TrafficKind::Event;
    record.delivery = DeliveryRule::Ordered;
    record.source = std::make_shared<ResidentSource>(std::make_shared<const Buffer>(std::move(bytes), view));
    const SendResult sent = stack_.send(link, std::span<const Record>(&record, 1));
    if (sent.code == SendCode::Accepted) links_[link].hello_sent = true;
}

void Network::forget(LinkId link) {
    LinkIntent intent;
    intent.kind = LinkIntentKind::Abandon;
    intent.link = link;
    stack_.apply(intent);
    links_.erase(link);
    strangers_.erase(link);
    inbound_.erase(link);
}

// The machine's own addresses, about once a second, written when they change.
void Network::write_addresses(World& w, Clock::time_point now) {
    if (!machine_ || !w.alive(machine_) || now - addresses_at_ < kEverySecond) return;
    addresses_at_ = now;
    Addresses addresses;
    for (const std::string& text : stack_.addresses()) {
        if (addresses.count >= kMaxAddresses) break;
        if (const auto address = machines::parse(text)) addresses.list[addresses.count++] = *address;
    }
    const Addresses* had = w.get<Addresses>(machine_);
    if (!had || std::memcmp(had, &addresses, sizeof(addresses)) != 0) w.set(machine_, addresses);
}

// Each end's state when it changes; its round trip and path while up, at most once a second.
void Network::write_states(World& w, Clock::time_point now) {
    const bool paths = now - paths_at_ >= kEverySecond;
    if (paths) paths_at_ = now;
    for (const auto& [id, end] : ends_) {
        const Id element(id);
        if (!w.alive(element)) continue;
        ConnectionState state;
        if (const auto found = links_.find(end.link); found != links_.end()) {
            const LinkView& view = found->second;
            state.status = view.status;
            std::string reason = view.reason;
            if (!end.dial && view.status != ConnectionStatus::Up && view.status != ConnectionStatus::Failed && now - view.since >= kWaitFails) {
                state.status = ConnectionStatus::Failed;
                reason = view.status == ConnectionStatus::Down ? "the peer has not connected again; waiting for it" : "the peer has not connected; waiting for it";
            }
            copy_text(state.reason, reason);
        }
        const ConnectionState* had = w.get<ConnectionState>(element);
        if (had && state.status == ConnectionStatus::Up) {
            state.rtt_us = had->rtt_us;
            state.local = had->local;
            state.peer = had->peer;
        }
        if (state.status == ConnectionStatus::Up && (paths || !had || had->status != ConnectionStatus::Up))
            if (const auto stats = stack_.link_stats(end.link)) {
                state.rtt_us = uint32_t(std::min<uint64_t>(stats->rtt_us, std::numeric_limits<uint32_t>::max()));
                state.local = machines::parse(stats->local_path).value_or(NetAddress{});
                state.peer = machines::parse(stats->peer_path).value_or(NetAddress{});
            }
        if (!had || std::memcmp(had, &state, sizeof(state)) != 0) w.set(element, state);
    }
}

} // namespace dv::net
