#pragma once
#include <functional>
#include <memory>
#include <string>

#include "davinci/framework.hpp"

// How an iPad finds this main node: a link with its address and key, as text and as a QR code, and the same over Bonjour.
namespace dv::pairing {

// Where an iPad on this network reaches a node listening at `listening` ("ip:port"); for every interface, the address this machine's own traffic leaves from, or empty while it has none.
std::string reachable(const std::string& listening);

std::string link(const std::string& address, const std::string& key);

// Whether an iPad can dial this as a main node's address without its port: an IPv4 address, as the node listens on, and not a loopback one.
bool dialable(const std::string& host);

// The text as a QR code for a terminal, black on white whatever the terminal's own colours.
std::string qr_code(const std::string& text);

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

// The main node's link for iPads and its Bonjour answers, at the address `where` gives as this machine's addresses change; `show` gets each new link, empty while there is no address. A `named` address is the link's instead, always.
class Invitation {
public:
    Invitation(World& w, std::string key, std::function<std::string()> where, std::function<void(const std::string& link)> show, const std::string& named = {});
    ~Invitation();
    Invitation(const Invitation&) = delete;
    Invitation& operator=(const Invitation&) = delete;
    // Follows the main node's Addresses, and answers the Bonjour questions that have come; the system dv.pairing runs it as each step begins.
    void poll();

private:
    void move_to(const std::string& address);

    World& w_;
    Addresses own_;
    std::string key_, address_, named_;
    std::function<std::string()> where_;
    std::function<void(const std::string& link)> show_;
    std::unique_ptr<Advertiser> advertiser_;
};

} // namespace dv::pairing
