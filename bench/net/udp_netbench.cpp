#include <algorithm>
#include <arpa/inet.h>
#include <bit>
#include <cerrno>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <limits>
#include <poll.h>
#include <string>
#include <string_view>
#include <stdexcept>
#include <sys/resource.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include <vector>

namespace {

constexpr std::uint32_t kMagic = 0x44565231;
constexpr std::size_t kHeaderSize = 40;
constexpr std::size_t kMaxDatagramSize = 1200;
volatile std::sig_atomic_t running = 1;

struct PacketHeader {
    std::uint32_t magic;
    std::uint32_t size;
    std::uint64_t sequence;
    std::uint64_t client_send_ns;
    std::uint64_t server_receive_ns;
    std::uint64_t server_send_ns;
};

static_assert(sizeof(PacketHeader) == kHeaderSize);

std::uint64_t byte_swap_if_needed(std::uint64_t value) {
    if constexpr (std::endian::native == std::endian::little) {
        return __builtin_bswap64(value);
    }
    return value;
}

std::uint64_t monotonic_ns() {
    timespec value{};
    if (clock_gettime(CLOCK_MONOTONIC_RAW, &value) != 0) {
        std::cerr << "clock_gettime failed: " << std::strerror(errno) << '\n';
        std::exit(2);
    }
    return static_cast<std::uint64_t>(value.tv_sec) * 1'000'000'000ULL +
           static_cast<std::uint64_t>(value.tv_nsec);
}

void stop_server(int) {
    running = 0;
}

int make_socket() {
    const int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        std::cerr << "socket failed: " << std::strerror(errno) << '\n';
        return -1;
    }
    const int buffer_size = 4 * 1024 * 1024;
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &buffer_size, sizeof(buffer_size));
    setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &buffer_size, sizeof(buffer_size));
    return fd;
}

void write_header(PacketHeader& header) {
    header.magic = htonl(kMagic);
    header.size = htonl(header.size);
    header.sequence = byte_swap_if_needed(header.sequence);
    header.client_send_ns = byte_swap_if_needed(header.client_send_ns);
    header.server_receive_ns = byte_swap_if_needed(header.server_receive_ns);
    header.server_send_ns = byte_swap_if_needed(header.server_send_ns);
}

PacketHeader read_header(const char* bytes) {
    PacketHeader header{};
    std::memcpy(&header, bytes, sizeof(header));
    header.magic = ntohl(header.magic);
    header.size = ntohl(header.size);
    header.sequence = byte_swap_if_needed(header.sequence);
    header.client_send_ns = byte_swap_if_needed(header.client_send_ns);
    header.server_receive_ns = byte_swap_if_needed(header.server_receive_ns);
    header.server_send_ns = byte_swap_if_needed(header.server_send_ns);
    return header;
}

int run_server(int port) {
    const int fd = make_socket();
    if (fd < 0) {
        return 2;
    }

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(static_cast<std::uint16_t>(port));
    if (bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
        std::cerr << "bind failed: " << std::strerror(errno) << '\n';
        close(fd);
        return 2;
    }

    std::signal(SIGTERM, stop_server);
    std::signal(SIGINT, stop_server);
    char bytes[kMaxDatagramSize];
    pollfd descriptor{fd, POLLIN, 0};
    while (running) {
        const int ready = poll(&descriptor, 1, 100);
        if (ready < 0) {
            if (errno == EINTR) {
                continue;
            }
            std::cerr << "poll failed: " << std::strerror(errno) << '\n';
            close(fd);
            return 2;
        }
        if (ready == 0 || (descriptor.revents & POLLIN) == 0) {
            continue;
        }

        sockaddr_in peer{};
        socklen_t peer_size = sizeof(peer);
        const ssize_t count = recvfrom(fd, bytes, sizeof(bytes), 0,
                                       reinterpret_cast<sockaddr*>(&peer), &peer_size);
        if (count < static_cast<ssize_t>(kHeaderSize)) {
            continue;
        }
        PacketHeader header = read_header(bytes);
        if (header.magic != kMagic || header.size != static_cast<std::uint32_t>(count)) {
            continue;
        }
        header.server_receive_ns = monotonic_ns();
        header.server_send_ns = monotonic_ns();
        write_header(header);
        std::memcpy(bytes, &header, sizeof(header));
        if (sendto(fd, bytes, static_cast<std::size_t>(count), 0,
                   reinterpret_cast<sockaddr*>(&peer), peer_size) < 0 && errno != EINTR) {
            if (errno != EAGAIN && errno != EWOULDBLOCK) {
                std::cerr << "sendto failed: " << std::strerror(errno) << '\n';
            }
        }
    }
    close(fd);
    return 0;
}

