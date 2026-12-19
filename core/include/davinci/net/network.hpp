#pragma once
#include <chrono>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include "davinci/framework.hpp"
#include "davinci/net/quic/quic_stack.hpp"
#include "davinci/world.hpp"

// A machine's network system: it reaches the peer of every connection end in its own tree and writes how each is doing.
namespace dv::net {

struct NetworkConfig {
    bool main = false; // The main node: it creates its own machine element and takes every machine's connection.
    MachineKind kind = MachineKind::Node; // What this machine says it is in its first message to the main node.
    std::string commit = build_commit();
    std::string main_endpoint; // "host:port#key": where a machine dials the main node while it has no connection end to it.
};

// The first message a machine sends the main node on every connection to it: 'M', its kind, then its commit.
inline constexpr std::size_t kFirstMessageBytes = 42;

class Network {
public:
    // Registers the system "dv.network" on the world; the stack must outlive this object.
    Network(World& w, QuicStack& stack, NetworkConfig config);
    ~Network();
    Network(const Network&) = delete;
    Network& operator=(const Network&) = delete;

    // This machine's element: the main node's at once, another machine's once its tree holds it.
    Id machine() const { return machine_; }
    // The link reaching an end's peer; zero if the end is not this machine's.
    LinkId link_of(Id end) const;
    // Empty unless the network cannot run, such as a main node whose machine element is taken.
    const std::string& error() const { return error_; }
    // The key hook for a machine's stack: the main node takes every key, which its pairing system accepts; another machine takes only the keys it reaches.
    static PeerKeyHook peer_hook(bool main);

private:
    struct LinkView {
        std::string key;
        ConnectionStatus status = ConnectionStatus::Connecting;
        std::string reason;
        bool hello_sent = false;
        std::vector<std::uint8_t> message;
        std::chrono::steady_clock::time_point since = std::chrono::steady_clock::now();
    };
    struct EndLink {
        LinkId link = 0;
        std::string key;
        bool dial = false;
        bool reached = false;
        std::vector<std::string> endpoints;
    };

    void step(World& w);
    void find_machine(World& w);
    void poll();
    void receive(World& w);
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
    std::unordered_map<std::uint64_t, EndLink> ends_;
    EndLink config_dial_;
    LinkId main_link_ = 0;
    std::chrono::steady_clock::time_point addresses_at_{};
    std::chrono::steady_clock::time_point paths_at_{};
};

} // namespace dv::net
