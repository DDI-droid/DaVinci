#include "cluster.hpp"

#include <algorithm>
#include <array>
#include <chrono>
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
        for (std::size_t i = 0; i < count; ++i) {
            const auto& status = statuses[i];
            if (status.kind == net::LinkStatusKind::Candidate) devices_[status.link].key = net::key_fingerprint(status.peer_key);
            else if (auto at = devices_.find(status.link); at != devices_.end()) {
                if (status.kind == net::LinkStatusKind::Up) { at->second.connected = true; at->second.needs_initial = true; }
                else if (status.kind == net::LinkStatusKind::Down || status.kind == net::LinkStatusKind::Error) at->second.connected = false;
            }
        }
    }
    for (auto at = devices_.begin(); at != devices_.end();) {
        if (hear(at->first, at->second)) {
            Device& device = at->second;
            if (device.connected && device.paired && device.needs_initial && !latest_.empty()) {
                device.pending = latest_;
                device.needs_initial = false;
            }
            if (device.connected && !device.pending.empty() && net::send_message(stack_, at->first, device.pending)) device.pending.clear();
            ++at;
            continue;
        }
        stack_.refuse(at->first);
        at = devices_.erase(at);
    }
}

void Cluster::tell(const net::Answer& news) {
    latest_ = net::bytes_of(news);
    for (auto& [link, device] : devices_)
        if (device.paired && device.connected) device.pending = latest_;
}

bool Cluster::is_node(net::LinkId device) const {
    const std::vector<pairing::Device> paired = paired_.list();
    const auto at = devices_.find(device);
    return at != devices_.end() && std::any_of(paired.begin(), paired.end(), [&](const pairing::Device& d) { return d.key == at->second.key && d.kind == pairing::kNode; });
}

std::vector<net::ClusterMachine> Cluster::machines(const std::function<std::vector<std::uint64_t>(const std::string&)>& boards_for) {
    const auto paired = paired_.list();
    std::erase_if(presence_, [&](const auto& item) {
        return std::none_of(paired.begin(), paired.end(), [&](const pairing::Device& device) { return device.key == item.first; });
    });
    const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    std::vector<net::ClusterMachine> result;
    for (const pairing::Device& device : paired) {
        auto boards = boards_for(device.key);
        const bool connected = !boards.empty() || std::any_of(devices_.begin(), devices_.end(), [&](const auto& item) {
            return item.second.paired && item.second.connected && item.second.key == device.key;
        });
        Presence& status = presence_[device.key];
        if (connected != status.connected) { status.connected = connected; status.since_ms = now; }
        net::ClusterMachine machine;
        machine.key = device.key;
        machine.name = device.kind + " " + device.key.substr(0, pairing::kNameKeyChars);
        machine.kind = device.kind == pairing::kNode ? MachineKind::Node : MachineKind::IPad;
        machine.connected = status.connected;
        machine.since_ms = status.since_ms;
        machine.boards = std::move(boards);
        result.push_back(std::move(machine));
    }
    return result;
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
