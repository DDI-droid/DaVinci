#include "pairing.hpp"

#include <fcntl.h>
#include <mdns.h>
#include <netinet/in.h>
#include <openssl/crypto.h>
#include <openssl/rand.h>
#include <poll.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <qrcodegen.hpp>
#include <sstream>
#include <string_view>
#include <utility>

#include "davinci/net/quic/udp.hpp"
#include "davinci/step_reads.hpp"

namespace dv::pairing {

namespace quic = dv::net::quic;

namespace {

// An address of the documentation range: asking for the route to it sends nothing.
constexpr const char* kElsewhere = "192.0.2.1:9";
// The light margin a QR code needs on every side, in modules.
constexpr int kQuietZone = 4;
constexpr std::string_view kService = "_davinci._udp.local.";
// Characters of the key in the names the node goes by.
constexpr std::size_t kNameKeyChars = 12;
// The most packets one poll reads, so a flood cannot hold up the node's step.
constexpr int kPacketsPerPoll = 32;
constexpr std::size_t kPacketBytes = 9000;
// The library reads a question's type and class just past a name that ends the packet.
constexpr std::size_t kReadPast = 16;
constexpr auto kCodeLives = std::chrono::minutes(15);
constexpr mode_t kOwnerOnly = S_IRUSR | S_IWUSR;
constexpr int kMostAsking = 8;

mdns_string_t text(std::string_view s) { return {s.data(), s.size()}; }

std::string today() {
    const std::time_t now = std::time(nullptr);
    std::tm day{};
    localtime_r(&now, &day);
    char date[16];
    return std::string(date, std::strftime(date, sizeof(date), "%Y-%m-%d", &day));
}

// The folder of the list, held while the list is changed or read, so what counts here is always what the file had last.
class Folder {
public:
    explicit Folder(const std::string& file) {
        const std::string folder = std::filesystem::path(file).parent_path().string();
        fd_ = ::open(folder.empty() ? "." : folder.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (fd_ >= 0) ::flock(fd_, LOCK_EX);
    }
    ~Folder() {
        if (fd_ >= 0) ::close(fd_);
    }
    Folder(const Folder&) = delete;
    Folder& operator=(const Folder&) = delete;
    // Makes a name given in it last through a crash.
    bool sync() const { return fd_ >= 0 && ::fsync(fd_) == 0; }

private:
    int fd_ = -1;
};

bool runs(const std::future<bool>& work) { return work.valid() && work.wait_for(std::chrono::seconds(0)) != std::future_status::ready; }

// A socket for programs on this machine, and its address; no socket when the path is too long for one.
int local_socket(const std::string& path, sockaddr_un& address, int flags) {
    address = {};
    address.sun_family = AF_UNIX;
    if (path.size() >= sizeof(address.sun_path)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    std::memcpy(address.sun_path, path.c_str(), path.size());
    return ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | flags, 0);
}

} // namespace

Paired::Paired(std::string file, std::function<Clock::time_point()> now) : file_(std::move(file)), now_(std::move(now)) { read_now(); }

std::vector<Device> Paired::list() const {
    const std::lock_guard<std::mutex> guard(lock_);
    return devices_;
}

bool Paired::has(const std::string& key) const {
    const std::lock_guard<std::mutex> guard(lock_);
    return std::any_of(devices_.begin(), devices_.end(), [&](const Device& d) { return d.key == key; });
}

void Paired::refresh() {
    if (until_.load() != Clock::time_point::min() && !expects_one()) {
        until_ = Clock::time_point::min();
        code_ = {};
        std::puts("the code to pair a device with has ended; for another: davinci-node pair");
        std::fflush(stdout);
    }
    if (!runs(read_)) read_ = std::async(std::launch::async, [this] { return read_now(); });
}

bool Paired::read_now() {
    const Folder folder(file_);
    std::optional<std::vector<Device>> devices = read();
    if (devices) know(std::move(*devices));
    return devices.has_value();
}

// The list as the file has it, empty before the first device; nothing if it can't be read whole, with errno saying why.
std::optional<std::vector<Device>> Paired::read() const {
    reads_file(file_.c_str());
    std::vector<Device> devices;
    std::ifstream file(file_);
    if (!file) return errno == ENOENT ? std::optional(devices) : std::nullopt;
    for (std::string line; std::getline(file, line);) {
        std::istringstream words(line);
        Device d;
        if (!(words >> d.key >> d.kind >> d.since)) {
            errno = EINVAL;
            return std::nullopt;
        }
        devices.push_back(std::move(d));
    }
    return file.bad() ? std::nullopt : std::optional(devices);
}

void Paired::know(std::vector<Device> devices) {
    const std::lock_guard<std::mutex> guard(lock_);
    devices_ = std::move(devices);
}

bool Paired::expects_one() const { return now_() < until_.load(); }

std::string Paired::new_code() {
    until_ = RAND_bytes(code_.data(), int(code_.size())) == 1 ? now_() + kCodeLives : Clock::time_point::min();
    return code();
}

std::string Paired::code() const {
    if (!expects_one()) return {};
    std::string hex;
    for (const std::uint8_t byte : code_) {
        char digits[3];
        std::snprintf(digits, sizeof(digits), "%02x", byte);
        hex += digits;
    }
    return hex;
}

// One device is saved at a time, and the others wait their turn.
net::PairResult Paired::pair(const std::string& key, MachineKind kind, const net::PairingCode& code) {
    if (runs(saved_)) return net::PairResult::Saving;
    if (has(key)) return net::PairResult::Paired;
    if (saved_.valid() && key == saving_ && !saved_.get()) return net::PairResult::Refused;
    if (!expects_one() || CRYPTO_memcmp(code.data(), code_.data(), code.size()) != 0) return net::PairResult::Refused;
    saving_ = key;
    saved_ = std::async(std::launch::async, [this, key, kind, until = until_.load()] { return save(key, kind, until); });
    return net::PairResult::Saving;
}

// The device's code is spent once its key is on disk; one that was asked for since goes on waiting.
bool Paired::save(const std::string& key, MachineKind kind, Clock::time_point until) {
    const Device device{key, kind == MachineKind::IPad ? "iPad" : "node", today()};
    const auto put = [&](std::vector<Device>& devices) {
        // Another board may have paired it a moment ago.
        std::erase_if(devices, [&](const Device& d) { return d.key == key; });
        devices.push_back(device);
    };
    if (!change(put)) {
        std::fprintf(stderr, "cannot pair a device: its key cannot be saved in %s: %s\n", file_.c_str(), std::strerror(errno));
        return false;
    }
    until_.compare_exchange_strong(until, Clock::time_point::min());
    const std::string name = key.substr(0, kNameKeyChars);
    std::printf("a new device is paired: %s %s; if it isn't yours, take it off with: davinci-node unpair %s\n", device.kind.c_str(), name.c_str(), name.c_str());
    std::fflush(stdout);
    return true;
}

bool Paired::remove(const std::string& key) {
    return change([&](std::vector<Device>& devices) { std::erase_if(devices, [&](const Device& d) { return d.key == key; }); });
}

// The new list is whole on disk before it takes the old one's name, and counts once that name is on disk too.
bool Paired::change(const std::function<void(std::vector<Device>&)>& edit) {
    const Folder folder(file_);
    std::optional<std::vector<Device>> devices = read();
    if (!devices) return false;
    edit(*devices);
    std::string text;
    for (const Device& d : *devices) text += d.key + " " + d.kind + " " + d.since + "\n";
    const std::string unnamed = file_ + ".new";
    const int fd = ::open(unnamed.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, kOwnerOnly);
    if (fd < 0) return false;
    const bool whole = ::write(fd, text.data(), text.size()) == ssize_t(text.size()) && ::fsync(fd) == 0;
    ::close(fd);
    if (!whole || std::rename(unnamed.c_str(), file_.c_str()) != 0 || !folder.sync()) return false;
    know(std::move(*devices));
    return true;
}

std::string reachable(const std::string& listening) {
    sockaddr_storage address{}, elsewhere{}, source{};
    if (!quic::parse_address(listening, address) || !quic::is_wildcard(address)) return listening;
    const std::string port = listening.substr(listening.rfind(':'));
    if (quic::parse_address(kElsewhere, elsewhere) && quic::source_for(elsewhere, source)) {
        const std::string from = quic::format_address(source);
        return from.substr(0, from.rfind(':')) + port;
    }
    for (const sockaddr_storage& own : quic::interface_addresses())
        if (own.ss_family == AF_INET) {
            const std::string from = quic::format_address(own);
            return from.substr(0, from.rfind(':')) + port;
        }
    return {};
}

std::string link(const std::string& address, const std::string& key, const std::string& code) {
    return "davinci://join?address=" + address + (code.empty() ? "" : "&code=" + code) + "&key=" + key;
}

std::optional<std::string> ask_for_link(const std::string& socket) {
    sockaddr_un address;
    const int fd = local_socket(socket, address, 0);
    std::optional<std::string> answer;
    if (fd >= 0 && ::connect(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0) {
        answer.emplace();
        std::array<char, 512> part;
        for (ssize_t n; (n = ::read(fd, part.data(), part.size())) > 0;) answer->append(part.data(), std::size_t(n));
    }
    if (fd >= 0) ::close(fd);
    return answer;
}

bool dialable(const std::string& host) {
    sockaddr_storage address{};
    if (!quic::parse_address(host + ":1", address) || address.ss_family != AF_INET || quic::is_wildcard(address)) return false;
    return (ntohl(reinterpret_cast<const sockaddr_in*>(&address)->sin_addr.s_addr) >> 24) != IN_LOOPBACKNET;
}

std::string qr_code(const std::string& text) {
    const qrcodegen::QrCode code = qrcodegen::QrCode::encodeText(text.c_str(), qrcodegen::QrCode::Ecc::LOW);
    const int end = code.getSize() + kQuietZone;
    std::string out;
    // A character shows two modules, one above the other; outside the code every module is light.
    for (int y = -kQuietZone; y < end; y += 2) {
        out += "\x1b[30;107m";
        for (int x = -kQuietZone; x < end; ++x) {
            const bool top = code.getModule(x, y), bottom = code.getModule(x, y + 1);
            out += top && bottom ? "\u2588" : top ? "\u2580" : bottom ? "\u2584" : " ";
        }
        out += "\x1b[0m\n";
    }
    return out;
}

struct Advertiser::Impl {
    int socket = -1;
    std::string error, instance, host, key;
    sockaddr_in address{};
    alignas(8) std::array<char, kPacketBytes> in{};
    alignas(8) std::array<char, kPacketBytes> out{};

    mdns_record_t named(std::string_view name, mdns_record_type_t type) const {
        mdns_record_t r{};
        r.name = text(name);
        r.type = type;
        return r;
    }
    mdns_record_t pointer() const {
        mdns_record_t r = named(kService, MDNS_RECORDTYPE_PTR);
        r.data.ptr.name = text(instance);
        return r;
    }
    mdns_record_t service() const {
        mdns_record_t r = named(instance, MDNS_RECORDTYPE_SRV);
        r.data.srv.name = text(host);
        r.data.srv.port = ntohs(address.sin_port);
        return r;
    }
    mdns_record_t location() const {
        mdns_record_t r = named(host, MDNS_RECORDTYPE_A);
        r.data.a.addr = address;
        return r;
    }
    mdns_record_t node_key() const {
        mdns_record_t r = named(instance, MDNS_RECORDTYPE_TXT);
        r.data.txt.key = text("key");
        r.data.txt.value = text(key);
        return r;
    }

    // Every answer carries all four records, so a browser needs one; the library writes a TXT record only beside another.
    void on_question(const sockaddr* from, std::size_t from_size, uint16_t query, uint16_t type, uint16_t question_class, const void* packet,
                    std::size_t size, std::size_t at) {
        std::array<char, 256> room;
        const mdns_string_t asked = mdns_string_extract(packet, size, &at, room.data(), room.size());
        const auto is = [&](std::string_view name) { return asked.length == name.size() && strncasecmp(asked.str, name.data(), name.size()) == 0; };
        const auto wants = [&](mdns_record_type_t t) { return type == t || type == MDNS_RECORDTYPE_ANY; };
        const std::array<mdns_record_t, 4> all{pointer(), service(), location(), node_key()};
        std::size_t answer = all.size();
        if (is(kService) && wants(MDNS_RECORDTYPE_PTR)) answer = 0;
        else if (is(instance) && (wants(MDNS_RECORDTYPE_SRV) || wants(MDNS_RECORDTYPE_TXT))) answer = 1;
        else if (is(host) && wants(MDNS_RECORDTYPE_A)) answer = 2;
        if (answer == all.size()) return;
        std::array<mdns_record_t, 3> beside;
        std::size_t n = 0;
        for (std::size_t i = 0; i < all.size(); ++i)
            if (i != answer) beside[n++] = all[i];
        const bool from_browser = from->sa_family == AF_INET && ntohs(reinterpret_cast<const sockaddr_in*>(from)->sin_port) == MDNS_PORT;
        if ((question_class & MDNS_UNICAST_RESPONSE) || !from_browser)
            mdns_query_answer_unicast(socket, from, from_size, out.data(), out.size(), query, mdns_record_type_t(type), asked.str, asked.length, all[answer],
                                      nullptr, 0, beside.data(), beside.size());
        else mdns_query_answer_multicast(socket, out.data(), out.size(), all[answer], nullptr, 0, beside.data(), beside.size());
    }

    static int on_record(int, const sockaddr* from, std::size_t from_size, mdns_entry_type_t entry, uint16_t query, uint16_t type, uint16_t record_class,
                         uint32_t, const void* packet, std::size_t size, std::size_t name_at, std::size_t, std::size_t, std::size_t, void* self) {
        if (entry == MDNS_ENTRYTYPE_QUESTION) static_cast<Impl*>(self)->on_question(from, from_size, query, type, record_class, packet, size, name_at);
        return 0;
    }
};

Advertiser::Advertiser(const std::string& address, const std::string& key) : impl_(std::make_unique<Impl>()) {
    sockaddr_storage at{};
    if (!quic::parse_address(address, at) || at.ss_family != AF_INET) {
        impl_->error = address + " is not an IPv4 address and port";
        return;
    }
    std::memcpy(&impl_->address, &at, sizeof(impl_->address));
    const std::string name = "davinci-" + key.substr(0, kNameKeyChars);
    impl_->instance = name + "." + std::string(kService);
    impl_->host = name + ".local.";
    impl_->key = key;
    sockaddr_in listen = impl_->address;
    listen.sin_port = htons(MDNS_PORT);
    impl_->socket = mdns_socket_open_ipv4(&listen);
    if (impl_->socket < 0) {
        impl_->error = std::string("cannot open the Bonjour port on ") + address + ": " + std::strerror(errno);
        return;
    }
    const std::array<mdns_record_t, 3> beside{impl_->service(), impl_->location(), impl_->node_key()};
    mdns_announce_multicast(impl_->socket, impl_->out.data(), impl_->out.size(), impl_->pointer(), nullptr, 0, beside.data(), beside.size());
}

Advertiser::~Advertiser() {
    if (impl_->socket < 0) return;
    const std::array<mdns_record_t, 3> beside{impl_->service(), impl_->location(), impl_->node_key()};
    mdns_goodbye_multicast(impl_->socket, impl_->out.data(), impl_->out.size(), impl_->pointer(), nullptr, 0, beside.data(), beside.size());
    mdns_socket_close(impl_->socket);
}

const std::string& Advertiser::error() const { return impl_->error; }

void Advertiser::poll() {
    if (impl_->socket < 0) return;
    for (int i = 0; i < kPacketsPerPoll; ++i) {
        pollfd ready{impl_->socket, POLLIN, 0};
        if (::poll(&ready, 1, 0) <= 0) return;
        mdns_socket_listen(impl_->socket, impl_->in.data(), impl_->in.size() - kReadPast, Impl::on_record, impl_.get());
    }
}

Invitation::Invitation(World& w, Paired& paired, std::string key, const std::string& socket, std::function<std::string()> where,
                       std::function<void(const std::string& address)> show, const std::string& named)
    : w_(w), paired_(paired), key_(std::move(key)), named_(named), where_(std::move(where)), show_(std::move(show)) {
    sockaddr_un address;
    asked_ = local_socket(socket, address, SOCK_NONBLOCK);
    ::unlink(socket.c_str());
    // Only its owner may ask, from the moment it has a name.
    if (asked_ < 0 || ::fchmod(asked_, kOwnerOnly) != 0 || ::bind(asked_, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0 ||
        ::listen(asked_, kMostAsking) != 0)
        w_.report("pairing: davinci-node pair cannot reach this board through %s: %s", socket.c_str(), std::strerror(errno));
    if (!named_.empty()) show_(named_);
    move_to(where_());
    library_system(w_, "dv.pairing", [this](World&) { poll(); });
}

// The socket's name stays, as a board that opened since may have taken it.
Invitation::~Invitation() {
    w_.remove_system("dv.pairing");
    if (asked_ >= 0) ::close(asked_);
}

void Invitation::move_to(const std::string& address) {
    address_ = address;
    // The old one says goodbye before its replacement, whose socket is on the new address's network.
    advertiser_.reset();
    if (!address_.empty()) {
        advertiser_ = std::make_unique<Advertiser>(address_, key_);
        if (!advertiser_->error().empty()) w_.report("pairing: iPads cannot find this board over Bonjour: %s", advertiser_->error().c_str());
    }
    if (named_.empty()) show_(address_);
}

// Whoever asks gets a link with a new code, and nothing while this machine has no address.
void Invitation::answer() {
    for (int fd; (fd = ::accept4(asked_, nullptr, nullptr, SOCK_CLOEXEC)) >= 0; ::close(fd)) {
        const std::string& address = named_.empty() ? address_ : named_;
        const std::string text = address.empty() ? std::string() : link(address, key_, paired_.new_code());
        ::send(fd, text.data(), text.size(), MSG_NOSIGNAL);
    }
}

void Invitation::poll() {
    if (const Addresses* own = w_.get<Addresses>(kMainMachine); own && std::memcmp(own, &own_, sizeof(own_)) != 0) {
        own_ = *own;
        if (const std::string address = where_(); address != address_) move_to(address);
    }
    if (advertiser_) advertiser_->poll();
    if (asked_ >= 0) answer();
}

} // namespace dv::pairing
