// How an iPad finds the main node: the pairing link, its QR code, and Bonjour asked as a browser asks it.
#include "pairing.hpp"

#include <arpa/inet.h>
#include <doctest/doctest.h>
#include <mdns.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "davinci/lib/machines.hpp"
#include "davinci/net/quic/udp.hpp"
#include "test_support.hpp"

namespace {

using namespace dv::pairing;

const std::string kKey = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
constexpr auto kAnswerWait = std::chrono::seconds(10);

// The modules a printed code shows, dark ones true.
std::vector<std::vector<bool>> modules(const std::string& code) {
    std::vector<std::vector<bool>> rows;
    for (size_t at = 0; at < code.size();) {
        const size_t end = code.find('\n', at);
        std::string line = code.substr(at, end - at);
        at = end + 1;
        line = line.substr(line.find('m') + 1);
        line = line.substr(0, line.rfind('\x1b'));
        std::vector<bool> top, bottom;
        for (size_t i = 0; i < line.size();) {
            const std::string c = line.substr(i, line[i] == ' ' ? 1 : 3);
            top.push_back(c == "\u2588" || c == "\u2580");
            bottom.push_back(c == "\u2588" || c == "\u2584");
            i += c.size();
        }
        rows.push_back(top);
        rows.push_back(bottom);
    }
    return rows;
}

// What a browser hears: record names by type, and the values the iPad uses.
struct Heard {
    std::map<int, std::string> names;
    std::string pointer, target, address, key;
    uint16_t port = 0;
};

int hear(int, const sockaddr*, size_t, mdns_entry_type_t, uint16_t, uint16_t type, uint16_t, uint32_t, const void* data, size_t size, size_t name_at, size_t,
         size_t at, size_t length, void* user) {
    Heard& heard = *static_cast<Heard*>(user);
    std::array<char, 256> room;
    const auto text = [](mdns_string_t s) { return std::string(s.str, s.length); };
    heard.names[type] = text(mdns_string_extract(data, size, &name_at, room.data(), room.size()));
    if (type == MDNS_RECORDTYPE_PTR) heard.pointer = text(mdns_record_parse_ptr(data, size, at, length, room.data(), room.size()));
    if (type == MDNS_RECORDTYPE_SRV) {
        const mdns_record_srv_t srv = mdns_record_parse_srv(data, size, at, length, room.data(), room.size());
        heard.target = text(srv.name);
        heard.port = srv.port;
    }
    if (type == MDNS_RECORDTYPE_A) {
        sockaddr_in a{};
        mdns_record_parse_a(data, size, at, length, &a);
        inet_ntop(AF_INET, &a.sin_addr, room.data(), room.size());
        heard.address = room.data();
    }
    if (type == MDNS_RECORDTYPE_TXT) {
        std::array<mdns_record_txt_t, 4> pairs;
        const size_t n = mdns_record_parse_txt(data, size, at, length, pairs.data(), pairs.size());
        for (size_t i = 0; i < n; ++i)
            if (text(pairs[i].key) == "key") heard.key = text(pairs[i].value);
    }
    return 0;
}

// A socket that asks as a browser does, on the network of this machine's address.
struct Browser {
    int socket = -1;
    explicit Browser(const std::string& address) {
        sockaddr_storage parsed{};
        REQUIRE(dv::net::quic::parse_address(address, parsed));
        sockaddr_in own{};
        std::memcpy(&own, &parsed, sizeof(own));
        own.sin_port = 0;
        socket = mdns_socket_open_ipv4(&own);
        REQUIRE(socket >= 0);
    }
    Browser(const Browser&) = delete;
    Browser& operator=(const Browser&) = delete;
    ~Browser() { mdns_socket_close(socket); }
};

// Asks for a name's record until the node answers.
template <class Node> Heard ask(Node& node, const Browser& browser, mdns_record_type_t type, const std::string& name, std::chrono::seconds wait = kAnswerWait) {
    Heard heard;
    alignas(8) std::array<char, 2048> buffer;
    const auto until = std::chrono::steady_clock::now() + wait;
    while (heard.names.empty() && std::chrono::steady_clock::now() < until) {
        REQUIRE(mdns_query_send(browser.socket, type, name.data(), name.size(), buffer.data(), buffer.size(), 0) >= 0);
        for (int i = 0; i < 20 && heard.names.empty(); ++i) {
            node.poll();
            mdns_query_recv(browser.socket, buffer.data(), buffer.size(), hear, &heard, 0);
            usleep(5000);
        }
    }
    return heard;
}

} // namespace

TEST_CASE("pairing: the link carries the address and the key, and a node on every interface gives an address of this machine") {
    CHECK(link("192.168.1.5:7700", kKey) == "davinci://join?address=192.168.1.5:7700&key=" + kKey);
    CHECK(reachable("127.0.0.1:7700") == "127.0.0.1:7700");
    const std::string address = reachable("0.0.0.0:7700");
    CHECK(address.substr(address.rfind(':')) == ":7700");
    CHECK(address.rfind("0.0.0.0", 0) == std::string::npos);
    CHECK(address.rfind("127.", 0) == std::string::npos);
}

