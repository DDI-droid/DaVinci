#include "cluster.hpp"

#include <array>
#include <optional>
#include <span>
#include <utility>

#include "davinci/net/limits.hpp"

namespace dv::node_process {

namespace {

net::QuicConfig config_for(const net::QuicIdentity& identity, const std::string& listen, const pairing::Paired& paired, bool port_mapping) {
    net::QuicConfig config;
    config.limits = net::default_limits();
    config.identity = identity;
    config.listen = {listen};
    config.port_mapping.enabled = port_mapping;
    config.accept_peer = [&paired](std::span<const std::byte> key) { return paired.has(net::key_fingerprint(key)) || paired.expects_one(); };
    return config;
}

} // namespace

Cluster::Cluster(const net::QuicIdentity& identity, const std::string& listen, pairing::Paired& paired, Asked asked, bool port_mapping)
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
