#include "port_mapping.hpp"

#include <arpa/inet.h>
#include <miniupnpc.h>
#include <net/if.h>
#include <netinet/in.h>
#include <pcpnatpmp.h>
#include <poll.h>
#include <sys/socket.h>
#include <upnpcommands.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <memory>
#include <mutex>
#include <sstream>

#include "davinci/net/quic/udp.hpp"

namespace dv::net::quic {

namespace {

constexpr std::uint32_t kPcpResponseMs = 2000;
constexpr std::uint32_t kOpenWaitMs = 3500;
constexpr std::uint32_t kRetryMs = 30000;
constexpr int kPcpVersion = 2;
constexpr int kOnlyWithoutAnEnd = 725; // UPnP's error of a router that gives no port for a time.
// An address in /proc/net/if_inet6 that is temporary, deprecated, not usable yet or taken.
constexpr unsigned long kPassingAddress = 0x01 | 0x20 | 0x40 | 0x08;

std::once_flag library_quiet;

// As an endpoint has it.
std::string text_of(const in6_addr& address) {
    char text[INET6_ADDRSTRLEN] = {};
    if (IN6_IS_ADDR_V4MAPPED(&address)) return ::inet_ntop(AF_INET, &address.s6_addr[12], text, sizeof(text));
    return "[" + std::string(::inet_ntop(AF_INET6, &address, text, sizeof(text))) + "]";
}

// Not one that only a home or a provider knows, as a router names when it is behind another.
bool is_public(const std::string& address) {
    in_addr v4{};
    if (::inet_pton(AF_INET, address.c_str(), &v4) != 1) return address.starts_with("[2") || address.starts_with("[3");
    const std::uint32_t bits = ntohl(v4.s_addr);
    return bits >> 24 != 10 && bits >> 20 != 0xAC1 && bits >> 16 != 0xC0A8 && bits >> 22 != 0x191;
}

// A router, and this machine's address and port that it is to let others in at.
struct Way {
    sockaddr_storage router{}, own{};
};

std::optional<Way> ipv4_way(const std::string& gateway, std::uint16_t gateway_port, std::uint16_t local_port) {
    Way way;
    if (!parse_address(gateway + ":" + std::to_string(gateway_port), way.router) || !source_for(way.router, way.own)) return std::nullopt;
    set_port(way.own, local_port);
    return way;
}

sockaddr_storage ipv6_address(const std::string& hex, std::uint16_t port, unsigned network) {
    sockaddr_storage out{};
    auto& address = reinterpret_cast<sockaddr_in6&>(out);
    address.sin6_family = AF_INET6;
    address.sin6_port = htons(port);
    address.sin6_scope_id = network;
    for (std::size_t i = 0; i < 16; ++i) address.sin6_addr.s6_addr[i] = static_cast<std::uint8_t>(std::stoul(hex.substr(2 * i, 2), nullptr, 16));
    return out;
}

// The default route's router, and this machine's own global address on that network, which lasts.
std::optional<Way> ipv6_way(std::uint16_t gateway_port, std::uint16_t local_port) {
    std::string line, skipped, router, network;
    for (std::ifstream routes("/proc/net/ipv6_route"); network.empty() && std::getline(routes, line);) {
        std::istringstream fields(line);
        std::string bits, name;
        fields >> skipped >> bits >> skipped >> skipped >> router >> skipped >> skipped >> skipped >> skipped >> name;
        if (bits == "00" && router.find_first_not_of('0') != std::string::npos) network = name;
    }
    for (std::ifstream addresses("/proc/net/if_inet6"); !network.empty() && std::getline(addresses, line);) {
        std::istringstream fields(line);
        std::string own, flags, name;
        fields >> own >> skipped >> skipped >> skipped >> flags >> name;
        const bool global = own.starts_with('2') || own.starts_with('3');
        if (name != network || !global || (std::stoul(flags, nullptr, 16) & kPassingAddress)) continue;
        return Way{ipv6_address(router, gateway_port, ::if_nametoindex(network.c_str())), ipv6_address(own, local_port, 0)};
    }
    return std::nullopt;
}

// A mapping, or over IPv6 an opening, asked of the router through libpcpnatpmp, which speaks PCP and falls back to NAT-PMP by itself and renews while it is pumped.
class PcpSession {
public:
    static std::unique_ptr<PcpSession> open(Way way, std::uint32_t lifetime) {
        std::unique_ptr<PcpSession> session(new PcpSession());
        session->ctx_ = pcp_init(DISABLE_AUTODISCOVERY, nullptr);
        if (session->ctx_ == nullptr) return nullptr;
        pcp_set_response_timeout(session->ctx_, kPcpResponseMs);
        if (pcp_add_server(session->ctx_, reinterpret_cast<sockaddr*>(&way.router), kPcpVersion) < 0) return nullptr;
        // Outside the same port, at whichever IPv4 address the router has.
        sockaddr_storage wished = way.own;
        if (wished.ss_family == AF_INET) reinterpret_cast<sockaddr_in&>(wished).sin_addr.s_addr = 0;
        session->flow_ =
            pcp_new_flow(session->ctx_, reinterpret_cast<sockaddr*>(&way.own), nullptr, reinterpret_cast<sockaddr*>(&wished), IPPROTO_UDP, lifetime, nullptr);
        if (session->flow_ == nullptr) return nullptr;
        return session;
    }