TEST_CASE("pairing: the QR code is square, stands in a light margin and shows its three finder patterns") {
    const std::vector<std::vector<bool>> shown = modules(qr_code(link("192.168.1.5:7700", kKey)));
    REQUIRE(!shown.empty());
    const int width = int(shown.front().size());
    for (const std::vector<bool>& row : shown) REQUIRE(int(row.size()) == width);
    // The last character row may hold one light row more than the margin.
    CHECK((int(shown.size()) == width || int(shown.size()) == width + 1));
    constexpr int kMargin = 4, kFinder = 7;
    const auto dark = [&](int x, int y) { return bool(shown[size_t(y)][size_t(x)]); };
    for (int i = 0; i < width; ++i)
        for (int m = 0; m < kMargin; ++m) {
            CHECK_FALSE(dark(i, m));
            CHECK_FALSE(dark(m, i));
            CHECK_FALSE(dark(i, width - 1 - m));
            CHECK_FALSE(dark(width - 1 - m, i));
        }
    const int far = width - kMargin - kFinder;
    for (const auto& [left, top] : {std::pair<int, int>{kMargin, kMargin}, std::pair<int, int>{far, kMargin}, std::pair<int, int>{kMargin, far}})
        for (int y = 0; y < kFinder; ++y)
            for (int x = 0; x < kFinder; ++x) {
                const int ring = std::max(std::abs(x - 3), std::abs(y - 3));
                CHECK(dark(left + x, top + y) == (ring != 2));
            }
}

TEST_CASE("pairing: a Bonjour browser that asks for _davinci._udp learns the node's address and key, and can ask for each record again") {
    const std::string address = reachable("0.0.0.0:7700");
    Advertiser advertiser(address, kKey);
    REQUIRE_MESSAGE(advertiser.error().empty(), advertiser.error());
    const Browser browser(address);
    const Heard found = ask(advertiser, browser, MDNS_RECORDTYPE_PTR, "_davinci._udp.local.");
    CHECK(found.pointer == "davinci-0123456789ab._davinci._udp.local.");
    CHECK(found.names.at(MDNS_RECORDTYPE_SRV) == found.pointer);
    CHECK(found.names.at(MDNS_RECORDTYPE_TXT) == found.pointer);
    CHECK(found.names.at(MDNS_RECORDTYPE_A) == found.target);
    CHECK(found.address + ":" + std::to_string(found.port) == address);
    CHECK(found.key == kKey);

    CHECK(ask(advertiser, browser, MDNS_RECORDTYPE_TXT, found.pointer).key == kKey);
    CHECK(ask(advertiser, browser, MDNS_RECORDTYPE_SRV, found.pointer).port == 7700);
    CHECK(ask(advertiser, browser, MDNS_RECORDTYPE_A, found.target).address == found.address);

    const Advertiser nowhere("somewhere:7700", kKey);
    CHECK_FALSE(nowhere.error().empty());
}

TEST_CASE("pairing: when the main node's address changes, a new link is shown and Bonjour answers with the new address; without an address there is neither") {
    const auto w = test_world(dv::kNodeDevice, kTestReserve);
    dv::register_framework(*w);
    REQUIRE(w->create_with_id(dv::kMainMachine));
    const std::string first = "127.0.0.1:7700", second = reachable("0.0.0.0:7700"), host = "davinci-0123456789ab.local.";
    std::string at;
    std::vector<std::string> links;
    Invitation invitation(*w, kKey, [&] { return at; }, [&](const std::string& shown) { links.push_back(shown); });
    // The machine's own addresses, as its network writes them when they change.
    const auto write = [&](const std::vector<std::string>& addresses) {
        dv::Addresses own;
        for (const std::string& address : addresses) own.list[own.count++] = dv::machines::parse(address).value();
        w->set(dv::kMainMachine, own);
        w->step();
        invitation.poll();
    };
    CHECK(links == std::vector<std::string>{""});

    at = first;
    write({first});
    CHECK(links.back() == link(first, kKey));
    CHECK(ask(invitation, Browser(first), MDNS_RECORDTYPE_A, host).address + ":7700" == first);

    at = second;
    write({second});
    CHECK(links.back() == link(second, kKey));
    CHECK(ask(invitation, Browser(second), MDNS_RECORDTYPE_A, host).address + ":7700" == second);
    // Another interface comes up; iPads still reach the node where they did.
    write({second, "10.99.99.99:7700"});
    CHECK(links.size() == 3);

    at.clear();
    write({});
    CHECK(links.back().empty());
    CHECK(links.size() == 4);
    CHECK(ask(invitation, Browser(second), MDNS_RECORDTYPE_A, host, std::chrono::seconds(1)).names.empty());
}

TEST_CASE("pairing: an address the user names is the link's, shown once, while Bonjour goes on giving the address this machine has") {
    const auto w = test_world(dv::kNodeDevice, kTestReserve);
    dv::register_framework(*w);
    REQUIRE(w->create_with_id(dv::kMainMachine));
    const std::string named = "desk.example.net:7700", first = "127.0.0.1:7700", second = reachable("0.0.0.0:7700"), host = "davinci-0123456789ab.local.";
    std::string at = first;
    std::vector<std::string> links;
    Invitation invitation(*w, kKey, [&] { return at; }, [&](const std::string& shown) { links.push_back(shown); }, named);
    CHECK(ask(invitation, Browser(first), MDNS_RECORDTYPE_A, host).address + ":7700" == first);

    at = second;
    dv::Addresses own;
    own.list[own.count++] = dv::machines::parse(second).value();
    w->set(dv::kMainMachine, own);
    w->step();
    invitation.poll();
    CHECK(ask(invitation, Browser(second), MDNS_RECORDTYPE_A, host).address + ":7700" == second);
    CHECK(links == std::vector<std::string>{link(named, kKey)});
}
