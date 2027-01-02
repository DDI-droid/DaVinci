#include "support.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509.h>
#include <poll.h>
#include <sched.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <mach/mach.h>
#endif

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <span>
#include <stdexcept>

namespace quic_test {

const Profile& profile() {
    static const Profile value = [] {
        Profile result;
        if (const char* tag = std::getenv("DV_QUIC_TAG")) result.tag = tag;
        if (const char* rtt = std::getenv("DV_QUIC_RTT_MS")) result.rtt_ms = std::atoi(rtt);
        if (const char* netns = std::getenv("DV_QUIC_SERVER_NETNS")) result.server_netns = netns;
        if (const char* host = std::getenv("DV_QUIC_SERVER_HOST")) result.server_host = host;
        if (const char* host = std::getenv("DV_QUIC_CLIENT_HOST")) result.client_host = host;
        result.lossy = result.tag == "lossy";
        return result;
    }();
    return value;
}

#if defined(__linux__)
ServerNamespace::ServerNamespace() {
    const std::string& name = profile().server_netns;
    if (name.empty()) return;
    home_ = ::open("/proc/thread-self/ns/net", O_RDONLY | O_CLOEXEC);
    const int target = ::open(("/run/netns/" + name).c_str(), O_RDONLY | O_CLOEXEC);
    REQUIRE(home_ >= 0);
    REQUIRE(target >= 0);
    REQUIRE(::setns(target, CLONE_NEWNET) == 0);
    ::close(target);
}

ServerNamespace::~ServerNamespace() {
    if (home_ < 0) return;
    ::setns(home_, CLONE_NEWNET);
    ::close(home_);
}
#else
ServerNamespace::ServerNamespace() { REQUIRE(profile().server_netns.empty()); } // Network namespaces are Linux's.
ServerNamespace::~ServerNamespace() = default;
#endif

namespace {

bool write_identity(const std::string& name, const Identity& identity) {
    EVP_PKEY* key = EVP_EC_gen("P-256");
    X509* certificate = X509_new();
    X509_NAME* subject = X509_NAME_new();
    bool written = false;
    if (key != nullptr && certificate != nullptr && subject != nullptr) {
        X509_set_version(certificate, 2);
        ASN1_INTEGER_set(X509_get_serialNumber(certificate), 1);
        X509_gmtime_adj(X509_getm_notBefore(certificate), 0);
        X509_gmtime_adj(X509_getm_notAfter(certificate), 2 * 24 * 3600);
        X509_set_pubkey(certificate, key);
        if (X509_NAME_add_entry_by_txt(subject, "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char*>(name.c_str()), -1, -1, 0) == 1 &&
            X509_set_subject_name(certificate, subject) == 1 && X509_set_issuer_name(certificate, subject) == 1 &&
            X509_sign(certificate, key, EVP_sha256()) > 0) {
            FILE* key_file = std::fopen(identity.key.c_str(), "w");
            FILE* certificate_file = std::fopen(identity.certificate.c_str(), "w");
            written = key_file != nullptr && certificate_file != nullptr && PEM_write_PrivateKey(key_file, key, nullptr, nullptr, 0, nullptr, nullptr) == 1 &&
                      PEM_write_X509(certificate_file, certificate) == 1;
            if (key_file != nullptr) std::fclose(key_file);
            if (certificate_file != nullptr) std::fclose(certificate_file);
        }
    }
    X509_NAME_free(subject);
    X509_free(certificate);
    EVP_PKEY_free(key);
    return written;
}

} // namespace

Identity make_identity(const std::string& name) {
    static const std::string directory = [] {
        const char* temporary = std::getenv("TMPDIR");
        std::string pattern = std::string(temporary != nullptr && *temporary != '\0' ? temporary : "/tmp") + "/dvquic.XXXXXX";
        const char* made = ::mkdtemp(pattern.data());
        return std::string(made != nullptr ? made : "/tmp");
    }();
    static std::map<std::string, Identity> made_already;
    const auto known = made_already.find(name);
    if (known != made_already.end()) return known->second;
    Identity& identity = made_already[name];
    identity.certificate = directory + "/" + name + ".crt";
    identity.key = directory + "/" + name + ".key";
    REQUIRE(write_identity(name, identity));
    return identity;
}

long resident_kib() {
#if defined(__APPLE__)
    mach_task_basic_info_data_t info{};
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    if (::task_info(::mach_task_self(), MACH_TASK_BASIC_INFO, reinterpret_cast<task_info_t>(&info), &count) != KERN_SUCCESS) return 0;
    return static_cast<long>(info.resident_size / 1024);
#else
    long pages = 0;
    long resident = 0;
    if (FILE* statm = std::fopen("/proc/self/statm", "r")) {
        if (std::fscanf(statm, "%ld %ld", &pages, &resident) != 2) resident = 0;
        std::fclose(statm);
    }
    return resident * (::sysconf(_SC_PAGESIZE) / 1024);
#endif
}

std::string address_of(const QuicStack& stack) {
    const std::vector<std::string> addresses = stack.local_addresses();
    return addresses.empty() ? std::string() : addresses.front();
}

QueueLimits limits() {
    QueueLimits q;
    q.max_links = 4;
    q.max_send_unit_bytes = kUnit;
    q.min_unit_cost = 256;
    q.max_events_per_round = 4;
    q.max_status_events = 64;
    q.data.records_per_link = 64;
    q.data.records_total = 128;
    q.data.records_per_channel = 32;
    q.data.channels_per_kind = 8;
    q.data.bytes_per_channel = kMiB;
    q.data.bytes_per_link = 8 * kMiB;
    q.data.bytes_total = 32 * kMiB;
    q.data.chunks_per_link = 1024;
    q.data.chunk_bytes_per_link = 32 * kMiB;
    q.data.chunk_bytes_total = 128 * kMiB;
    q.events.records_per_link = 4096;
    q.events.records_total = 8192;
    q.events.bytes_per_link = kMiB;
    q.events.bytes_total = 8 * kMiB;
    q.events.chunks_per_link = 1024;
    q.events.chunk_bytes_per_link = 4 * kMiB;
    q.events.chunk_bytes_total = 16 * kMiB;
    return q;
}

QuicConfig make_config(const Identity& identity, std::vector<std::string> listen) {
    QuicConfig config;
    config.limits = limits();
    config.identity.certificate_file = identity.certificate;
    config.identity.key_file = identity.key;
    config.accept_peer = [](std::span<const std::byte>) { return true; };
    config.listen = std::move(listen);
    config.reconnect_min_ms = 50;
    config.reconnect_max_ms = 500;
    config.handshake_timeout_ms = 3000;
    config.idle_timeout_ms = 15000;
    return config;
}

void as_shipped(QuicConfig& config) {
    const QuicConfig shipped;
    config.handshake_timeout_ms = shipped.handshake_timeout_ms;
    config.idle_timeout_ms = shipped.idle_timeout_ms;
    config.reconnect_min_ms = shipped.reconnect_min_ms;
    config.reconnect_max_ms = shipped.reconnect_max_ms;
}

std::uint64_t now_ns() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

double quantile(std::vector<std::uint32_t> values, double q) {
    if (values.empty()) return -1;
    std::sort(values.begin(), values.end());
    std::size_t index = static_cast<std::size_t>(q * double(values.size()));
    if (index >= values.size()) index = values.size() - 1;
    return double(values[index]);
}

std::byte pattern_byte(std::uint64_t channel, std::uint64_t offset) { return static_cast<std::byte>((offset * 131 + channel * 17 + 5) & 0xFF); }

namespace {

class PatternData final : public RecordSource {
public:
    PatternData(ChannelId channel, std::uint64_t size, std::uint64_t fail_at) : channel_(channel), size_(size), fail_at_(fail_at) {}

