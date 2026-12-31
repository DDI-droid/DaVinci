#pragma once

#include <sys/socket.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace dv::net::quic {

struct UdpOptions {
    std::size_t receive_buffer_bytes = 32u << 20;
    std::size_t send_buffer_bytes = 8u << 20;
    bool gso = true;
    bool gro = true;
};

// One received datagram, or one segment of a coalesced receive, with the address it came from and the one it was sent to.
struct UdpDatagram {
    std::uint8_t* data = nullptr;
    std::size_t size = 0;
    sockaddr_storage peer{};
    sockaddr_storage local{};
};

// A report from the network about a packet this socket sent: an ICMP unreachable or a local failure, with the address the packet was for.
struct UdpError {
    sockaddr_storage peer{};
    int error = 0; // The errno the kernel derived, such as ECONNREFUSED or EHOSTUNREACH.
    bool icmp = false;
    std::uint8_t type = 0;
    std::uint8_t code = 0;
};

struct UdpCounters {
    std::uint64_t send_calls = 0;
    std::uint64_t errors_received = 0;
    std::uint64_t segments_sent = 0;
    std::uint64_t gso_calls = 0;
    std::uint64_t send_would_block = 0;
    std::uint64_t send_errors = 0;
    int last_send_errno = 0; // The system's reason for the last send that failed outright.
    std::uint64_t send_dropped = 0; // Packets the device queue refused; the transport sees them as lost.
    std::uint64_t receive_calls = 0;
    std::uint64_t datagrams_received = 0;
    std::uint64_t gro_buffers = 0;
    std::uint64_t bytes_sent = 0;
    std::uint64_t bytes_received = 0;
};

enum class UdpSend : std::uint8_t { Done, WouldBlock, Failed };

// A nonblocking UDP socket that receives in batches, takes coalesced receives apart and sends equal-sized segments in one call where the system can (Linux's recvmmsg, GRO and GSO, in udp_linux.cpp); on Apple it reads and sends a datagram a call (udp_apple.cpp).
class UdpSocket {
public:
    // Binds to the address, which names the family, and returns null with the reason in error.
    static std::unique_ptr<UdpSocket> open(const sockaddr_storage& bind_to, const UdpOptions& options, std::string* error);
    ~UdpSocket();
    UdpSocket(const UdpSocket&) = delete;
    UdpSocket& operator=(const UdpSocket&) = delete;

    int fd() const { return fd_; }
    int family() const { return family_; }
    std::uint16_t port() const { return port_; }
    const sockaddr_storage& local() const { return local_; }
    const std::string& local_text() const { return local_text_; }
    bool gso() const { return gso_; }
    bool gro() const { return gro_; }
    std::size_t receive_buffer_bytes() const { return receive_buffer_bytes_; } // What the system granted.
    std::size_t send_buffer_bytes() const { return send_buffer_bytes_; }
    const UdpCounters& counters() const { return counters_; }

    using Handler = void (*)(void* context, const UdpDatagram& datagram);
    // Reads what is queued, at most max_calls batches, and returns how many datagrams the handler saw.
    std::size_t receive(Handler handler, void* context, std::size_t max_calls);

    using ErrorHandler = void (*)(void* context, const UdpError& error);
    // Takes what the network reported from the socket's error queue, such as an ICMP port unreachable, and returns how many reports the handler saw.
    std::size_t receive_errors(ErrorHandler handler, void* context);

    // Sends data as segments of the given size to the peer, from the local address when it is set, resuming at offset and leaving it at the first byte not sent.
    UdpSend send(const std::uint8_t* data, std::size_t size, std::size_t segment, const sockaddr_storage& peer, const sockaddr_storage& source,
                 std::uint8_t tos, std::size_t& offset);

private:
    UdpSocket() = default;

    int fd_ = -1;
    int family_ = AF_INET;
    std::uint16_t port_ = 0;
    sockaddr_storage local_{};
    std::string local_text_;
    bool gso_ = false;
    bool gro_ = false;
    std::size_t receive_buffer_bytes_ = 0;
    std::size_t send_buffer_bytes_ = 0;
    std::vector<std::uint8_t> receive_storage_;
    UdpCounters counters_;
#if defined(__APPLE__)
    std::uint8_t tos_ = 0; // The type of service the socket sends with now.
#endif
};

// A socket buffer size as asked of the system, within the most it takes in one call.
inline std::size_t asked_buffer_bytes(std::size_t bytes) { return bytes < (std::size_t(1) << 30) - 1 ? bytes : (std::size_t(1) << 30) - 1; }

// Parses "ip:port" or "[ip6]:port" into an address, with a numeric host only.
bool parse_address(const std::string& text, sockaddr_storage& out);
std::string format_address(const sockaddr_storage& address);
bool same_address(const sockaddr_storage& a, const sockaddr_storage& b);
// The same address ignoring the port.
bool same_ip(const sockaddr_storage& a, const sockaddr_storage& b);
bool is_wildcard(const sockaddr_storage& address);
void set_port(sockaddr_storage& address, std::uint16_t port);
std::size_t address_size(const sockaddr_storage& address);
// The source address the system would use to reach the peer now, without sending anything; false when it has no route.
bool source_for(const sockaddr_storage& peer, sockaddr_storage& source);
// The addresses of the interfaces that are up, with port zero: loopback and IPv6 link-local ones left out, as a peer elsewhere cannot use them.
std::vector<sockaddr_storage> interface_addresses();
// A network card of this machine: its address, its network's mask, and its speed in Mbit/s, 0 where the system doesn't say it, as of Wi-Fi.
struct Card {
    sockaddr_storage address{}, mask{};
    long speed = 0;
};
// Those that have a network now; a tunnel is none.
std::vector<Card> cards();
// How fast the fastest card leads to an address on its own network: 1 where the system doesn't say, and 0 for an address on none of their networks.
long speed_to(const sockaddr_storage& address, const std::vector<Card>& cards);

} // namespace dv::net::quic
