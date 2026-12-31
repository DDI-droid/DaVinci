#pragma once

#include <doctest/doctest.h>
#include <netinet/in.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include "davinci/net/quic/quic_stack.hpp"
#include "davinci/net/quic/quic_testing.hpp"
#include "davinci/net/reassembly.hpp"

namespace quic_test {

using namespace dv::net;

constexpr std::size_t kKiB = 1024;
constexpr std::size_t kMiB = 1024 * kKiB;
constexpr std::size_t kUnit = 1100;
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
constexpr double kSlowdown = 10; // Under a sanitizer every step takes several times as long.
#else
constexpr double kSlowdown = 1;
#endif

// The network the run sits behind: the name the runner gave it and its round trip, zero when there is no shaping.
struct Profile {
    std::string tag = "plain";
    int rtt_ms = 0;
    bool lossy = false;
    std::string server_netns; // The network namespace a Pair's server stack runs in; empty keeps it in the test's own.
    std::string server_host = "127.0.0.1";
    std::string client_host = "127.0.0.1";
};

const Profile& profile();

struct Identity {
    std::string certificate;
    std::string key;
};

// Moves the calling thread into the profile's server namespace while it lives, when the profile names one, so sockets and threads made meanwhile are there.
class ServerNamespace {
public:
    ServerNamespace();
    ~ServerNamespace();
    ServerNamespace(const ServerNamespace&) = delete;
    ServerNamespace& operator=(const ServerNamespace&) = delete;

#if defined(__linux__)
private:
    int home_ = -1; // The namespace the thread came from; network namespaces are Linux's.
#endif
};

// A P-256 key and a self-signed certificate for it, made once per name with OpenSSL's library, as the iOS simulator has no openssl command to run.
Identity make_identity(const std::string& name);
// The first address a stack listens on, as "ip:port".
std::string address_of(const QuicStack& stack);
// The process's resident memory in KiB.
long resident_kib();

QueueLimits limits();
QuicConfig make_config(const Identity& identity, std::vector<std::string> listen = {});
// The network's times as the app and the node have them, not the tests' shorter ones.
void as_shipped(QuicConfig& config);

std::uint64_t now_ns();

template <typename Predicate>
bool wait_until(Predicate&& predicate, int timeout_ms) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < end) {
        if (predicate()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return predicate();
}

double quantile(std::vector<std::uint32_t> values, double q);

std::byte pattern_byte(std::uint64_t channel, std::uint64_t offset);

// A record of the given size whose bytes follow the channel's pattern, failing at fail_at when that is below the size.
Record data_record(ChannelId channel, ChannelWeight weight, std::uint64_t size, std::uint64_t fail_at = UINT64_MAX);
Record latest_record(ChannelId channel, RecordKey key, std::uint64_t size);
// A data record whose source sleeps for the given time on every read.
Record slow_data_record(ChannelId channel, std::uint64_t size, int delay_ms);
// A 64-byte event that carries the time it was made and a phase number.
Record event_record(std::uint8_t phase = 1);

// Counts what the upper stack receives: completions and aborts per record, event delay, and bytes that break the pattern.
class Sink final : public ReassemblySink {
public:
    void chunk(const RecordFragment& fragment) override;
    void completed(const RecordFragment& last, std::span<const BufferHandle> pieces, bool streamed) override;
    void aborted(TrafficKind traffic, ChannelId channel, RecordId id, AbortReason reason) override;

    std::map<RecordId, int> done;
    std::vector<std::pair<RecordId, AbortReason>> aborts;
    std::map<ChannelId, std::uint64_t> channel_bytes;
    std::map<ChannelId, std::uint64_t> snapshot;
    bool snapshot_taken = false;
    std::uint64_t snapshot_total = 0;
    std::vector<std::uint32_t> event_delay_us;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> event_times;
    std::map<RecordId, std::vector<std::byte>> event_heads;
    std::map<RecordId, std::uint64_t> done_ns;
    std::uint64_t corrupt = 0;
    std::uint64_t standalone = 0;
    std::vector<RecordId> standalone_ids; // In the order they were handed up.
    std::map<RecordKey, RecordId> last_standalone;
    std::uint64_t standalone_regressions = 0;
};

// The upper stack's end of one stack: it polls statuses, learns the link and feeds what arrives through a Reassembler.
class Side {
public:
    explicit Side(QuicStack& owner_stack, LinkId known_link = 0);

    // Reads statuses, then records until none are left or after the given number of receive calls.
    void pump(std::size_t max_receives = SIZE_MAX);
    bool has_aborted(RecordId id, AbortReason reason) const;

    QuicStack& stack;
    LinkId link = 0;
    Reassembler reassembler;
    Sink sink;
    int ups = 0;
    int downs = 0;
    int errors = 0;
    int record_failures = 0;
    LinkError last_error = LinkError::None;
    int ups_before_error = -1; // Ups seen when the last Error came: zero means it came before the link was ever up.
    std::vector<std::byte> peer_key;
};

std::vector<std::byte> bytes_of(const std::string& text);

// Forwards UDP between a client and a server from the client's host and drops the one datagram it is told to, so a loss lands where a test wants it.
class UdpRelay {
public:
    enum class From { Client, Server };

    explicit UdpRelay(const std::string& target);
    ~UdpRelay();
    UdpRelay(const UdpRelay&) = delete;
    UdpRelay& operator=(const UdpRelay&) = delete;

    std::string address() const { return address_; }
    // Sends what the client sends to another server from now on.
    void point_at(const std::string& target);
    // Drops the next datagram from that side whose size is within the range.
    void drop_next(From from, std::size_t at_least = 0, std::size_t at_most = SIZE_MAX);
    // From now on drops every datagram from that side that is larger, so what needs one doesn't arrive however often it is sent.
    void pass_up_to(From from, std::size_t bytes) { drops_[static_cast<std::size_t>(from)].passes.store(bytes); }
    // Drops every datagram both ways while on, as a link that went away.
    void block(bool on) { blocked_.store(on); }
    // Makes the client's port unreachable until it comes back.
    bool refuse(bool on);
    // Forwards at most that many bytes a second, both ways together, each arriving after the delay, as a slow link; before anything connects.
    void limit(std::size_t bytes_per_second, std::chrono::microseconds delay) {
        rate_.store(bytes_per_second);
        delay_us_.store(delay.count());
    }
    int dropped() const { return dropped_.load(); }
    // The latest a slow link has handed on a datagram after its time, because its thread was held up.
    std::chrono::microseconds latest() const { return std::chrono::microseconds(latest_us_.load()); }
    // The connections the client's side has tried so far, told apart by the id each chose for itself.
    int dials() const { return dials_.load(); }

private:
    struct Drop {
        std::atomic<bool> armed{false};
        std::atomic<std::size_t> at_least{0};
        std::atomic<std::size_t> at_most{0};
        std::atomic<std::size_t> passes{SIZE_MAX};
    };

    void run();
    bool drops(From from, std::size_t bytes);
    void forward(int socket, const std::uint8_t* data, std::size_t bytes, const sockaddr_in& to);
    void deliver();

    // A datagram that has left the slow link and has not arrived yet.
    struct UnderWay {
        std::chrono::steady_clock::time_point due;
        int socket = -1;
        std::vector<std::uint8_t> bytes;
        sockaddr_in to{};
    };

    int front_ = -1;
    int back_ = -1;
    std::string address_;
    std::atomic<bool> stop_{false};
    std::atomic<bool> blocked_{false};
    std::atomic<bool> refusing_{false};
    std::atomic<bool> refused_{false};
    sockaddr_in front_address_{};
    std::atomic<std::size_t> rate_{0};
    std::atomic<std::int64_t> delay_us_{0};
    std::deque<UnderWay> under_way_;
    // When a slow link has sent what it was given.
    std::chrono::steady_clock::time_point free_{};
    std::array<Drop, 2> drops_;
    std::atomic<int> dropped_{0};
    std::atomic<std::int64_t> latest_us_{0};
    std::atomic<int> dials_{0};
    std::mutex target_lock_;
    sockaddr_in target_{};
    std::thread thread_;
};

// A listening stack and a dialing one, each with its Side, joined by link one.
struct Pair {
    static constexpr LinkId kLink = 1;

    // An empty listen address is the profile's server host on any port.
    explicit Pair(std::function<void(QuicConfig&)> tweak_server = {}, std::function<void(QuicConfig&)> tweak_client = {}, const std::string& listen = "");

    void connect();
    void pump() {
        server_side->pump();
        client_side->pump();
    }
    template <typename Predicate>
    bool wait(Predicate&& predicate, int timeout_ms) {
        return wait_until(
            [&] {
                pump();
                return predicate();
            },
            timeout_ms);
    }

    std::unique_ptr<QuicStack> server;
    std::unique_ptr<QuicStack> client;
    std::unique_ptr<Side> server_side;
    std::unique_ptr<Side> client_side;
    std::string dial_address; // Empty dials the server's own address.
};

} // namespace quic_test
