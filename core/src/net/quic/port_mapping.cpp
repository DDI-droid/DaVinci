#include "port_mapping.hpp"

#include <arpa/inet.h>
#include <miniupnpc.h>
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

std::once_flag library_quiet;

std::string text_of(const in6_addr& address) {
    char text[INET6_ADDRSTRLEN] = {};
    if (IN6_IS_ADDR_V4MAPPED(&address)) ::inet_ntop(AF_INET, &address.s6_addr[12], text, sizeof(text));
    else ::inet_ntop(AF_INET6, &address, text, sizeof(text));
    return text;
}

// A mapping asked of the router through libpcpnatpmp, which speaks PCP and falls back to NAT-PMP by itself and renews while it is pumped.
class PcpSession {
public:
    static std::unique_ptr<PcpSession> open(const std::string& gateway_text, std::uint16_t gateway_port, std::uint16_t local_port, std::uint32_t lifetime) {
        sockaddr_storage gateway{};
        sockaddr_storage source{};
        if (!parse_address(gateway_text + ":" + std::to_string(gateway_port), gateway) || !source_for(gateway, source)) return nullptr;
        set_port(source, local_port);
        std::unique_ptr<PcpSession> session(new PcpSession());
        session->ctx_ = pcp_init(DISABLE_AUTODISCOVERY, nullptr);
        if (session->ctx_ == nullptr) return nullptr;
        pcp_set_response_timeout(session->ctx_, kPcpResponseMs);
        if (pcp_add_server(session->ctx_, reinterpret_cast<sockaddr*>(&gateway), kPcpVersion) < 0) return nullptr;
        sockaddr_in same_port{};
        same_port.sin_family = AF_INET;
        same_port.sin_port = htons(local_port);
        session->flow_ =
            pcp_new_flow(session->ctx_, reinterpret_cast<sockaddr*>(&source), nullptr, reinterpret_cast<sockaddr*>(&same_port), IPPROTO_UDP, lifetime, nullptr);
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

// A mapping asked of an Internet Gateway Device through miniupnpc, found by discovery or from its description's address.
class UpnpSession {
public:
    static std::unique_ptr<UpnpSession> open(const PortMappingConfig& config, std::uint16_t local_port) {
        std::unique_ptr<UpnpSession> session(new UpnpSession());
        session->port_ = std::to_string(local_port);
        session->lifetime_ = config.lifetime_seconds;
        char lan[64] = {};
        bool found = false;
        if (!config.upnp_root_url.empty()) {
            found = UPNP_GetIGDFromUrl(config.upnp_root_url.c_str(), &session->urls_, &session->data_, lan, sizeof(lan)) == 1;
        } else {
            int error = 0;
            UPNPDev* devices = upnpDiscover(1500, nullptr, nullptr, UPNP_LOCAL_PORT_ANY, 0, 2, &error);
            if (devices != nullptr) {
                char wan[64] = {};
                found = UPNP_GetValidIGD(devices, &session->urls_, &session->data_, lan, sizeof(lan), wan, sizeof(wan)) == UPNP_CONNECTED_IGD;
                freeUPNPDevlist(devices);
            }
        }
        session->have_urls_ = found;
        if (!found) return nullptr;
        session->lan_ = lan;
        return session;
    }

    ~UpnpSession() {
        if (mapped_) UPNP_DeletePortMapping(urls_.controlURL, data_.first.servicetype, port_.c_str(), "UDP", nullptr);
        if (have_urls_) FreeUPNPUrls(&urls_);
    }

    // Asks for the mapping, or renews it; the router's own address is what the outside reaches.
    bool map(MappedAddress& out) {
        char external[64] = {};
        if (UPNP_GetExternalIPAddress(urls_.controlURL, data_.first.servicetype, external) != UPNPCOMMAND_SUCCESS || external[0] == '\0') return false;
        const std::string lease = std::to_string(lifetime_);
        int result = UPNP_AddPortMapping(urls_.controlURL, data_.first.servicetype, port_.c_str(), port_.c_str(), lan_.c_str(), "DaVinci", "UDP", nullptr, lease.c_str());
        if (result != UPNPCOMMAND_SUCCESS)
            result = UPNP_AddPortMapping(urls_.controlURL, data_.first.servicetype, port_.c_str(), port_.c_str(), lan_.c_str(), "DaVinci", "UDP", nullptr, "0");
        if (result != UPNPCOMMAND_SUCCESS) return false;
        mapped_ = true;
        out.address = external;
        out.port = static_cast<std::uint16_t>(std::stoul(port_));
        out.lifetime_seconds = lifetime_;
        out.upnp_root_url = urls_.rootdescURL;
        return true;
    }

private:
    UpnpSession() = default;

    UPNPUrls urls_{};
    IGDdatas data_{};
    bool have_urls_ = false;
    bool mapped_ = false;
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
    thread_ = std::thread([this] { run(); });
}

PortMapper::~PortMapper() {
    stopping_ = true;
    if (thread_.joinable()) thread_.join();
}

std::optional<MappedAddress> PortMapper::mapped() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return mapped_;
}

void PortMapper::publish(std::optional<MappedAddress> value) {
    std::lock_guard<std::mutex> lock(mutex_);
    mapped_ = std::move(value);
}

void PortMapper::rest(std::uint32_t milliseconds) const {
    for (std::uint32_t slept = 0; slept < milliseconds && !stopping_; slept += 20) std::this_thread::sleep_for(std::chrono::milliseconds(20));
}

void PortMapper::run() {
    std::unique_ptr<PcpSession> pcp;
    std::unique_ptr<UpnpSession> upnp;
    auto renew_at = std::chrono::steady_clock::time_point::max();
    while (!stopping_) {
        if (pcp != nullptr) {
            const pcp_fstate_e state = pcp->pump(200);
            MappedAddress current;
            if (state == pcp_state_succeeded && pcp->result(current)) {
                publish(current);
            } else if (state == pcp_state_failed) {
                pcp.reset();
                publish(std::nullopt);
            }
            continue;
        }
        if (upnp != nullptr) {
            rest(200);
            if (std::chrono::steady_clock::now() < renew_at) continue;
            MappedAddress current;
            if (upnp->map(current)) {
                publish(current);
                renew_at = std::chrono::steady_clock::now() + std::chrono::seconds(std::max<std::uint32_t>(1, current.lifetime_seconds / 2));
            } else {
                upnp.reset();
                publish(std::nullopt);
            }
            continue;
        }
        const std::string gateway = config_.gateway.empty() ? default_gateway() : config_.gateway;
        if (!gateway.empty() && config_.upnp_root_url.empty()) {
            pcp = PcpSession::open(gateway, config_.gateway_port, local_port_, config_.lifetime_seconds);
            if (pcp != nullptr) {
                MappedAddress current;
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(kOpenWaitMs);
                pcp_fstate_e state = pcp_state_processing;
                while (!stopping_ && state == pcp_state_processing && std::chrono::steady_clock::now() < deadline) state = pcp->pump(100);
                if (state == pcp_state_succeeded && pcp->result(current)) {
                    publish(current);
                    continue;
                }
                pcp.reset();
            }
        }
        if (config_.upnp && !stopping_) {
            upnp = UpnpSession::open(config_, local_port_);
            MappedAddress current;
            if (upnp != nullptr && upnp->map(current)) {
                publish(current);
                renew_at = std::chrono::steady_clock::now() + std::chrono::seconds(std::max<std::uint32_t>(1, current.lifetime_seconds / 2));
                continue;
            }
            upnp.reset();
        }
        if (!config_.upnp_root_url.empty()) {
            config_.upnp_root_url.clear(); // Another router by now, or the same one started again.
            continue;
        }
        rest(kRetryMs);
    }
}

} // namespace dv::net::quic
