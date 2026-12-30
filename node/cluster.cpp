#include "cluster.hpp"

#include <algorithm>
#include <array>
#include <optional>
#include <span>
#include <utility>

#include "davinci/net/limits.hpp"
#include "davinci/net/quic/udp.hpp"

namespace dv::node_process {

namespace {

net::QuicConfig config_for(const net::QuicIdentity& identity, const std::vector<std::string>& listen, const pairing::Paired& paired, bool port_mapping) {
    net::QuicConfig config;
    config.limits = net::default_limits();
    config.identity = identity;
    config.listen = listen;
    config.port_mapping.enabled = port_mapping;
    config.accept_peer = [&paired](std::span<const std::byte> key) { return paired.has(net::key_fingerprint(key)) || paired.expects_one(); };
    return config;
}

} // namespace

bool can_listen(const std::string& at) {
    sockaddr_storage address{};
    std::string error;
    return net::quic::parse_address(at, address) && net::quic::UdpSocket::open(address, {.gro = false}, &error);
}

std::vector<std::string> listen_at(bool all_interfaces, std::uint16_t port) {
    const std::string end = ":" + std::to_string(port);
    if (!all_interfaces) return {"127.0.0.1" + end};
    // A port the system chooses would be another one over IPv6.
    if (!port || !can_listen("[::]:0")) return {"0.0.0.0" + end};
    return {"0.0.0.0" + end, "[::]" + end};
}

Cluster::Cluster(const net::QuicIdentity& identity, const std::vector<std::string>& listen, pairing::Paired& paired, Asked asked, bool port_mapping)
    : paired_(paired), asked_(std::move(asked)), stack_(config_for(identity, listen, paired, port_mapping)) {}

void Cluster::poll() {
    std::array<net::LinkStatus, 64> statuses;
    for (std::size_t count = statuses.size(); count == statuses.size();) {
        count = stack_.poll_status(statuses);
        for (std::size_t i = 0; i < count; ++i)
            if (statuses[i].kind == net::LinkStatusKind::Candidate) devices_[statuses[i].link].key = net::key_fingerprint(statuses[i].peer_key);
    }
    for (auto at = devices_.begin(); at != devices_.end();) {
        if (hear(at->first, at->second)) {
            ++at;
            continue;
        }
        stack_.refuse(at->first);
        at = devices_.erase(at);
    }
}

void Cluster::tell(const net::Answer& news) {
    for (const auto& [link, device] : devices_)
        if (device.paired) answer(link, news);
}

bool Cluster::is_node(net::LinkId device) const {
    const std::vector<pairing::Device> paired = paired_.list();
    const auto at = devices_.find(device);
    return at != devices_.end() && std::any_of(paired.begin(), paired.end(), [&](const pairing::Device& d) { return d.key == at->second.key && d.kind == pairing::kNode; });
}

// False for a device that has no place here.
bool Cluster::hear(net::LinkId link, Device& device) {
    const bool was_paired = std::exchange(device.paired, paired_.has(device.key));
    if (!device.paired && (was_paired || !paired_.expects_one())) return false;
    bool welcome = true;
    const bool heard = device.reader.read(stack_, link, [&](std::span<const std::byte> bytes) {
        const std::optional<net::Ask> ask = net::read_ask(bytes);
        if (ask && !device.paired && ask->kind == net::Ask::Kind::Pair) device.paired = paired_.pair(device.key, ask->machine, ask->code);
        welcome = welcome && ask && device.paired;
        if (welcome) asked_(link, *ask);
    });
    return heard && welcome;
}

} // namespace dv::node_process