    std::uint64_t size() const noexcept override { return size_; }

    BufferHandle read_chunk(std::uint64_t offset, std::size_t max_bytes) const override {
        if (offset >= fail_at_) throw std::runtime_error("source failed");
        if (offset >= size_ || max_bytes == 0) return {};
        const std::size_t amount = static_cast<std::size_t>(std::min<std::uint64_t>(size_ - offset, max_bytes));
        auto storage = std::make_shared<std::vector<std::byte>>(amount);
        for (std::size_t i = 0; i < amount; ++i) (*storage)[i] = pattern_byte(channel_, offset + i);
        std::shared_ptr<const void> owner = storage;
        return std::make_shared<const Buffer>(std::move(owner), std::span<const std::byte>(storage->data(), amount));
    }

private:
    ChannelId channel_;
    std::uint64_t size_;
    std::uint64_t fail_at_;
};

// A source that takes its time to read, as a disk or a network mount would.
class SlowData final : public RecordSource {
public:
    SlowData(ChannelId channel, std::uint64_t size, int delay_ms) : inner_(channel, size, UINT64_MAX), delay_ms_(delay_ms) {}
    std::uint64_t size() const noexcept override { return inner_.size(); }
    BufferHandle read_chunk(std::uint64_t offset, std::size_t max_bytes) const override {
        std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms_));
        return inner_.read_chunk(offset, max_bytes);
    }

private:
    PatternData inner_;
    int delay_ms_;
};

class EventData final : public RecordSource {
public:
    explicit EventData(std::uint8_t phase) : bytes_(std::make_shared<std::vector<std::byte>>(64)) {
        const std::uint64_t now = now_ns();
        std::memcpy(bytes_->data(), &now, sizeof(now));
        (*bytes_)[8] = static_cast<std::byte>(phase);
    }