    ~PcpSession() {
        if (flow_ != nullptr) pcp_close_flow(flow_);
        if (ctx_ != nullptr) pcp_terminate(ctx_, 1);
    }

    // Runs the library for up to wait_ms and returns the state the mapping is in.
    pcp_fstate_e pump(int wait_ms) {
        timeval next{0, 0};
        pcp_pulse(ctx_, &next);
        const int due = static_cast<int>(next.tv_sec * 1000 + next.tv_usec / 1000);
        pollfd poller{pcp_get_socket(ctx_), POLLIN, 0};
        const int timeout = std::clamp(due, 10, wait_ms);
        if (poller.fd >= 0) ::poll(&poller, 1, timeout);
        else std::this_thread::sleep_for(std::chrono::milliseconds(timeout));
        timeval after{0, 0};
        pcp_pulse(ctx_, &after);
        pcp_fstate_e state = pcp_state_processing;
        pcp_eval_flow_state(flow_, &state);
        return state;
    }

    bool result(MappedAddress& out) const {
        std::size_t count = 0;
        pcp_flow_info_t* info = pcp_flow_get_info(flow_, &count);
        if (info == nullptr) return false;
        bool found = false;
        for (std::size_t i = 0; i < count && !found; ++i) {
            if (info[i].result != pcp_state_succeeded) continue;
            out.address = text_of(info[i].ext_ip);
            out.port = ntohs(info[i].ext_port);
            const std::time_t left = info[i].recv_lifetime_end - std::time(nullptr);
            out.lifetime_seconds = left > 0 ? static_cast<std::uint32_t>(left) : 1;
            found = true;
        }
        std::free(info);
        return found;
    }

private:
    PcpSession() = default;

    pcp_ctx_t* ctx_ = nullptr;
    pcp_flow_t* flow_ = nullptr;
};

// A mapping, or over IPv6 an opening, asked of an Internet Gateway Device through miniupnpc, found by discovery or from its description's address.
class UpnpSession {
public:
    static std::unique_ptr<UpnpSession> open(const PortMappingConfig& config, std::uint16_t local_port, bool ipv6) {
        std::unique_ptr<UpnpSession> session(new UpnpSession());
        session->ipv6_ = ipv6;
        session->port_ = std::to_string(local_port);
        session->lifetime_ = config.lifetime_seconds;
        char lan[64] = {};
        int found = UPNP_NO_IGD;
        if (!config.upnp_root_url.empty()) {
            if (UPNP_GetIGDFromUrl(config.upnp_root_url.c_str(), &session->urls_, &session->data_, lan, sizeof(lan)) == 1) found = UPNP_CONNECTED_IGD;
        } else {
            // All at once, as each look on its own takes this long when nothing answers, and a stop waits for it. Over IPv6 it looks twice.
            const int wait_ms = ipv6 ? 1000 : 1500;
            constexpr const char* kRouters[] = {"urn:schemas-upnp-org:device:InternetGatewayDevice:1", "urn:schemas-upnp-org:service:WANIPConnection:1",
                                                "urn:schemas-upnp-org:service:WANPPPConnection:1", nullptr};
            int error = 0;
            UPNPDev* devices = upnpDiscoverDevices(kRouters, wait_ms, nullptr, nullptr, UPNP_LOCAL_PORT_ANY, ipv6, 2, &error, 1);
            if (devices != nullptr) {
                char wan[64] = {};
                found = UPNP_GetValidIGD(devices, &session->urls_, &session->data_, lan, sizeof(lan), wan, sizeof(wan));
                freeUPNPDevlist(devices);
            }
        }
        session->have_urls_ = found > UPNP_NO_IGD;
        // Over IPv6 the router's own address outside doesn't matter.
        if (found != UPNP_CONNECTED_IGD && !(ipv6 && session->have_urls_)) return nullptr;
        session->lan_ = lan;
        return session;
    }

