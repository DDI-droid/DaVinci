#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

#include "davinci/net/cluster.hpp"
#include "davinci/net/quic/quic_stack.hpp"
#include "pairing.hpp"

namespace dv::node_process {

// Where a stack listens on this port: at every address of this machine, those over IPv6 too if it has any, or only for this machine itself.
std::vector<std::string> listen_at(bool all_interfaces, std::uint16_t port);
// Whether nothing else listens there.
bool can_listen(const std::string& at);

// The node process on the network, without a world: it hears the paired devices, and lets in the one that shows the code that waits.
class Cluster {
public:
    // `asked` gets what paired devices ask; a device that has just paired asks for the list.
    using Asked = std::function<void(net::LinkId from, const net::Ask& ask)>;
    // With `port_mapping` it asks the router to let the devices in from outside.
    Cluster(const net::QuicIdentity& identity, const std::vector<std::string>& listen, pairing::Paired& paired, Asked asked, bool port_mapping = false);

    // Hears what has come, and turns away who isn't paired, or no longer is.
    void poll();
    // Sends the answer; a device that is away asks again once it is back.
    void answer(net::LinkId to, const net::Answer& answer) { net::send_message(stack_, to, net::bytes_of(answer)); }
    // Sends every paired device that is here what it didn't ask for.
    void tell(const net::Answer& news);
    // Whether it is another node, which joins the boards that run and opens none.
    bool is_node(net::LinkId device) const;
    // Every paired device, including those away; times start when this process observes a change.
    std::vector<net::ClusterMachine> machines(const std::function<std::vector<std::uint64_t>(const std::string&)>& boards_for);
    const net::QuicStack& stack() const { return stack_; }

private:
    struct Device {
        std::string key;
        bool paired = false, connected = false, needs_initial = true;
        std::vector<std::byte> pending;
        net::MessageReader reader;
    };
    bool hear(net::LinkId link, Device& device);

    struct Presence {
        bool connected = false;
        std::int64_t since_ms = 0;
    };
    std::unordered_map<std::string, Presence> presence_;
    pairing::Paired& paired_;
    Asked asked_;
    net::QuicStack stack_;
    std::unordered_map<net::LinkId, Device> devices_;
    std::vector<std::byte> latest_;
};

} // namespace dv::node_process