std::uint64_t parse_unsigned(std::string_view text, std::string_view name) {
    try {
        std::size_t consumed = 0;
        const auto value = std::stoull(std::string(text), &consumed);
        if (consumed != text.size()) {
            throw std::invalid_argument("trailing characters");
        }
        return value;
    } catch (const std::exception&) {
        std::cerr << "invalid " << name << ": " << text << '\n';
        std::exit(2);
    }
}

struct ClientOptions {
    int port = 54321;
    std::string mode = "latency";
    std::uint64_t duration_ms = 3000;
    std::uint64_t rate_hz = 240;
    std::size_t size = 128;
    std::uint64_t drain_ms = 1000;
};

ClientOptions parse_client_options(int argc, char** argv) {
    ClientOptions options;
    for (int i = 2; i < argc; ++i) {
        const std::string_view name(argv[i]);
        if (i + 1 >= argc) {
            std::cerr << "missing value for " << name << '\n';
            std::exit(2);
        }
        const std::string_view value(argv[++i]);
        if (name == "--port") {
            options.port = static_cast<int>(parse_unsigned(value, name));
        } else if (name == "--mode") {
            options.mode = value;
        } else if (name == "--duration-ms") {
            options.duration_ms = parse_unsigned(value, name);
        } else if (name == "--rate-hz") {
            options.rate_hz = parse_unsigned(value, name);
        } else if (name == "--size") {
            options.size = static_cast<std::size_t>(parse_unsigned(value, name));
        } else if (name == "--drain-ms") {
            options.drain_ms = parse_unsigned(value, name);
        } else {
            std::cerr << "unknown option: " << name << '\n';
            std::exit(2);
        }
    }

    if (options.port < 1 || options.port > 65535 || options.duration_ms == 0 ||
        options.size < kHeaderSize || options.size > kMaxDatagramSize ||
        (options.mode != "latency" && options.mode != "throughput") ||
        (options.mode == "latency" && options.rate_hz == 0)) {
        std::cerr << "invalid client options\n";
        std::exit(2);
    }
    return options;
}

struct CpuSample {
    std::uint64_t user_ns;
    std::uint64_t system_ns;
};

CpuSample process_cpu() {
    rusage usage{};
    if (getrusage(RUSAGE_SELF, &usage) != 0) {
        return {};
    }
    const auto timeval_ns = [](const timeval& value) {
        return static_cast<std::uint64_t>(value.tv_sec) * 1'000'000'000ULL +
               static_cast<std::uint64_t>(value.tv_usec) * 1000ULL;
    };
    return {timeval_ns(usage.ru_utime), timeval_ns(usage.ru_stime)};
}

double percentile(std::vector<double>& values, double fraction) {
    if (values.empty()) {
        return std::numeric_limits<double>::quiet_NaN();
    }
    std::sort(values.begin(), values.end());
    const auto index = static_cast<std::size_t>(std::ceil(fraction * values.size())) - 1;
    return values[std::min(index, values.size() - 1)];
}

void print_number(double value) {
    if (std::isfinite(value)) {
        std::cout << value;
    } else {
        std::cout << "null";
    }
}

