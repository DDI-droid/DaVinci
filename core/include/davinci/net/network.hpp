#pragma once
#include <array>
#include <chrono>
#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "davinci/framework.hpp"
#include "davinci/net/links.hpp"
#include "davinci/net/quic/quic_stack.hpp"
#include "davinci/net/reassembly.hpp"
#include "davinci/world.hpp"

// A machine's network system: it reaches the peer of every connection end in its own tree and writes how each is doing.
namespace dv::net {

// The secret in a pairing link, which a device shows the main node once.
using PairingCode = std::array<std::uint8_t, 16>;

enum class PairResult : uint8_t { Refused, Saving, Paired };

// The devices a main node takes: those on its list, and one more while a code waits for it. has and expects_one answer from memory, also on the stack's key thread.
class PairedDevices {
public:
    virtual ~PairedDevices() = default;
    virtual bool has(const std::string& key) const = 0;
    virtual bool expects_one() const = 0;
    // Asked once a second: the list is read again beside the steps, and what another program changed counts from then on.
    virtual void refresh() = 0;
    // Puts the device on the list if it shows the code that waits. The list is saved beside the steps, so whoever asks goes on asking while that lasts.
    virtual PairResult pair(const std::string& key, MachineKind kind, const PairingCode& code) = 0;
};

struct NetworkConfig {
    bool main = false; // The main node: it creates its own machine entity and takes the connections of the machines it lets in.
    MachineKind kind = MachineKind::Node; // What this machine says it is in its first message to the main node.
    std::string commit = build_commit();
    std::string main_endpoint; // "host:port#key": where a machine dials the main node while it has no connection end to it.
    std::string code; // The code of the pairing link, in hex: a machine shows it to the main node until it is let in.
    PairedDevices* paired = nullptr; // Whom the main node lets in; without a list every machine, as tests and benches do.
};

// The first message a machine sends the main node on every connection to it: 'M', its kind, its commit, then its pairing code, zeros without one.
inline constexpr std::size_t kFirstMessageBytes = 58;

class Network final : public Links {
public:
    // Registers the system "dv.network" in Receive, right before "dv.sync"; the stack must outlive this object.
    Network(World& w, QuicStack& stack, NetworkConfig config);
    ~Network() override;
    Network(const Network&) = delete;
    Network& operator=(const Network&) = delete;

    Stack& stack() override { return stack_; }
    const QueueLimits& limits() const override { return stack_.limits(); }
    // This machine's element: the main node's at once, another machine's once its tree holds it.
    Id machine() const override { return machine_; }
    // A main node with a list gives a link only while its device is let in and connected, so nothing is ever sent on another.
    LinkId link_of(Id end) const override;
    LinkId main_link() const override { return main_link_; }
    LinkEpoch epoch(LinkId link) const override;
    std::uint64_t connection(LinkId link) const override;
    void handle(TrafficKind traffic, Handler handler) override;
    void carry_streams(StreamCarrier* carrier) override { stack_.carry_streams(carrier); }
    void wake() override { stack_.wake(); }
    // The main node is reached at another address from now on, "host:port#key"; false, and nothing changes, unless the key is the one it had.
    bool set_main_endpoint(const std::string& endpoint);
    // Empty unless the network cannot run, such as a main node whose machine element is taken.
    const std::string& error() const { return error_; }
    // The main node turned this machine away because it isn't paired, or no longer is: it needs a new code.
    bool not_paired() const { return not_paired_; }
    // The key hook for a machine's stack: a main node without a list takes every key; another machine takes only the keys it reaches.
    static PeerKeyHook peer_hook(bool main);
    // The key hook for a main node's stack: the keys on its list, and any other only while a code waits.
    static PeerKeyHook peer_hook(const PairedDevices& paired);

private:
    struct LinkView {
        std::string key;
        ConnectionStatus status = ConnectionStatus::Connecting;
        std::string reason;
        bool hello_sent = false;
        LinkEpoch epoch = 0;
        std::uint64_t connection = 0;
        std::chrono::steady_clock::time_point since = std::chrono::steady_clock::now();
    };
    // A device the main node hasn't let in: its link carries nothing but its first message, and what came with that waits.
    struct Stranger {
        std::string key;
        std::optional<Arrival> first;
        std::vector<Arrival> early;
        bool refused = false;
    };
    struct EndLink {
        LinkId link = 0;
        std::string key;
        bool dial = false;
        bool reached = false;
        std::vector<std::string> endpoints;
    };
    // One link's receiver: whole records out of the stack's fragments, each copied once into one buffer.
    struct Inbound final : ReassemblySink {
        Inbound(Network& net, LinkId link, ReassemblyLimits limits);
        void chunk(const RecordFragment& fragment) override;
        void completed(const RecordFragment& last, std::span<const BufferHandle> pieces, bool streamed) override;
        void aborted(TrafficKind traffic, ChannelId channel, RecordId id, AbortReason reason) override;

        struct Open {
            TrafficKind traffic = TrafficKind::State;
            ChannelId channel = 0;
            std::vector<std::byte> bytes;
        };
        Open& open(const RecordFragment& fragment);

        Network& net;
        LinkId link;
        Reassembler reassembler;
        std::vector<Open> records;
    };

    void step(World& w);
    void find_machine(World& w);
    void poll();
    void came_up(LinkId link, const std::string& key);
    void receive();
    void read(LinkId link);
    void check_devices(World& w, std::chrono::steady_clock::time_point now);
    void let_in(LinkId link);
    void turn_away(LinkId link);
    void not_let_in(LinkId link);
    void arrived(Arrival&& arrival);
    void reconcile(World& w);
    void write_addresses(World& w, std::chrono::steady_clock::time_point now);
    void write_states(World& w, std::chrono::steady_clock::time_point now);
    bool reach(const EndLink& end);
    void send_first_message(LinkId link);
    void forget(LinkId link);

    World& w_;
    QuicStack& stack_;
    NetworkConfig config_;
    std::string main_endpoint_;
    std::string main_key_;
    Id machine_;
    std::string error_;
    std::unordered_map<LinkId, LinkView> links_;
    std::uint64_t connections_ = 0;
    std::unordered_map<LinkId, Stranger> strangers_;
    bool not_paired_ = false;
    std::unordered_map<LinkId, std::unique_ptr<Inbound>> inbound_;
    std::array<Handler, 3> handlers_;
    std::array<std::deque<Arrival>, 3> waiting_;
    std::unordered_map<std::uint64_t, EndLink> ends_;
    EndLink config_dial_;
    LinkId main_link_ = 0;
    std::chrono::steady_clock::time_point addresses_at_{};
    std::chrono::steady_clock::time_point paths_at_{};
    std::chrono::steady_clock::time_point devices_at_{};
};

} // namespace dv::net
