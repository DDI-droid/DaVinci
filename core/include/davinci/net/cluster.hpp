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
};

struct Ask {
    enum class Kind : std::uint8_t { Pair, List, Make, Rename, Open };
    Kind kind = Kind::List;
    std::uint32_t number = 0; // Its answer has the same.
    std::uint64_t board = 0; // To rename or to open.
    std::string name; // Of the board to make or to rename.
    MachineKind machine = MachineKind::IPad; // Of the machine that pairs, and the code it shows.
    PairingCode code{};
};

struct Answer {
    std::uint32_t number = 0;
    std::uint64_t board = 0; // The board that was made, renamed or opened.
    std::uint16_t port = 0; // Where an opened board listens; 0 while it still loads, and then a second answer follows.
    std::string why; // Why it wasn't done; empty if it was.
    std::vector<BoardInfo> boards; // The whole list.
};

std::vector<std::byte> bytes_of(const Ask& ask);
std::vector<std::byte> bytes_of(const Answer& answer);
// Nothing if the bytes aren't one.
std::optional<Ask> read_ask(std::span<const std::byte> bytes);
std::optional<Answer> read_answer(std::span<const std::byte> bytes);

inline constexpr std::size_t kLongestAsk = 1024, kLongestAnswer = std::size_t(1) << 20;

// Sends the message as an event of the link; false while the link can't take it.
bool send_message(Stack& stack, LinkId link, std::vector<std::byte> message);

// Puts the messages together that arrive as a link's events.
class MessageReader {
public:
    explicit MessageReader(std::size_t longest) : longest_(longest) {}
    // Hands on each that is whole; false once one is too long, or when the link is gone.
    bool read(Stack& stack, LinkId link, const std::function<void(std::span<const std::byte>)>& heard);

private:
    std::size_t longest_;
    std::vector<std::byte> message_;
};

// A machine's connection to a cluster, kept only in memory. What it asks waits until the cluster is reached, and each ask is answered under the number it gives.
class ClusterLink {
public:
    // The cluster as its pairing link names it, "host:port#key", with the link's code in hex if it has one.
    ClusterLink(QuicIdentity identity, MachineKind machine, const std::string& cluster, const std::string& code = {});

    std::uint32_t list();
    std::uint32_t make(std::string name);
    std::uint32_t rename(std::uint64_t board, std::string name);
    std::uint32_t open(std::uint64_t board);
    // The next answer that has come, without waiting; call it at every step, from one thread.
    std::optional<Answer> poll();

    // Where to reach a board that listens on this port, "host:port#key": at the host where the cluster was reached.
    std::string board_endpoint(std::uint16_t port) const;
    // The cluster is reached at another "host:port" from now on.
    void set_address(const std::string& address);
    bool connected() const { return connected_; }
    // The cluster turned this machine away: it isn't paired, or no longer is, and needs a new code.
    bool not_paired() const { return not_paired_; }
    // Why the last try to reach the cluster failed, in words; empty if none did.
    std::string problem() const;
    // For an app about to be suspended, and once it is back; see QuicStack.
    void pause() { stack_.pause(); }
    void unpause() { stack_.unpause(); }

private:
    struct Asked {
        Ask ask;
        LinkEpoch sent_to = 0;
    };
    std::uint32_t ask(Ask ask);
    void hear_link();
    void send_asks();
    void take(Answer answer);

    std::string address_, key_;
    QuicStack stack_;
    LinkId link_ = 0;
    bool connected_ = false, not_paired_ = false;
    // Names one run of the cluster's node process.
    LinkEpoch run_ = 0;
    std::uint32_t last_number_;
    std::vector<Asked> asked_;
    MessageReader reader_{kLongestAnswer};
    std::deque<Answer> answers_;
};

} // namespace dv::net