    std::uint64_t size() const noexcept override { return 64; }

    BufferHandle read_chunk(std::uint64_t offset, std::size_t max_bytes) const override {
        if (offset >= 64 || max_bytes == 0) return {};
        const std::size_t amount = static_cast<std::size_t>(std::min<std::uint64_t>(64 - offset, max_bytes));
        std::shared_ptr<const void> owner = bytes_;
        return std::make_shared<const Buffer>(std::move(owner), std::span<const std::byte>(bytes_->data() + offset, amount));
    }

private:
    std::shared_ptr<std::vector<std::byte>> bytes_;
};

} // namespace

Record data_record(ChannelId channel, ChannelWeight weight, std::uint64_t size, std::uint64_t fail_at) {
    Record record;
    record.traffic = TrafficKind::Stream;
    record.delivery = DeliveryRule::Ordered;
    record.channel = channel;
    record.weight = weight;
    record.source = std::make_shared<PatternData>(channel, size, fail_at);
    return record;
}

Record slow_data_record(ChannelId channel, std::uint64_t size, int delay_ms) {
    Record record = data_record(channel, 1, size);
    record.source = std::make_shared<SlowData>(channel, size, delay_ms);
    return record;
}

Record latest_record(ChannelId channel, RecordKey key, std::uint64_t size) {
    Record record = data_record(channel, 1, size);
    record.traffic = TrafficKind::State;
    record.delivery = DeliveryRule::LatestOnly;
    record.key = key;
    return record;
}

Record event_record(std::uint8_t phase) {
    Record record;
    record.traffic = TrafficKind::Event;
    record.delivery = DeliveryRule::Ordered;
    record.source = std::make_shared<EventData>(phase);
    return record;
}

void Sink::chunk(const RecordFragment& fragment) {
    const std::size_t size = fragment.payload ? fragment.payload->size() : 0;
    const std::byte* bytes = fragment.payload ? fragment.payload->bytes().data() : nullptr;
    if (fragment.traffic == TrafficKind::Event) {
        if (fragment.record_offset >= sizeof(std::uint64_t)) return;
        std::vector<std::byte>& head = event_heads[fragment.id];
        if (head.size() != fragment.record_offset) return;
        head.insert(head.end(), bytes, bytes + std::min<std::size_t>(size, sizeof(std::uint64_t) - head.size()));
        if (head.size() == sizeof(std::uint64_t)) {
            std::uint64_t sent = 0;
            std::memcpy(&sent, head.data(), sizeof(sent));
            const std::uint64_t now = now_ns();
            event_delay_us.push_back(static_cast<std::uint32_t>((now - sent) / 1000));
            event_times.emplace_back(sent, now);
            event_heads.erase(fragment.id);
        }
        return;
    }
    for (std::size_t i = 0; i < size; ++i)
        if (bytes[i] != pattern_byte(fragment.channel, fragment.record_offset + i)) ++corrupt;
    channel_bytes[fragment.channel] += size;
    if (snapshot_total != 0 && !snapshot_taken) {
        std::uint64_t total = 0;
        for (const auto& entry : channel_bytes) total += entry.second;
        if (total >= snapshot_total) {
            snapshot = channel_bytes;
            snapshot_taken = true;
        }
    }
    if (fragment.standalone) {
        ++standalone;
        standalone_ids.push_back(fragment.id);
        RecordId& newest = last_standalone[fragment.key];
        if (fragment.id < newest) ++standalone_regressions;
        newest = std::max(newest, fragment.id);
    }
}

void Sink::completed(const RecordFragment& last, std::span<const BufferHandle>, bool) {
    ++done[last.id];
    done_ns[last.id] = now_ns();
    if (!snapshot_taken && snapshot_total == 0 && last.traffic != TrafficKind::Event && !last.standalone) {
        snapshot = channel_bytes;
        snapshot_taken = true;
    }
}

void Sink::aborted(TrafficKind, ChannelId, RecordId id, AbortReason reason) { aborts.emplace_back(id, reason); }

Side::Side(QuicStack& owner_stack, LinkId known_link)
    : stack(owner_stack), link(known_link), reassembler(reassembly_limits_for(limits(), 4 * kMiB, 16 * kMiB)) {}

