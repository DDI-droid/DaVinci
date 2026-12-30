#pragma once
#include <atomic>
#include <chrono>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "davinci/framework.hpp"
#include "davinci/net/cluster.hpp"
#include "davinci/net/network.hpp"

// How an iPad finds this main node and is let in: a link with its address, its key and a code, as text and as a QR code; and the first two over Bonjour.
namespace dv::pairing {

// Characters of a key in the names people read.
inline constexpr std::size_t kNameKeyChars = 12;
inline constexpr const char *kIPad = "iPad", *kNode = "node";

// A device on the list: its key's hash, which of the two it is, and the day it was paired.
struct Device {
    std::string key, kind, since;
};

// The devices paired with this main node, as last read from the file beside its key that every board process reads too; and the code that lets one more in, kept only in memory.
class Paired final : public net::PairedDevices {
public:
    using Clock = std::chrono::steady_clock;

    explicit Paired(std::string file, std::function<Clock::time_point()> now = Clock::now);
    std::vector<Device> list() const;
    // Takes a device off the list; true once that is saved. A main node that runs closes its links within a second.
    bool remove(const std::string& key);
    // A new code for one device, in hex, good for fifteen minutes; it takes the place of the one before.
    std::string new_code();
    // The code that waits for a device; empty if none does.
    std::string code() const;

    // Whether a code waits; from memory, also on the stack's key thread.
    bool expects_one() const;
    // Puts the device on the list if it shows the code that waits; true once that is saved.
    bool pair(const std::string& key, MachineKind kind, const net::PairingCode& code);

    bool has(const std::string& key) const override;
    bool read_now() override;
    // Also says when the code has ended unused.
    void refresh() override;

private:
    void know(std::vector<Device> devices);
    bool change(const std::function<void(std::vector<Device>&)>& edit);

    std::string file_;
    std::function<Clock::time_point()> now_;
    mutable std::mutex lock_; // Holds devices_, which the stack's key thread asks about too.
    std::vector<Device> devices_;
    net::PairingCode code_{};
    std::atomic<Clock::time_point> until_{Clock::time_point::min()};
    // The reading that runs beside the steps; destroyed first, which waits for it.
    std::future<bool> read_;
};

// Where an iPad on this network reaches a node listening at `listening` ("ip:port"); for every interface, the address this machine's own traffic leaves from, or empty while it has none.
std::string reachable(const std::string& listening);

std::string link(const std::string& address, const std::string& key, const std::string& code = {});

// What a link says to a machine that joins: the main node, "host:port#key", and the code.
struct Invited {
    std::string main_node, code;
};
// Nothing if it is no such link.
std::optional<Invited> read_link(const std::string& link);

// Asks the main node that listens on this socket for a link with a new code: nothing when none does, empty while it has no address.
std::optional<std::string> ask_for_link(const std::string& socket);

// Whether an iPad can dial this as a main node's address without its port: an IPv4 address, as the node listens on, and not a loopback one.
bool dialable(const std::string& host);

// The text as a QR code for a terminal, black on white whatever the terminal's own colours.
std::string qr_code(const std::string& text);

// Prints a link that pairs an iPad, and its QR code on a terminal.
void show_code(const std::string& link);
// The same for a link that has a code, and else where paired iPads find this main node; empty while it has no address.
void show_link(const std::string& link);

// Answers Bonjour browsers looking for _davinci._udp on the address's network: the address, and a TXT record key=<the node's key>.
class Advertiser {
public:
    Advertiser(const std::string& address, const std::string& key);
    ~Advertiser();
    Advertiser(const Advertiser&) = delete;
    Advertiser& operator=(const Advertiser&) = delete;

    // Empty while it can answer; otherwise why it cannot.
    const std::string& error() const;
    // Answers the questions that have come, without waiting.
    void poll();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Where iPads find the main node: its Bonjour answers, and its links for whoever asks on `socket`, at the address `where` gives as this machine's addresses change; `show` gets each new address, empty while there is none. A `named` address is the links' instead, always.
class Invitation {
public:
    Invitation(Paired& paired, std::string key, const std::string& socket, std::function<std::string()> where,
               std::function<void(const std::string& address)> show, const std::string& named = {});
    ~Invitation();
    Invitation(const Invitation&) = delete;
    Invitation& operator=(const Invitation&) = delete;
    // Whether the address has changed; asked about once a second.
    void look();
    // Answers who has asked, without waiting.
    void poll();

private:
    void move_to(const std::string& address);
    void answer();

    Paired& paired_;
    int asked_ = -1;
    std::string key_, address_, named_;
    std::function<std::string()> where_;
    std::function<void(const std::string& address)> show_;
    std::unique_ptr<Advertiser> advertiser_;
};

} // namespace dv::pairing