    ~UpnpSession() {
        if (mapped_ && ipv6_) UPNP_DeletePinhole(urls_.controlURL_6FC, data_.IPv6FC.servicetype, opening_);
        else if (mapped_) UPNP_DeletePortMapping(urls_.controlURL, data_.first.servicetype, port_.c_str(), "UDP", nullptr);
        if (have_urls_) FreeUPNPUrls(&urls_);
    }

    // Asks, or asks again to renew.
    bool map(MappedAddress& out) { return ipv6_ ? open_ipv6(out) : map_ipv4(out); }

private:
    UpnpSession() = default;

    // The router lets others in at this machine's own address.
    bool open_ipv6(MappedAddress& out) {
        const std::string lease = std::to_string(lifetime_), udp = std::to_string(IPPROTO_UDP);
        const int result = UPNP_AddPinhole(urls_.controlURL_6FC, data_.IPv6FC.servicetype, "", "0", lan_.c_str(), port_.c_str(), udp.c_str(), lease.c_str(), opening_);
        if (result != UPNPCOMMAND_SUCCESS) return false;
        mapped_ = true;
        out.address = "[" + lan_ + "]";
        out.port = static_cast<std::uint16_t>(std::stoul(port_));
        out.lifetime_seconds = lifetime_;
        return true;
    }

    // The router's own address is what the outside reaches.
    bool map_ipv4(MappedAddress& out) {
        char external[64] = {};
        if (UPNP_GetExternalIPAddress(urls_.controlURL, data_.first.servicetype, external) != UPNPCOMMAND_SUCCESS || external[0] == '\0') return false;
        const std::string lease = std::to_string(lifetime_);
        int result = UPNP_AddPortMapping(urls_.controlURL, data_.first.servicetype, port_.c_str(), port_.c_str(), lan_.c_str(), "DaVinci", "UDP", nullptr, lease.c_str());
        if (result == kOnlyWithoutAnEnd)
            result = UPNP_AddPortMapping(urls_.controlURL, data_.first.servicetype, port_.c_str(), port_.c_str(), lan_.c_str(), "DaVinci", "UDP", nullptr, "0");
        if (result != UPNPCOMMAND_SUCCESS) return false;
        mapped_ = true;
        out.address = external;
        out.port = static_cast<std::uint16_t>(std::stoul(port_));
        out.lifetime_seconds = lifetime_;
        out.upnp_root_url = urls_.rootdescURL;
        return true;
    }

    UPNPUrls urls_{};
    IGDdatas data_{};
    bool ipv6_ = false;
    bool have_urls_ = false;
    bool mapped_ = false;
    char opening_[8] = {}; // The router's name for what it opened over IPv6.
    std::string lan_;
    std::string port_;
    std::uint32_t lifetime_ = 0;
};

} // namespace

std::string PortMapper::default_gateway() {
    std::ifstream routes("/proc/net/route");
    std::string line;
    std::getline(routes, line);
    while (std::getline(routes, line)) {
        std::istringstream fields(line);
        std::string interface_name;
        std::string destination;
        std::string gateway;
        if (!(fields >> interface_name >> destination >> gateway) || destination != "00000000") continue;
        const std::uint32_t value = static_cast<std::uint32_t>(std::stoul(gateway, nullptr, 16));
        const std::uint8_t bytes[4] = {static_cast<std::uint8_t>(value & 0xFF), static_cast<std::uint8_t>((value >> 8) & 0xFF),
                                       static_cast<std::uint8_t>((value >> 16) & 0xFF), static_cast<std::uint8_t>(value >> 24)};
        char text[32];
        std::snprintf(text, sizeof(text), "%u.%u.%u.%u", bytes[0], bytes[1], bytes[2], bytes[3]);
        return text;
    }
    return {};
}

PortMapper::PortMapper(const PortMappingConfig& config, std::uint16_t local_port) : config_(config), local_port_(local_port) {
    std::call_once(library_quiet, [] { pcp_log_level = PCP_LOGLVL_NONE; });
    over_ipv4_ = std::thread([this] { run(false); });
    // A router that is named by its address is asked only there.
    if (config.gateway.empty()) over_ipv6_ = std::thread([this] { run(true); });
}

PortMapper::~PortMapper() {
    stopping_ = true;
    over_ipv4_.join();
    if (over_ipv6_.joinable()) over_ipv6_.join();
}

std::optional<MappedAddress> PortMapper::mapped() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return mapped_;
}