void Side::pump(std::size_t max_receives) {
    std::array<LinkStatus, 32> statuses;
    for (;;) {
        const std::size_t count = stack.poll_status(statuses);
        for (std::size_t i = 0; i < count; ++i) {
            switch (statuses[i].kind) {
            case LinkStatusKind::Candidate:
                if (link == 0) link = statuses[i].link;
                peer_key = statuses[i].peer_key;
                break;
            case LinkStatusKind::Up: ++ups; break;
            case LinkStatusKind::Down: ++downs; break;
            case LinkStatusKind::Error:
                ++errors;
                last_error = statuses[i].error;
                ups_before_error = ups;
                break;
            case LinkStatusKind::RecordFailed: ++record_failures; break;
            default: break;
            }
        }
        if (count < statuses.size()) break;
    }
    if (link == 0) return;
    std::array<RecordFragment, 64> scratch;
    for (std::size_t calls = 0; calls < max_receives; ++calls) {
        const ReceiveResult result = receive_records(stack, link, scratch, reassembler, sink);
        if (!result.fragments) break;
    }
}

bool Side::has_aborted(RecordId id, AbortReason reason) const {
    for (const auto& abort : sink.aborts)
        if (abort.first == id && abort.second == reason) return true;
    return false;
}

Pair::Pair(std::function<void(QuicConfig&)> tweak_server, std::function<void(QuicConfig&)> tweak_client, const std::string& listen) {
    QuicConfig server_config = make_config(make_identity("server"), {listen.empty() ? profile().server_host + ":0" : listen});
    QuicConfig client_config = make_config(make_identity("client"));
    if (tweak_server) tweak_server(server_config);
    if (tweak_client) tweak_client(client_config);
    {
        const ServerNamespace inside;
        server = std::make_unique<QuicStack>(std::move(server_config));
    }
    client = std::make_unique<QuicStack>(std::move(client_config));
    REQUIRE(server->error().empty());
    REQUIRE(client->error().empty());
    server_side = std::make_unique<Side>(*server);
    client_side = std::make_unique<Side>(*client, kLink);
}

UdpRelay::UdpRelay(const std::string& target) {
    point_at(target);
    front_ = ::socket(AF_INET, SOCK_DGRAM, 0);
    back_ = ::socket(AF_INET, SOCK_DGRAM, 0);
    sockaddr_in local{};
    local.sin_family = AF_INET;
    ::inet_pton(AF_INET, profile().client_host.c_str(), &local.sin_addr);
    REQUIRE(::bind(front_, reinterpret_cast<const sockaddr*>(&local), sizeof(local)) == 0);
    REQUIRE(::bind(back_, reinterpret_cast<const sockaddr*>(&local), sizeof(local)) == 0);
    socklen_t length = sizeof(local);
    ::getsockname(front_, reinterpret_cast<sockaddr*>(&local), &length);
    front_address_ = local;
    address_ = profile().client_host + ":" + std::to_string(ntohs(local.sin_port));
    thread_ = std::thread([this] { run(); });
}

UdpRelay::~UdpRelay() {
    stop_.store(true);
    if (thread_.joinable()) thread_.join();
    ::close(front_);
    ::close(back_);
}

bool UdpRelay::refuse(bool on) {
    refusing_.store(on);
    return wait_until([&] { return refused_.load() == on; }, 2000);
}

void UdpRelay::point_at(const std::string& target) {
    const std::size_t colon = target.rfind(':');
    const std::lock_guard<std::mutex> guard(target_lock_);
    target_.sin_family = AF_INET;
    ::inet_pton(AF_INET, target.substr(0, colon).c_str(), &target_.sin_addr);
    target_.sin_port = htons(static_cast<std::uint16_t>(std::stoi(target.substr(colon + 1))));
}

void UdpRelay::drop_next(From from, std::size_t at_least, std::size_t at_most) {
    Drop& drop = drops_[static_cast<std::size_t>(from)];
    drop.at_least.store(at_least);
    drop.at_most.store(at_most);
    drop.armed.store(true);
}

bool UdpRelay::drops(From from, std::size_t bytes) {
    Drop& drop = drops_[static_cast<std::size_t>(from)];
    if (blocked_.load() || bytes > drop.passes.load()) {
        ++dropped_;
        return true;
    }
    if (!drop.armed.load() || bytes < drop.at_least.load() || bytes > drop.at_most.load()) return false;
    drop.armed.store(false);
    ++dropped_;
    return true;
}

