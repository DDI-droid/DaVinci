#include "davinci/net/cluster.hpp"

#include <algorithm>
#include <charconv>
#include <memory>
#include <random>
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
    out.str(answer.why);
    for (const BoardInfo& board : answer.boards) {
        out.u64(board.id);
        out.str(board.name);
        out.put(board.opened_ms);
        out.u8(board.runs);
    }
    return std::move(out.buf());
}

std::optional<Answer> read_answer(std::span<const std::byte> bytes) {
    Reader in(bytes);
    Answer answer{in.u32(), in.u64(), in.u16(), {}, false, in.str(), {}, {}, {}};
    while (!in.done()) answer.boards.push_back({in.u64(), in.str(), in.get<std::int64_t>(), in.u8() != 0});
    return if_whole(in, std::move(answer));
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
    : key_(cluster.substr(cluster.find('#') + 1)), stack_(dials_out(std::move(identity))), link_(QuicStack::reach_link(key_, true)),
      // Another connection's answers may still be under way, so the numbers don't begin where those did.
      last_number_(std::random_device{}()) {
    set_address(cluster.substr(0, cluster.find('#')));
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
            connected_ = kind == LinkStatusKind::Up;
            failed_ = kind == LinkStatusKind::Error;
            // The answers of the connection before may be lost.
            if (connected_)
                for (Asked& a : asked_) a.sent = false;
            if (const auto stats = stack_.link_stats(link_); failed_ && stats && stats->key_refused) not_paired_ = true;
        }
    }
}

// Any answer says that this machine is paired, so its code has done its work.
void ClusterLink::take(Answer answer) {
    not_paired_ = false;
    std::erase_if(asked_, [](const Asked& a) { return a.ask.kind == Ask::Kind::Pair; });
    const auto at = std::find_if(asked_.begin(), asked_.end(), [&](const Asked& a) { return a.ask.number == answer.number; });
    if (at == asked_.end()) return;
    const bool loads = at->ask.kind == Ask::Kind::Open && !answer.port && answer.why.empty();
    if (!loads) asked_.erase(at);
    answers_.push_back(std::move(answer));
}

std::string ClusterLink::cluster() const { return addresses_.front() + "#" + key_; }

std::string ClusterLink::board_endpoint(const Answer& answer) const {
    const auto stats = stack_.link_stats(link_);
    const std::string reached = stats && !stats->peer_path.empty() ? stats->peer_path : addresses_.front();
    return reached.substr(0, reached.rfind(':') + 1) + std::to_string(answer.port) + "#" + key_;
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
    return stats && stats->packets_received;
}

} // namespace dv::net