std::optional<MappedAddress> PortMapper::opened() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return opened_;
}

// Nobody outside reaches an address that isn't public.
void PortMapper::publish(bool ipv6, std::optional<MappedAddress> value) {
    if (value && !is_public(value->address)) value.reset();
    std::lock_guard<std::mutex> lock(mutex_);
    (ipv6 ? opened_ : mapped_) = std::move(value);
}

void PortMapper::rest(std::uint32_t milliseconds) const {
    for (std::uint32_t slept = 0; slept < milliseconds && !stopping_; slept += 20) std::this_thread::sleep_for(std::chrono::milliseconds(20));
}

void PortMapper::run(bool ipv6) {
    PortMappingConfig config = config_;
    if (ipv6) config.upnp_root_url.clear(); // It names the router over IPv4.
    std::unique_ptr<PcpSession> pcp;
    std::unique_ptr<UpnpSession> upnp;
    std::string asked_from; // This machine's address that the UPnP router sends to.
    auto renew_at = std::chrono::steady_clock::time_point::max();
    const auto way_now = [&] {
        return ipv6 ? ipv6_way(config.gateway_port, local_port_)
                    : ipv4_way(config.gateway.empty() ? default_gateway() : config.gateway, config.gateway_port, local_port_);
    };
    const auto own = [](const std::optional<Way>& way) { return way ? format_address(way->own) : std::string(); };
    while (!stopping_) {
        if (pcp != nullptr) {
            const pcp_fstate_e state = pcp->pump(200);
            MappedAddress current;
            if (state == pcp_state_succeeded && pcp->result(current)) {
                publish(ipv6, current);
            } else if (state == pcp_state_failed) {
                pcp.reset();
                publish(ipv6, std::nullopt);
            }
            continue;
        }
        if (upnp != nullptr) {
            rest(200);
            if (std::chrono::steady_clock::now() < renew_at) continue;
            MappedAddress current;
            if (own(way_now()) == asked_from && upnp->map(current)) {
                publish(ipv6, current);
                renew_at = std::chrono::steady_clock::now() + std::chrono::seconds(std::max<std::uint32_t>(1, current.lifetime_seconds / 2));
            } else {
                upnp.reset();
                publish(ipv6, std::nullopt);
            }
            continue;
        }
        const std::optional<Way> way = way_now();
        if (way && config.upnp_root_url.empty()) {
            pcp = PcpSession::open(*way, config.lifetime_seconds);
            if (pcp != nullptr) {
                MappedAddress current;
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(kOpenWaitMs);
                pcp_fstate_e state = pcp_state_processing;
                while (!stopping_ && state == pcp_state_processing && std::chrono::steady_clock::now() < deadline) state = pcp->pump(100);
                if (state == pcp_state_succeeded && pcp->result(current)) {
                    publish(ipv6, current);
                    continue;
                }
                pcp.reset();
            }
        }
        if (config.upnp && !stopping_ && (way || !ipv6)) {
            asked_from = own(way);
            upnp = UpnpSession::open(config, local_port_, ipv6);
            MappedAddress current;
            if (upnp != nullptr && upnp->map(current)) {
                publish(ipv6, current);
                renew_at = std::chrono::steady_clock::now() + std::chrono::seconds(std::max<std::uint32_t>(1, current.lifetime_seconds / 2));
                continue;
            }
            upnp.reset();
        }
        if (!config.upnp_root_url.empty()) {
            config.upnp_root_url.clear(); // Another router by now, or the same one started again.
            continue;
        }
        rest(kRetryMs);
    }
}

} // namespace dv::net::quic