namespace {

// The id its sender chose for a connection, from a packet that starts one (a QUIC version 1 Initial); empty for any other packet.
std::vector<std::uint8_t> dialer_id(const std::uint8_t* packet, std::size_t bytes) {
    if (bytes < 7 || (packet[0] & 0xF0) != 0xC0) return {};
    const std::size_t at = 6 + std::size_t(packet[5]);
    if (at >= bytes || at + 1 + packet[at] > bytes) return {};
    return {packet + at + 1, packet + at + 1 + packet[at]};
}

} // namespace

// A slow link is busy with one datagram for as long as it takes at its rate, and one that waited goes when the link was free, also if this thread comes late.
void UdpRelay::forward(int socket, const std::uint8_t* data, std::size_t bytes, const sockaddr_in& to) {
    const std::size_t rate = rate_.load();
    if (!rate) {
        ::sendto(socket, data, bytes, 0, reinterpret_cast<const sockaddr*>(&to), sizeof(to));
        return;
    }
    free_ += std::chrono::microseconds(1000000 * bytes / rate);
    under_way_.push_back({free_ + std::chrono::microseconds(delay_us_.load()), socket, {data, data + bytes}, to});
}

void UdpRelay::deliver() {
    for (; !under_way_.empty() && under_way_.front().due <= std::chrono::steady_clock::now(); under_way_.pop_front()) {
        const UnderWay& one = under_way_.front();
        const auto late = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - one.due);
        latest_us_.store(std::max<std::int64_t>(latest_us_.load(), late.count()));
        ::sendto(one.socket, one.bytes.data(), one.bytes.size(), 0, reinterpret_cast<const sockaddr*>(&one.to), sizeof(one.to));
    }
}

void UdpRelay::run() {
    std::set<std::vector<std::uint8_t>> dialers;
    std::array<std::uint8_t, 65536> buffer;
    sockaddr_in client{};
    bool client_known = false;
    pollfd fds[2] = {{front_, POLLIN, 0}, {back_, POLLIN, 0}};
    while (!stop_.load()) {
        if (refusing_.load() && front_ >= 0) {
            ::close(front_);
            front_ = fds[0].fd = -1;
            refused_.store(true);
        } else if (!refusing_.load() && front_ < 0) {
            const int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
            if (fd >= 0 && ::bind(fd, reinterpret_cast<const sockaddr*>(&front_address_), sizeof(front_address_)) == 0) {
                front_ = fds[0].fd = fd;
                refused_.store(false);
            } else if (fd >= 0) ::close(fd);
        }
        deliver();
        // While a slow link has something to do this neither sleeps nor yields: on macOS a thread comes back late from both.
        if (std::chrono::steady_clock::now() < free_) continue;
        int waiting = ::poll(fds, 2, 0);
        if (!waiting) {
            if (under_way_.empty()) waiting = ::poll(fds, 2, 20);
            free_ = std::chrono::steady_clock::now();
        }
        if (waiting <= 0) continue;
        if (fds[0].revents & POLLIN) {
            sockaddr_in from{};
            socklen_t length = sizeof(from);
            const ssize_t size = ::recvfrom(front_, buffer.data(), buffer.size(), 0, reinterpret_cast<sockaddr*>(&from), &length);
            if (size > 0) {
                client = from;
                client_known = true;
                const std::size_t bytes = static_cast<std::size_t>(size);
                if (std::vector<std::uint8_t> id = dialer_id(buffer.data(), bytes); !id.empty() && dialers.insert(std::move(id)).second) ++dials_;
                const std::lock_guard<std::mutex> guard(target_lock_);
                if (!drops(From::Client, bytes)) forward(back_, buffer.data(), bytes, target_);
            }
        }
        if (fds[1].revents & POLLIN) {
            const ssize_t size = ::recv(back_, buffer.data(), buffer.size(), 0);
            if (size > 0 && client_known) {
                const std::size_t bytes = static_cast<std::size_t>(size);
                if (!drops(From::Server, bytes)) forward(front_, buffer.data(), bytes, client);
            }
        }
    }
}

void Pair::connect() {
    const std::vector<std::byte> endpoint = bytes_of(dial_address.empty() ? address_of(*server) : dial_address);
    REQUIRE(client->apply(LinkIntent{LinkIntentKind::Open, kLink, std::span<const std::byte>(endpoint)}) == IntentResult::Accepted);
    REQUIRE(wait([&] { return client_side->ups >= 1 && server_side->ups >= 1; }, 15000));
}

std::vector<std::byte> bytes_of(const std::string& text) {
    const auto* begin = reinterpret_cast<const std::byte*>(text.data());
    return std::vector<std::byte>(begin, begin + text.size());
}

} // namespace quic_test
