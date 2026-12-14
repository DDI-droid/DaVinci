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

struct UdpCounters {
    std::uint64_t send_calls = 0;
    std::uint64_t segments_sent = 0;
    std::uint64_t gso_calls = 0;
    std::uint64_t send_would_block = 0;
    std::uint64_t send_errors = 0;
    std::uint64_t receive_calls = 0;
    std::uint64_t datagrams_received = 0;
    std::uint64_t gro_buffers = 0;
    std::uint64_t bytes_sent = 0;
    std::uint64_t bytes_received = 0;
};

enum class UdpSend : std::uint8_t { Done, WouldBlock, Failed };

// A nonblocking UDP socket that receives in batches, takes coalesced receives apart and sends equal-sized segments in one call.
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
    bool gso() const { return gso_; }
    bool gro() const { return gro_; }
    std::size_t receive_buffer_bytes() const { return receive_buffer_bytes_; }
    const UdpCounters& counters() const { return counters_; }

    using Handler = void (*)(void* context, const UdpDatagram& datagram);
    // Reads what is queued, at most max_calls batches, and returns how many datagrams the handler saw.
    std::size_t receive(Handler handler, void* context, std::size_t max_calls);

    // Sends data as segments of the given size (the last may be shorter) to the peer, from the local address when it is set.
    // Sending starts at offset and leaves it at the first byte not handed to the kernel, so a blocked send resumes there.
    UdpSend send(const std::uint8_t* data, std::size_t size, std::size_t segment, const sockaddr_storage& peer, const sockaddr_storage& source,
                 std::uint8_t tos, std::size_t& offset);

private:
    UdpSocket() = default;

    int fd_ = -1;
    int family_ = AF_INET;
    std::uint16_t port_ = 0;
    sockaddr_storage local_{};
    bool gso_ = false;
    bool gro_ = false;
    std::size_t receive_buffer_bytes_ = 0;
    std::vector<std::uint8_t> receive_storage_;
    UdpCounters counters_;
};

// Parses "ip:port" or "[ip6]:port" into an address, with a numeric host only.
bool parse_address(const std::string& text, sockaddr_storage& out);
std::string format_address(const sockaddr_storage& address);
bool same_address(const sockaddr_storage& a, const sockaddr_storage& b);
std::size_t address_size(const sockaddr_storage& address);

} // namespace dv::net::quic