int run_client(const ClientOptions& options) {
    const int fd = make_socket();
    if (fd < 0) {
        return 2;
    }
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(static_cast<std::uint16_t>(options.port));
    if (connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
        std::cerr << "connect failed: " << std::strerror(errno) << '\n';
        close(fd);
        return 2;
    }

    const int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0) {
        std::cerr << "fcntl failed: " << std::strerror(errno) << '\n';
        close(fd);
        return 2;
    }

    const auto cpu_before = process_cpu();
    const auto start_ns = monotonic_ns();
    const auto end_ns = start_ns + options.duration_ms * 1'000'000ULL;
    const auto drain_ns = end_ns + options.drain_ms * 1'000'000ULL;
    const std::uint64_t interval_ns = options.mode == "latency" ?
        1'000'000'000ULL / options.rate_hz : 0;
    std::uint64_t next_send_ns = start_ns;
    std::uint64_t next_sequence = 1;
    std::uint64_t sent = 0;
    std::uint64_t received = 0;
    std::uint64_t received_bytes = 0;
    std::vector<double> uplink_us;
    std::vector<double> downlink_us;
    std::vector<double> round_trip_us;
    if (options.mode == "latency") {
        const auto expected = options.duration_ms * options.rate_hz / 1000 + 16;
        uplink_us.reserve(expected);
        downlink_us.reserve(expected);
        round_trip_us.reserve(expected);
    }

    pollfd descriptor{fd, POLLIN, 0};
    char bytes[kMaxDatagramSize];
    bool send_blocked = false;
    while (monotonic_ns() < drain_ns) {
        const auto now_ns = monotonic_ns();
        if (now_ns < end_ns) {
            if (options.mode == "latency") {
                if (now_ns >= next_send_ns) {
                    PacketHeader header{kMagic, static_cast<std::uint32_t>(options.size),
                                        next_sequence++, now_ns, 0, 0};
                    write_header(header);
                    std::memcpy(bytes, &header, sizeof(header));
                    std::memset(bytes + sizeof(header), 0, options.size - sizeof(header));
                    if (send(fd, bytes, options.size, 0) == static_cast<ssize_t>(options.size)) {
                        ++sent;
                    } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                        std::cerr << "send failed: " << std::strerror(errno) << '\n';
                    }
                    next_send_ns += interval_ns;
                    if (next_send_ns < now_ns) {
                        next_send_ns = now_ns + interval_ns;
                    }
                }
            } else if (!send_blocked) {
                for (int batch = 0; batch < 64 && monotonic_ns() < end_ns; ++batch) {
                    PacketHeader header{kMagic, static_cast<std::uint32_t>(options.size),
                                        next_sequence++, monotonic_ns(), 0, 0};
                    write_header(header);
                    std::memcpy(bytes, &header, sizeof(header));
                    std::memset(bytes + sizeof(header), 0, options.size - sizeof(header));
                    if (send(fd, bytes, options.size, 0) == static_cast<ssize_t>(options.size)) {
                        ++sent;
                    } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
                        send_blocked = true;
                        break;
                    } else if (errno != EINTR) {
                        std::cerr << "send failed: " << std::strerror(errno) << '\n';
                        send_blocked = true;
                        break;
                    }
                }
            }
        }

        const auto after_send_ns = monotonic_ns();
        if (after_send_ns >= drain_ns) {
            break;
        }
        int timeout_ms = 1;
        if (options.mode == "latency" && after_send_ns < end_ns && next_send_ns > after_send_ns) {
            timeout_ms = static_cast<int>(std::min<std::uint64_t>(
                1, (next_send_ns - after_send_ns + 999'999ULL) / 1'000'000ULL));
        }
        const int ready = poll(&descriptor, 1, timeout_ms);
        if (ready < 0) {
            if (errno == EINTR) {
                continue;
            }
            std::cerr << "poll failed: " << std::strerror(errno) << '\n';
            close(fd);
            return 2;
        }
        if (ready == 0 || (descriptor.revents & POLLIN) == 0) {
            if (options.mode == "throughput") {
                send_blocked = false;
            }
            continue;
        }

        while (true) {
            const ssize_t count = recv(fd, bytes, sizeof(bytes), 0);
            if (count < static_cast<ssize_t>(kHeaderSize)) {
                if (count < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                    std::cerr << "recv failed: " << std::strerror(errno) << '\n';
                }
                break;
            }
            const auto received_ns = monotonic_ns();
            const PacketHeader header = read_header(bytes);
            if (header.magic != kMagic || header.size != static_cast<std::uint32_t>(count)) {
                continue;
            }
            ++received;
            received_bytes += static_cast<std::uint64_t>(count);
            if (options.mode == "latency") {
                if (received_ns >= header.server_send_ns &&
                    header.server_receive_ns >= header.client_send_ns) {
                    uplink_us.push_back(static_cast<double>(header.server_receive_ns -
                        header.client_send_ns) / 1000.0);
                    downlink_us.push_back(static_cast<double>(received_ns -
                        header.server_send_ns) / 1000.0);
                    round_trip_us.push_back(static_cast<double>(received_ns -
                        header.client_send_ns) / 1000.0);
                }
            }
            if (options.mode == "throughput") {
                send_blocked = false;
            }
        }
    }

    const auto finished_ns = monotonic_ns();
    const auto cpu_after = process_cpu();
    close(fd);
    const auto send_window_ns = std::max<std::uint64_t>(1, end_ns - start_ns);
    const auto wall_elapsed_ns = std::max<std::uint64_t>(1, finished_ns - start_ns);
    const auto sent_bytes = sent * options.size;
    const double reply_shortfall_percent = sent == 0 ? 0.0 :
        100.0 * static_cast<double>(sent - std::min(sent, received)) / static_cast<double>(sent);
    std::cout << "{\"mode\":\"" << options.mode << "\",\"sent_packets\":" << sent
              << ",\"received_packets\":" << received << ",\"reply_shortfall_percent\":" << reply_shortfall_percent
              << ",\"sent_bytes\":" << sent_bytes << ",\"received_bytes\":" << received_bytes
              << ",\"send_window_mbps\":" << (static_cast<double>(sent_bytes) * 8'000.0 / send_window_ns)
              << ",\"drained_receive_mbps\":" << (static_cast<double>(received_bytes) * 8'000.0 / send_window_ns)
              << ",\"wall_receive_mbps\":" << (static_cast<double>(received_bytes) * 8'000.0 / wall_elapsed_ns)
              << ",\"client_cpu_ns\":" << (cpu_after.user_ns - cpu_before.user_ns +
                                                    cpu_after.system_ns - cpu_before.system_ns)
              << ",\"uplink_oneway_us_p50\":";
    print_number(percentile(uplink_us, 0.50));
    std::cout << ",\"uplink_oneway_us_p99\":";
    print_number(percentile(uplink_us, 0.99));
    std::cout << ",\"downlink_oneway_us_p50\":";
    print_number(percentile(downlink_us, 0.50));
    std::cout << ",\"downlink_oneway_us_p99\":";
    print_number(percentile(downlink_us, 0.99));
    std::cout << ",\"rtt_us_p50\":";
    print_number(percentile(round_trip_us, 0.50));
    std::cout << ",\"rtt_us_p99\":";
    print_number(percentile(round_trip_us, 0.99));
    std::cout << "}\n";
    return received == 0 ? 1 : 0;
}

void usage() {
    std::cerr << "udp_netbench server --port PORT\n"
                 "udp_netbench client --port PORT --mode latency|throughput "
                 "--duration-ms N --rate-hz N --size BYTES --drain-ms N\n";
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        usage();
        return 2;
    }
    const std::string_view mode(argv[1]);
    if (mode == "server") {
        int port = 54321;
        for (int i = 2; i < argc; ++i) {
            const std::string_view name(argv[i]);
            if (name == "--port" && i + 1 < argc) {
                port = static_cast<int>(parse_unsigned(argv[++i], name));
            } else {
                std::cerr << "unknown server option: " << name << '\n';
                return 2;
            }
        }
        if (port < 1 || port > 65535) {
            std::cerr << "invalid port\n";
            return 2;
        }
        return run_server(port);
    }
    if (mode == "client") {
        const auto options = parse_client_options(argc, argv);
        return run_client(options);
    }
    usage();
    return 2;
}
