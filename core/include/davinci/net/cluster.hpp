#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "davinci/framework.hpp"
#include "davinci/net/quic/quic_stack.hpp"

// A cluster and its boards, outside every board: its node process lets a machine in once, lists the boards, and says where the one it opens listens.
namespace dv::net {

// The secret in a pairing link, which a machine shows the cluster once.
using PairingCode = std::array<std::uint8_t, 16>;

// A board as the cluster's list has it.
struct BoardInfo {
    std::uint64_t id = 0;
    std::string name;
    std::int64_t opened_ms = 0; // When it was last opened, in milliseconds since 1970.
    bool runs = false; // It listens, so opening it takes no loading.
    bool operator==(const BoardInfo&) const = default;
};

// A paired machine, or the main node; since_ms is zero if its last transition was not observed.
struct ClusterMachine {
    std::string key, name;
    MachineKind kind = MachineKind::None;
    bool main = false, connected = false;
    std::int64_t since_ms = 0;
    std::vector<std::uint64_t> boards;
    bool operator==(const ClusterMachine&) const = default;
};

struct Ask {
    enum class Kind : std::uint8_t { Pair, List, Make, Rename, Open };
    Kind kind = Kind::List;
    std::uint32_t number = 0; // Its answer has the same.
    std::uint64_t board = 0; // The one to rename or to open; for one to make its new id, so an ask that comes twice makes one board.
    std::string name; // Of the board to make or to rename.
    MachineKind machine = MachineKind::IPad; // Of the machine that pairs, and the code it shows.
    PairingCode code{};
};

struct Answer {
    std::uint32_t number = 0; // 0 when nobody asked: where the cluster is dialed has changed.
    std::uint64_t board = 0; // As it was asked.
    std::uint16_t port = 0; // Where an opened board listens; 0 while it still loads.
    std::string outside; // Where its router lets an opened board be reached from outside, "ip:port"; empty while none is known.
    bool more = false; // Another answer to the same ask follows, once the board listens or its router has said where it is reached.
    std::string why; // Why it wasn't done; empty if it was.
    std::vector<std::string> cluster; // Where the cluster is dialed at home and at the address its user named, in this order.
    std::string cluster_outside; // The same from outside, after those; empty while its router gives it none.
    std::vector<BoardInfo> boards; // The whole list.
    std::vector<ClusterMachine> machines; // Main node and all paired devices, including those away.
};

std::vector<std::byte> bytes_of(const Ask& ask);
std::vector<std::byte> bytes_of(const Answer& answer);
// Nothing if the bytes aren't one.
std::optional<Ask> read_ask(std::span<const std::byte> bytes);
std::optional<Answer> read_answer(std::span<const std::byte> bytes);

std::uint64_t new_board_id();

// Sends the message as an event of the link; false if the link can't take it now.
bool send_message(Stack& stack, LinkId link, std::vector<std::byte> message);

// Puts the messages together that arrive as a link's events.
class MessageReader {
public:
    // Hands on each that is whole; false once one is too long or longer than it says, or when the link is gone.
    bool read(Stack& stack, LinkId link, const std::function<void(std::span<const std::byte>)>& heard);

private:
    std::vector<std::byte> message_;
};

// The addresses that "host:port,host:port#key" names, in the order they are dialed.
std::vector<std::string> addresses_in(const std::string& endpoint);

// A machine's connection to a cluster, kept only in memory. What it asks waits until the cluster is reached, goes again when that is reached anew, and is answered under the number it gives.
class ClusterLink {
public:
    // The cluster as its pairing link or cluster() names it, "host:port,host:port#key", with the link's code in hex if it has one.
    ClusterLink(QuicIdentity identity, MachineKind machine, const std::string& cluster, const std::string& code = {});

    std::uint32_t list();
    std::uint32_t make(std::string name);
    std::uint32_t rename(std::uint64_t board, std::string name);
    std::uint32_t open(std::uint64_t board);
    // The next answer that has come, without waiting; call it at every step, from one thread.
    std::optional<Answer> poll();

    // The cluster as it named itself last, to keep with the pairing.
    std::string cluster() const;
    // Where to reach the board this answer opened, "host:port,host:port#key": at the host where the cluster was reached, then from outside; from outside only there, so empty until the answer that says where.
    std::string board_endpoint(const Answer& answer) const;
    // The cluster is dialed at this "host:port" too from now on, before the ones it had.
    void set_address(const std::string& address);
    bool connected() const { return connected_; }
    // The cluster turned this machine away: it isn't paired, or no longer is, and needs a new code.
    bool not_paired() const { return not_paired_; }
    // Why the cluster can't be reached, in words, once a try has failed since it last was.
    std::string problem() const;
    // Something has answered where the cluster is dialed since it was last connected, so this network leads there.
    bool heard() const;
    // For an app about to be suspended, and once it is back; see QuicStack.
    void pause() { stack_.pause(); }
    void unpause() { stack_.unpause(); }

private:
    struct Asked {
        Ask ask;
        bool sent = false;
    };
    std::uint32_t ask(Ask ask);
    std::string endpoint_of(const std::vector<std::string>& addresses) const;
    void hear_link();
    void take(Answer answer);

    std::string key_;
    std::vector<std::string> addresses_;
    QuicStack stack_;
    LinkId link_ = 0;
    bool connected_ = false, failed_ = false, not_paired_ = false;
    std::uint64_t heard_before_ = 0; // Packets up to the end of the last connection.
    std::uint32_t last_number_;
    std::vector<Asked> asked_;
    MessageReader reader_;
    std::deque<Answer> answers_;
};

} // namespace dv::net
