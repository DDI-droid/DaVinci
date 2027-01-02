#include "davinci/net/cluster.hpp"

#include <algorithm>
#include <charconv>
#include <memory>
#include <random>
#include <sstream>
#include <utility>

#include "davinci/bytes.hpp"
#include "davinci/net/limits.hpp"
#include "davinci/net/sources.hpp"

namespace dv::net {

namespace {

template <class Message> std::optional<Message> if_whole(const Reader& in, Message message) {
    return in.failed() || !in.done() ? std::nullopt : std::optional(std::move(message));
}

// Past any answer that a link takes.
constexpr std::uint64_t kLongestMessage = 1 << 20;

PairingCode code_of(const std::string& hex) {
    PairingCode code{};
    for (std::size_t i = 0; i < code.size() && 2 * i + 2 <= hex.size(); ++i) std::from_chars(hex.data() + 2 * i, hex.data() + 2 * i + 2, code[i], 16);
    return code;
}

// Only what this machine dials: the cluster, whose key is pinned.
QuicConfig dials_out(QuicIdentity identity) {
    QuicConfig config;
    config.limits = default_limits();
    config.identity = std::move(identity);
    config.accept_peer = [](std::span<const std::byte>) { return false; };
    return config;
}

} // namespace

std::vector<std::byte> bytes_of(const Ask& ask) {
    Writer out;
    out.put(ask.kind);
    out.u32(ask.number);
    out.u64(ask.board);
    out.str(ask.name);
    out.put(ask.machine);
    out.put(ask.code);
    return std::move(out.buf());
}

std::optional<Ask> read_ask(std::span<const std::byte> bytes) {
    Reader in(bytes);
    Ask ask{in.get<Ask::Kind>(), in.u32(), in.u64(), in.str(), in.get<MachineKind>(), in.get<PairingCode>()};
    return if_whole(in, std::move(ask));
}

std::vector<std::byte> bytes_of(const Answer& answer) {
    Writer out;
    out.u32(answer.number);
    out.u64(answer.board);
    out.u16(answer.port);
    out.str(answer.outside);
    out.u8(answer.more);
    out.str(answer.why);
    out.u32(std::uint32_t(answer.cluster.size()));
    for (const std::string& address : answer.cluster) out.str(address);
    out.str(answer.cluster_outside);
    out.u32(std::uint32_t(answer.boards.size()));
    for (const BoardInfo& board : answer.boards) {
        out.u64(board.id);
        out.str(board.name);
        out.put(board.opened_ms);
        out.u8(board.runs);
    }
    out.u32(std::uint32_t(answer.machines.size()));
    for (const ClusterMachine& machine : answer.machines) {
        out.str(machine.key);
        out.str(machine.name);
        out.put(machine.kind);
        out.u8(machine.main);
        out.u8(machine.connected);
        out.put(machine.since_ms);
        out.u32(std::uint32_t(machine.boards.size()));
        for (std::uint64_t board : machine.boards) out.u64(board);
    }
    return std::move(out.buf());
}

std::optional<Answer> read_answer(std::span<const std::byte> bytes) {
    Reader in(bytes);
    Answer answer;
    answer.number = in.u32();
    answer.board = in.u64();
    answer.port = in.u16();
    answer.outside = in.str();
    answer.more = in.u8() != 0;
    answer.why = in.str();
    for (std::uint32_t left = in.u32(); left && !in.failed(); --left) answer.cluster.push_back(in.str());
    answer.cluster_outside = in.str();
    for (std::uint32_t left = in.u32(); left && !in.failed(); --left)
        answer.boards.push_back({in.u64(), in.str(), in.get<std::int64_t>(), in.u8() != 0});
    for (std::uint32_t left = in.u32(); left && !in.failed(); --left) {
        ClusterMachine machine;
        machine.key = in.str();
        machine.name = in.str();
        machine.kind = in.get<MachineKind>();
        machine.main = in.u8() != 0;
        machine.connected = in.u8() != 0;
        machine.since_ms = in.get<std::int64_t>();
        for (std::uint32_t boards = in.u32(); boards && !in.failed(); --boards) machine.boards.push_back(in.u64());
        answer.machines.push_back(std::move(machine));
    }
    return if_whole(in, std::move(answer));
}

std::vector<std::string> addresses_in(const std::string& endpoint) {
    std::vector<std::string> addresses;
    std::istringstream text(endpoint.substr(0, endpoint.find('#')));
    for (std::string address; std::getline(text, address, ',');) addresses.push_back(address);
    return addresses;
}

std::uint64_t new_board_id() {
    std::random_device random;
    return std::uint64_t(random()) << 32 | random();
}

bool send_message(Stack& stack, LinkId link, std::vector<std::byte> message) {
    const auto owner = std::make_shared<const std::vector<std::byte>>(std::move(message));
    Record record;
    record.traffic = TrafficKind::Event;
    record.source = std::make_shared<ResidentSource>(std::make_shared<const Buffer>(owner, std::span<const std::byte>(*owner)));
    return stack.send(link, std::span<const Record>(&record, 1)).code == SendCode::Accepted;
}

bool MessageReader::read(Stack& stack, LinkId link, const std::function<void(std::span<const std::byte>)>& heard) {
    std::array<RecordFragment, 32> fragments;
    for (;;) {
        const ReceiveResult result = stack.receive(link, fragments);
        if (result.code == ReceiveCode::UnknownLink) return false;
        for (std::size_t i = 0; i < result.fragments; ++i) {
            const RecordFragment fragment = std::move(fragments[i]);
            if (fragment.record_size > kLongestMessage) return false;
            if (fragment.traffic != TrafficKind::Event) continue;
            if (fragment.first) message_.clear();
            const std::span<const std::byte> bytes = fragment.payload ? fragment.payload->bytes() : std::span<const std::byte>();
            if (message_.size() + bytes.size() > fragment.record_size) return false;
            message_.insert(message_.end(), bytes.begin(), bytes.end());
            if (fragment.last && message_.size() == fragment.record_size) heard(message_);
        }
        if (result.fragments < fragments.size()) return true;
    }
}

ClusterLink::ClusterLink(QuicIdentity identity, MachineKind machine, const std::string& cluster, const std::string& code)
    : key_(cluster.substr(cluster.find('#') + 1)), addresses_(addresses_in(cluster)), stack_(dials_out(std::move(identity))), link_(QuicStack::reach_link(key_, true)),
      // Another connection's answers may still be under way, so the numbers don't begin where those did.
      last_number_(std::random_device{}()) {
    stack_.reach(key_, addresses_, true);
    Ask pair{.kind = Ask::Kind::Pair, .machine = machine, .code = code_of(code)};
    if (!code.empty()) ask(std::move(pair));
}

std::uint32_t ClusterLink::ask(Ask ask) {
    ask.number = ++last_number_;
    asked_.push_back({std::move(ask)});
    return last_number_;
}

std::uint32_t ClusterLink::list() { return ask({.kind = Ask::Kind::List}); }
std::uint32_t ClusterLink::make(std::string name) { return ask({.kind = Ask::Kind::Make, .board = new_board_id(), .name = std::move(name)}); }
std::uint32_t ClusterLink::rename(std::uint64_t board, std::string name) { return ask({.kind = Ask::Kind::Rename, .board = board, .name = std::move(name)}); }
std::uint32_t ClusterLink::open(std::uint64_t board) { return ask({.kind = Ask::Kind::Open, .board = board}); }

std::optional<Answer> ClusterLink::poll() {
    hear_link();
    reader_.read(stack_, link_, [this](std::span<const std::byte> bytes) {
        if (auto answer = read_answer(bytes)) take(std::move(*answer));
    });
    for (Asked& a : asked_) a.sent = a.sent || (connected_ && send_message(stack_, link_, bytes_of(a.ask)));
    if (answers_.empty()) return std::nullopt;
    Answer next = std::move(answers_.front());
    answers_.pop_front();
    return next;
}

void ClusterLink::hear_link() {
    std::array<LinkStatus, 8> statuses;
    for (std::size_t count = statuses.size(); count == statuses.size();) {
        count = stack_.poll_status(statuses);
        for (std::size_t i = 0; i < count; ++i) {
            const LinkStatusKind kind = statuses[i].kind;
            if (kind == LinkStatusKind::RecordFailed) continue;
            const auto stats = stack_.link_stats(link_);
            if (connected_ && stats) heard_before_ = stats->packets_received;
            connected_ = kind == LinkStatusKind::Up;
            failed_ = kind == LinkStatusKind::Error;
            // The answers of the connection before may be lost.
            if (connected_)
                for (Asked& a : asked_) a.sent = false;
            if (failed_ && stats && stats->key_refused) not_paired_ = true;
        }
    }
}

// Any answer says that this machine is paired, so its code has done its work.
void ClusterLink::take(Answer answer) {
    not_paired_ = false;
    std::vector<std::string> named = answer.cluster;
    // The one outside stands last, and is kept while the main node doesn't know of one.
    const std::string outside = answer.cluster_outside.empty() ? addresses_.back() : answer.cluster_outside;
    if (std::find(named.begin(), named.end(), outside) == named.end()) named.push_back(outside);
    if (!answer.cluster.empty() && named != addresses_) {
        addresses_ = std::move(named);
        stack_.reach(key_, addresses_, true);
    }
    std::erase_if(asked_, [](const Asked& a) { return a.ask.kind == Ask::Kind::Pair; });
    if (answer.number) {
        const auto at = std::find_if(asked_.begin(), asked_.end(), [&](const Asked& a) { return a.ask.number == answer.number; });
        if (at == asked_.end()) return;
        if (!answer.more) asked_.erase(at);
    }
    answers_.push_back(std::move(answer));
}

std::string ClusterLink::endpoint_of(const std::vector<std::string>& addresses) const {
    std::string all;
    for (const std::string& address : addresses) all += (all.empty() ? "" : ",") + address;
    return all + "#" + key_;
}

std::string ClusterLink::cluster() const { return endpoint_of(addresses_); }

std::string ClusterLink::board_endpoint(const Answer& answer) const {
    const auto stats = stack_.link_stats(link_);
    const std::string reached = stats ? stats->peer_path : std::string(), host = reached.substr(0, reached.rfind(':') + 1);
    // A network with IPv6 only has a name of its own for the address outside.
    const bool translated = reached.starts_with('[') && std::find(answer.cluster.begin(), answer.cluster.end(), reached) == answer.cluster.end();
    const bool from_outside = !answer.cluster_outside.empty() && (translated || answer.cluster_outside.starts_with(host));
    std::vector<std::string> addresses;
    if (!from_outside) addresses.push_back(host + std::to_string(answer.port));
    if (!answer.outside.empty()) addresses.push_back(answer.outside);
    if (addresses.empty()) return {};
    char hex[16];
    char* end = std::to_chars(hex, hex + sizeof(hex), answer.board, 16).ptr;
    return endpoint_of(addresses) + (answer.board ? "/" + std::string(hex, end) : "");
}

void ClusterLink::set_address(const std::string& address) {
    std::erase(addresses_, address);
    addresses_.insert(addresses_.begin(), address);
    stack_.reach(key_, addresses_, true);
}

std::string ClusterLink::problem() const {
    const auto stats = stack_.link_stats(link_);
    return !stack_.error().empty() ? stack_.error() : failed_ && stats ? stats->last_failure : std::string();
}

bool ClusterLink::heard() const {
    const auto stats = stack_.link_stats(link_);
    return stats && stats->packets_received > heard_before_;
}

} // namespace dv::net
