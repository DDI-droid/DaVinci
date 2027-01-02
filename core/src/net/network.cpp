#include "davinci/net/network.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstring>
#include <iterator>
#include <limits>

#include "davinci/lib/machines.hpp"
#include "davinci/net/buffer.hpp"
#include "davinci/net/cluster.hpp"
#include "davinci/net/sources.hpp"

namespace dv::net {

namespace {

using Clock = std::chrono::steady_clock;

constexpr auto kEverySecond = std::chrono::seconds(1);
constexpr auto kWaitFails = std::chrono::seconds(5); // A side that waits for its peer's connection says it failed after this long without one.
constexpr char kFirstMessage = 'M';
constexpr const char* kNotPaired = "the device is not paired";
constexpr size_t kCommitAt = 2;
static_assert(kCommitAt + sizeof(MachineArrived::commit) == kFirstMessageBytes);
// The most room a main node makes for a record on its header's word; past that, room comes with the bytes.
constexpr std::uint64_t kMostAhead = 1 << 20;
#if defined(__aarch64__)
constexpr ProcessorType kOwnProcessor = ProcessorType::Arm64;
#else
constexpr ProcessorType kOwnProcessor = ProcessorType::X64;
#endif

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

bool share_one(const std::vector<std::string>& some, const std::vector<std::string>& others) {
    return std::find_first_of(some.begin(), some.end(), others.begin(), others.end()) != some.end();
}

// Says on this machine's entity which processor it has.
void write_processor(World& w, Id machine) {
    const Processor* had = w.get<Processor>(machine);
    if (!had || had->type != kOwnProcessor) w.set(machine, Processor{kOwnProcessor});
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
    if (hash != std::string::npos) main_key_ = lowercase(config_.main_endpoint.substr(hash + 1, config_.main_endpoint.find('/', hash + 1) - hash - 1));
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
    const size_t hash = endpoint.find('#'), slash = endpoint.find('/', hash == std::string::npos ? 0 : hash + 1);
    if (hash == std::string::npos || lowercase(endpoint.substr(hash + 1, slash - hash - 1)) != main_key_) return false;
    if (slash != std::string::npos) {
        std::uint64_t board = 0;
        const char* first = endpoint.data() + slash + 1;
        const auto parsed = std::from_chars(first, endpoint.data() + endpoint.size(), board, 16);
        if (first == parsed.ptr || parsed.ec != std::errc() || parsed.ptr != endpoint.data() + endpoint.size() || !board) return false;
        stack_.board(board);
    }
    main_endpoints_ = addresses_in(endpoint);
    return true;
}

bool Network::open_board_at(const std::string& endpoint) {
    const std::vector<std::string> before = main_endpoints_;
    if (!set_main_endpoint(endpoint)) return false;
    if (share_one(before, main_endpoints_)) return true;
    board_moved_ = true;
    // The board calls the machines it knew, so it may have found this one already.
    const auto stats = stack_.link_stats(main_link_);
    if (!stats || share_one({stats->peer_path}, main_endpoints_)) return true;
    // With new sockets, as another board at the old port goes on calling this machine where it heard it.
    stack_.pause();
    forget(main_link_);
    stack_.unpause();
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

std::vector<std::string> Network::connected_peers() const {
    std::vector<std::string> keys;
    for (const auto& [link, view] : links_)
        if (view.status == ConnectionStatus::Up && !view.key.empty()) keys.push_back(view.key);
    std::sort(keys.begin(), keys.end());
    keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
    return keys;
}

PeerKeyHook Network::peer_hook(bool main) {
    return [main](std::span<const std::byte>) { return main; };
}

PeerKeyHook Network::peer_hook(PairedDevices& paired) {
    return [&paired](std::span<const std::byte> key) {
        const std::string hash = key_fingerprint(key);
        return paired.has(hash) || (paired.read_now() && paired.has(hash));
    };
}

void Network::step(World& w) {
    if (!error_.empty()) return;
    const Clock::time_point now = Clock::now();
    poll();
    if (!config_.main) find_machine(w);
    if (config_.paired) check_devices(w, now);
    receive();
    reconcile(w);
    if (main_link_)
        if (const auto found = links_.find(main_link_); found != links_.end() && found->second.status == ConnectionStatus::Up && !found->second.hello_sent)
            send_first_message(main_link_);
    if (machine_ && w.alive(machine_)) write_processor(w, machine_);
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
    if (config_.kind == MachineKind::IPad && !w.has<IPad>(found)) w.set(found, IPad{});
}

void Network::poll() {
    std::array<LinkStatus, 64> statuses;
    for (;;) {
        const size_t count = stack_.poll_status(statuses);
        for (size_t i = 0; i < count; ++i) {
            const LinkStatus& status = statuses[i];
            if (status.kind == LinkStatusKind::Candidate) {
                links_[status.link].key = key_fingerprint(status.peer_key);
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

// Turns away every device that was taken off the list, one that is away too: its link still holds what was meant for it.
void Network::check_devices(World& w, Clock::time_point now) {
    if (now - devices_at_ >= kEverySecond) {
        devices_at_ = now;
        config_.paired->refresh();
    }
    for (const auto& [link, view] : links_) {
        if (config_.paired->has(view.key)) continue;
        if (view.reason != kNotPaired) turn_away(link);
        if (const Id machine = machine_with(w, view.key)) machines::disconnect(w, machine);
    }
}

void Network::turn_away(LinkId link) {
    stack_.refuse(link);
    inbound_.erase(link);
    LinkView& view = links_.at(link);
    view.status = ConnectionStatus::Failed;
    view.reason = kNotPaired;
}

// The main node raises each machine's first message on its own entity, for the pairing system; the rest go to their handlers.
void Network::arrived(Arrival&& arrival) {
    const auto& bytes = arrival.bytes;
    const bool first = config_.main && arrival.traffic == TrafficKind::Event && bytes.size() == kFirstMessageBytes && bytes[0] == std::byte(kFirstMessage);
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
    if (arrival.link == main_link_) not_paired_ = false;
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

// Every end in this machine's tree is reached, a changed one again, and a deleted end's link closes; with no end to the main node, the config's addresses are dialed.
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
            if (c->peer == kMainMachine && !main_endpoints_.empty()) {
                if (board_moved_ && !share_one(end.endpoints, main_endpoints_)) end.endpoints.clear();
                // In front, as the tree names the address outside last and that is to be dialed last.
                std::vector<std::string> missing;
                std::copy_if(main_endpoints_.begin(), main_endpoints_.end(), std::back_inserter(missing),
                             [&](const std::string& address) { return !share_one({address}, end.endpoints); });
                end.endpoints.insert(end.endpoints.begin(), missing.begin(), missing.end());
            }
            end.link = QuicStack::reach_link(end.key, end.dial);
            if (!end.link) continue;
            if (c->peer == kMainMachine) to_main = end.link;
            wanted[kid.id.v] = std::move(end);
        }
    }
    EndLink dial;
    if (!config_.main && !to_main && !main_key_.empty() && !main_endpoints_.empty()) {
        dial.key = main_key_;
        dial.dial = true;
        dial.endpoints = main_endpoints_;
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
    std::memcpy(bytes->data() + kCommitAt, config_.commit.data(), std::min<size_t>(config_.commit.size(), kFirstMessageBytes - kCommitAt));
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
    inbound_.erase(link);
}

// The machine's own addresses, about once a second, written when they change.
void Network::write_addresses(World& w, Clock::time_point now) {
    if (!machine_ || !w.alive(machine_) || now - addresses_at_ < kEverySecond) return;
    addresses_at_ = now;
    Addresses addresses;
    std::vector<std::string> own = stack_.addresses();
    // The one its router gave it comes last, and is there however many networks the machine has.
    if (own.size() > kMaxAddresses) own.erase(own.begin() + (kMaxAddresses - 1), own.end() - 1);
    for (const std::string& text : own)
        if (const auto address = machines::parse(text)) addresses.list[addresses.count++] = *address;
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
