// How an iPad finds the main node and is let in: the pairing link, its QR code, Bonjour asked as a browser asks it, and the list of paired devices, over real QUIC.
#include "pairing.hpp"

#include <arpa/inet.h>
#include <doctest/doctest.h>
#include <fcntl.h>
#include <mdns.h>
#include <sys/file.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "davinci/lib/machines.hpp"
#include "davinci/net/quic/udp.hpp"
#include "quic/forest.hpp"
#include "scratch_dir.hpp"
#include "slow_files.hpp"
#include "test_support.hpp"

namespace {

using namespace dv::pairing;

const std::string kKey = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef", kCode = "00112233445566778899aabbccddeeff";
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

std::string text_in(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

// What this program prints while the work runs.
template <class Work> std::string printed(const std::string& into, Work&& work) {
    std::fflush(stdout);
    const int was = dup(STDOUT_FILENO), file = open(into.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    REQUIRE(was >= 0);
    REQUIRE(file >= 0);
    dup2(file, STDOUT_FILENO);
    close(file);
    work();
    std::fflush(stdout);
    dup2(was, STDOUT_FILENO);
    close(was);
    return text_in(into);
}

dv::net::PairingCode bytes_of_code(const std::string& hex) {
    dv::net::PairingCode code{};
    REQUIRE(hex.size() == 2 * code.size());
    for (size_t i = 0; i < code.size(); ++i) code[i] = uint8_t(std::stoul(hex.substr(2 * i, 2), nullptr, 16));
    return code;
}

// Asks until the list is saved, as the network does at each step.
bool let_in(Paired& list, const std::string& key, dv::MachineKind kind, const dv::net::PairingCode& code) {
    dv::net::PairResult result;
    while ((result = list.pair(key, kind, code)) == dv::net::PairResult::Saving) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    return result == dv::net::PairResult::Paired;
}

// Another program that changes the list, on a disk that takes so long.
class SlowChange {
public:
    explicit SlowChange(const std::string& folder) : folder_(open(folder.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC)) {
        REQUIRE(flock(folder_, LOCK_EX) == 0);
        thread_ = std::thread([this] {
            std::this_thread::sleep_for(kTakes);
            goes_on_ = false;
            flock(folder_, LOCK_UN);
        });
    }
    ~SlowChange() {
        thread_.join();
        close(folder_);
    }
    SlowChange(const SlowChange&) = delete;
    SlowChange& operator=(const SlowChange&) = delete;
    bool goes_on() const { return goes_on_; }
    static constexpr std::chrono::milliseconds kTakes{1500};

private:
    int folder_;
    std::atomic<bool> goes_on_{true};
    std::thread thread_;
};

// Main nodes that share a list, each with a board of its own, and devices that dial them.
struct Cluster {
    ScratchDir dir;
    std::atomic<Paired::Clock::time_point> now{Paired::Clock::now()};

    Paired list() {
        return Paired(dir.path + "/paired", [this] { return now.load(); });
    }
    static quic_test::Machine main(Paired& paired, uint64_t board = 1) {
        dv::net::NetworkConfig network;
        network.main = true;
        network.paired = &paired;
        quic_test::Start start;
        start.sync.board = board;
        start.tune = [&paired](dv::net::QuicConfig& config) { config.accept_peer = dv::net::Network::peer_hook(paired); };
        return quic_test::start("paired-main", network, std::move(start));
    }
    static quic_test::Machine device(const std::string& name, const std::string& code, const quic_test::Machine& main) {
        dv::net::NetworkConfig network;
        network.kind = dv::MachineKind::IPad;
        network.main_endpoint = quic_test::address_of(*main.stack) + "#" + main.stack->key();
        network.code = code;
        return quic_test::start(name, network, quic_test::Start{});
    }
};

// Whether the main node has made an entity for the device.
bool known(const quic_test::Forest& forest, const quic_test::Machine& device) {
    return bool(dv::machines::find(*forest.main.world, std::span<const uint8_t, 32>(quic_test::key_of(*device.stack))));
}

bool turned_away(quic_test::Forest& forest, const quic_test::Machine& device) {
    return forest.until([&] { return device.network->not_paired(); }) && !device.sync->joined() && !known(forest, device);
}

} // namespace

TEST_CASE("pairing: a code is sixteen random bytes, good for one device and for fifteen minutes; a new one takes its place") {
    Cluster cluster;
    Paired paired = cluster.list();
    CHECK(paired.code().empty());
    CHECK_FALSE(paired.expects_one());
    CHECK_FALSE(let_in(paired, kKey, dv::MachineKind::IPad, dv::net::PairingCode{}));

    const std::string first = paired.new_code(), second = paired.new_code();
    CHECK(first.size() == 32);
    CHECK(second != first);
    CHECK(paired.code() == second);
    CHECK_FALSE(let_in(paired, kKey, dv::MachineKind::IPad, bytes_of_code(first)));
    cluster.now = cluster.now.load() + std::chrono::minutes(15);
    CHECK(paired.code().empty());
    CHECK_FALSE(paired.expects_one());
    CHECK_FALSE(let_in(paired, kKey, dv::MachineKind::IPad, bytes_of_code(second)));
    CHECK(paired.list().empty());

    const std::string third = paired.new_code();
    cluster.now = cluster.now.load() + std::chrono::minutes(15) - std::chrono::seconds(1);
    CHECK(let_in(paired, kKey, dv::MachineKind::IPad, bytes_of_code(third)));
    CHECK(paired.has(kKey));
    CHECK(paired.code().empty());
    CHECK_FALSE(let_in(paired, std::string(64, 'a'), dv::MachineKind::IPad, bytes_of_code(third)));
}

TEST_CASE("pairing: when a code's fifteen minutes are over the node says so, once; of a code that was used it says nothing more") {
    Cluster cluster;
    Paired paired = cluster.list();
    const std::string into = cluster.dir.path + "/printed", another = "davinci-node pair";
    const auto second_later = [&] { return printed(into, [&] { paired.refresh(); }); };
    CHECK(second_later().empty());
    paired.new_code();
    CHECK(second_later().empty());
    cluster.now = cluster.now.load() + std::chrono::minutes(15);
    const std::string said = second_later();
    CHECK_MESSAGE(said.find(another) != std::string::npos, said);
    CHECK(std::count(said.begin(), said.end(), '\n') == 1);
    CHECK(second_later().empty());

    REQUIRE(let_in(paired, kKey, dv::MachineKind::IPad, bytes_of_code(paired.new_code())));
    cluster.now = cluster.now.load() + std::chrono::minutes(15);
    CHECK(second_later().empty());
}

TEST_CASE("pairing: the list is a file with a device a line: its key, its kind and the day; it never holds a code, and what one program changes counts for another once that reads it again") {
    Cluster cluster;
    Paired paired = cluster.list(), other = cluster.list();
    const std::string code = paired.new_code(), node = std::string(64, 'b');
    REQUIRE(let_in(paired, kKey, dv::MachineKind::IPad, bytes_of_code(code)));
    // It answers from memory, as handshakes wait for the answer.
    CHECK_FALSE(other.has(kKey));
    CHECK(other.read_now());
    CHECK(other.has(kKey));
    REQUIRE(let_in(other, node, dv::MachineKind::Node, bytes_of_code(other.new_code())));
    CHECK(paired.read_now());
    const std::vector<Device> devices = paired.list();
    REQUIRE(devices.size() == 2);
    CHECK(devices[0].key == kKey);
    CHECK(devices[0].kind == "iPad");
    CHECK(devices[0].since.size() == std::string("2026-12-27").size());
    CHECK(devices[1].key == node);
    CHECK(devices[1].kind == "node");
    CHECK(text_in(cluster.dir.path + "/paired") == kKey + " iPad " + devices[0].since + "\n" + node + " node " + devices[1].since + "\n");
    CHECK(other.remove(kKey));
    CHECK_FALSE(other.has(kKey));
    CHECK(paired.read_now());
    CHECK_FALSE(paired.has(kKey));
    CHECK(paired.has(node));
}

TEST_CASE("pairing: a device that pairs again keeps one line in the list, also when another board paired it a moment ago") {
    Cluster cluster;
    Paired paired = cluster.list(), other = cluster.list();
    REQUIRE(let_in(paired, kKey, dv::MachineKind::Node, bytes_of_code(paired.new_code())));
    REQUIRE(let_in(other, kKey, dv::MachineKind::IPad, bytes_of_code(other.new_code())));
    REQUIRE(other.list().size() == 1);
    CHECK(text_in(cluster.dir.path + "/paired") == kKey + " iPad " + other.list().front().since + "\n");
}

TEST_CASE("pairing: while the list cannot be read whole, the devices known from it stay paired and nothing is written over it") {
    Cluster cluster;
    Paired paired = cluster.list();
    REQUIRE(let_in(paired, kKey, dv::MachineKind::IPad, bytes_of_code(paired.new_code())));
    const std::string file = cluster.dir.path + "/paired", whole = text_in(file), torn = whole + std::string(20, 'c') + "\n", node = std::string(64, 'b');
    std::ofstream(file) << torn;
    CHECK_FALSE(paired.read_now());
    CHECK(paired.has(kKey));
    const std::string code = paired.new_code();
    CHECK_FALSE(let_in(paired, node, dv::MachineKind::Node, bytes_of_code(code)));
    CHECK_FALSE(paired.remove(kKey));
    CHECK(paired.has(kKey));
    CHECK(text_in(file) == torn);

    std::ofstream(file) << whole;
    CHECK(paired.read_now());
    CHECK(let_in(paired, node, dv::MachineKind::Node, bytes_of_code(code)));
    CHECK(paired.list().size() == 2);
}

TEST_CASE("pairing: a key that cannot be saved is not let in, and the code goes on waiting") {
    Cluster cluster;
    Paired paired = cluster.list();
    const std::string code = paired.new_code();
    // A folder stands where the new list goes.
    std::filesystem::create_directories(cluster.dir.path + "/paired.new/taken");
    CHECK_FALSE(let_in(paired, kKey, dv::MachineKind::IPad, bytes_of_code(code)));
    CHECK_FALSE(paired.has(kKey));
    CHECK(paired.code() == code);
    std::filesystem::remove_all(cluster.dir.path + "/paired.new");
    CHECK(let_in(paired, kKey, dv::MachineKind::IPad, bytes_of_code(code)));
}

TEST_CASE("pairing: while a device's key is saved it isn't paired yet and the code lets no other in; then the code is spent, also when nobody asks for the device any more") {
    Cluster cluster;
    Paired paired = cluster.list();
    const std::string other(64, 'b');
    const auto ask = [&](const std::string& key, const std::string& code) { return paired.pair(key, dv::MachineKind::IPad, bytes_of_code(code)); };
    const auto listed = [&](const std::string& key) { return quic_test::wait_until([&] { return paired.has(key); }, quic_test::kJoinMs); };
    const std::string code = paired.new_code();
    {
        const SlowChange change(cluster.dir.path);
        CHECK(ask(kKey, code) == dv::net::PairResult::Saving);
        CHECK(ask(kKey, code) == dv::net::PairResult::Saving);
        CHECK(ask(other, code) == dv::net::PairResult::Saving);
        CHECK_FALSE(paired.has(kKey));
        CHECK(change.goes_on());
    }
    CHECK(listed(kKey));
    CHECK(quic_test::wait_until([&] { return paired.code().empty(); }, quic_test::kJoinMs));
    CHECK_FALSE(let_in(paired, other, dv::MachineKind::IPad, bytes_of_code(code)));

    // Nobody heard that it was saved, which says nothing about its next code.
    REQUIRE(paired.remove(kKey));
    CHECK(let_in(paired, kKey, dv::MachineKind::IPad, bytes_of_code(paired.new_code())));

    // A code that was asked for while the list is saved waits for the next device.
    std::string next;
    const std::string third = paired.new_code();
    {
        const SlowChange change(cluster.dir.path);
        CHECK(ask(other, third) == dv::net::PairResult::Saving);
        cluster.now = cluster.now.load() + std::chrono::seconds(1);
        next = paired.new_code();
    }
    CHECK(let_in(paired, std::string(64, 'c'), dv::MachineKind::Node, bytes_of_code(next)));
    CHECK(listed(other));
}

TEST_CASE("pairing: over QUIC, no step waits while a device's key is saved and the list is read again; the device gets in once its key is on disk") {
    Cluster cluster;
    Paired paired = cluster.list();
    quic_test::Machine main = Cluster::main(paired);
    quic_test::Machine device = Cluster::device("paired-a", paired.new_code(), main);
    const std::string key = device.stack->key();
    Longest steps;
    bool early = false;
    {
        const SlowChange change(cluster.dir.path);
        CHECK(quic_test::wait_until(
            [&] {
                steps.of([&] { main.world->step(); });
                device.world->step();
                const bool in = paired.has(key) || device.sync->joined();
                early |= in && change.goes_on();
                return device.sync->joined();
            },
            quic_test::kJoinMs));
    }
    CHECK_FALSE(early);
    CHECK(text_in(cluster.dir.path + "/paired").find(key + " iPad ") == 0);
    MESSAGE("longest step of the main node " << steps.ms << " ms, while the list was held for " << SlowChange::kTakes.count() << " ms");
    CHECK(steps.ms < double(SlowChange::kTakes.count()) / 3);
}

TEST_CASE("pairing: over QUIC, a device that another program takes off the list loses its link within about a second") {
    Cluster cluster;
    Paired paired = cluster.list();
    quic_test::Machine main = Cluster::main(paired);
    quic_test::Machine device = Cluster::device("paired-a", paired.new_code(), main);
    quic_test::Forest forest{main, {&device}};
    quic_test::join(forest, device);
    Paired other = cluster.list();
    const auto began = std::chrono::steady_clock::now();
    REQUIRE(other.remove(device.stack->key()));
    const dv::net::LinkId link = dv::net::QuicStack::reach_link(device.stack->key(), false);
    CHECK(forest.until([&] { return !main.stack->link_stats(link); }));
    const double took = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began).count();
    MESSAGE("turned away after " << took << " ms");
    CHECK(took < 2000);
    CHECK(forest.until([&] { return device.network->not_paired(); }));
}

TEST_CASE("pairing: over QUIC, of two devices that show one code at once one gets in, and the code lets nobody in after that") {
    Cluster cluster;
    Paired paired = cluster.list();
    quic_test::Machine main = Cluster::main(paired);
    const std::string code = paired.new_code();
    quic_test::Machine a = Cluster::device("paired-a", code, main), b = Cluster::device("paired-b", code, main);
    quic_test::Forest forest{main, {&a, &b}};
    REQUIRE(forest.until([&] { return (a.sync->joined() && b.network->not_paired()) || (b.sync->joined() && a.network->not_paired()); }));
    CHECK(paired.list().size() == 1);
    const quic_test::Machine& in = a.sync->joined() ? a : b;
    const quic_test::Machine& out = a.sync->joined() ? b : a;
    CHECK(paired.has(in.stack->key()));
    CHECK_FALSE(known(forest, out));

    quic_test::Machine late = Cluster::device("paired-late", code, main);
    forest.machines.push_back(&late);
    CHECK(turned_away(forest, late));
    paired.new_code();
    CHECK(forest.until([&] { return late.stack->link_stats(dv::net::QuicStack::reach_link(main.stack->key(), true))->connections >= 3; }));
    CHECK_FALSE(late.sync->joined());
    CHECK(paired.list().size() == 1);
}

TEST_CASE("pairing: over QUIC, a code lets nobody in once fifteen minutes have passed") {
    Cluster cluster;
    Paired paired = cluster.list();
    quic_test::Machine main = Cluster::main(paired);
    const std::string code = paired.new_code();
    cluster.now = cluster.now.load() + std::chrono::minutes(15);
    quic_test::Machine device = Cluster::device("paired-a", code, main);
    quic_test::Forest forest{main, {&device}};
    CHECK(turned_away(forest, device));
    CHECK(paired.list().empty());
}

TEST_CASE("pairing: over QUIC, a paired device needs no code when the main node starts again, nor for another board of it") {
    Cluster cluster;
    std::string key;
    {
        Paired paired = cluster.list();
        quic_test::Machine main = Cluster::main(paired);
        quic_test::Machine device = Cluster::device("paired-a", paired.new_code(), main);
        quic_test::Forest forest{main, {&device}};
        quic_test::join(forest, device);
        key = main.stack->key();
    }
    Paired paired = cluster.list(), beside = cluster.list();
    quic_test::Machine again = Cluster::main(paired), other = Cluster::main(beside, 2);
    REQUIRE(again.stack->key() == key);
    for (quic_test::Machine* main : {&again, &other}) {
        quic_test::Machine device = Cluster::device("paired-a", {}, *main);
        quic_test::Forest forest{*main, {&device}};
        quic_test::join(forest, device);
        CHECK(device.sync->board() == (main == &again ? 1 : 2));
        CHECK_FALSE(device.network->not_paired());
    }
}

TEST_CASE("pairing: the link carries the address, the key and a code when there is one, and a node on every interface gives an address of this machine") {
    CHECK(link("192.168.1.5:7700", kKey) == "davinci://join?address=192.168.1.5:7700&key=" + kKey);
    CHECK(link("192.168.1.5:7700", kKey, kCode) == "davinci://join?address=192.168.1.5:7700&code=" + kCode + "&key=" + kKey);
    CHECK(reachable("127.0.0.1:7700") == "127.0.0.1:7700");
    const std::string address = reachable("0.0.0.0:7700");
    CHECK(address.substr(address.rfind(':')) == ":7700");
    CHECK(address.rfind("0.0.0.0", 0) == std::string::npos);
    CHECK(address.rfind("127.", 0) == std::string::npos);
}

TEST_CASE("pairing: the QR code is square, stands in a light margin and shows its three finder patterns") {
    const std::vector<std::vector<bool>> shown = modules(qr_code(link("192.168.1.5:7700", kKey, kCode)));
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

TEST_CASE("pairing: when the main node's address changes, the new one is shown and Bonjour answers with it; without an address there is neither") {
    ScratchDir dir;
    Paired paired(dir.path + "/paired");
    const auto w = test_world(dv::kNodeDevice, kTestReserve);
    dv::register_framework(*w);
    REQUIRE(w->create_with_id(dv::kMainMachine));
    const std::string first = "127.0.0.1:7700", second = reachable("0.0.0.0:7700"), host = "davinci-0123456789ab.local.";
    std::string at;
    std::vector<std::string> shown;
    Invitation invitation(*w, paired, kKey, dir.path + "/node.sock", [&] { return at; }, [&](const std::string& address) { shown.push_back(address); });
    // The machine's own addresses, as its network writes them when they change.
    const auto write = [&](const std::vector<std::string>& addresses) {
        dv::Addresses own;
        for (const std::string& address : addresses) own.list[own.count++] = dv::machines::parse(address).value();
        w->set(dv::kMainMachine, own);
        w->step();
        invitation.poll();
    };
    CHECK(shown == std::vector<std::string>{""});

    at = first;
    write({first});
    CHECK(shown.back() == first);
    CHECK(ask(invitation, Browser(first), MDNS_RECORDTYPE_A, host).address + ":7700" == first);

    at = second;
    write({second});
    CHECK(shown.back() == second);
    CHECK(ask(invitation, Browser(second), MDNS_RECORDTYPE_A, host).address + ":7700" == second);
    // Another interface comes up; iPads still reach the node where they did.
    write({second, "10.99.99.99:7700"});
    CHECK(shown.size() == 3);

    at.clear();
    write({});
    CHECK(shown.back().empty());
    CHECK(shown.size() == 4);
    CHECK(ask(invitation, Browser(second), MDNS_RECORDTYPE_A, host, std::chrono::seconds(1)).names.empty());
}

TEST_CASE("pairing: an address the user names is the link's, shown once, while Bonjour goes on giving the address this machine has") {
    ScratchDir dir;
    Paired paired(dir.path + "/paired");
    const auto w = test_world(dv::kNodeDevice, kTestReserve);
    dv::register_framework(*w);
    REQUIRE(w->create_with_id(dv::kMainMachine));
    const std::string named = "100.64.0.7:7700", first = "127.0.0.1:7700", second = reachable("0.0.0.0:7700"), host = "davinci-0123456789ab.local.";
    std::string at = first;
    std::vector<std::string> shown;
    Invitation invitation(*w, paired, kKey, dir.path + "/node.sock", [&] { return at; }, [&](const std::string& address) { shown.push_back(address); }, named);
    CHECK(ask(invitation, Browser(first), MDNS_RECORDTYPE_A, host).address + ":7700" == first);

    at = second;
    dv::Addresses own;
    own.list[own.count++] = dv::machines::parse(second).value();
    w->set(dv::kMainMachine, own);
    w->step();
    invitation.poll();
    CHECK(ask(invitation, Browser(second), MDNS_RECORDTYPE_A, host).address + ":7700" == second);
    CHECK(shown == std::vector<std::string>{named});

    // Whoever asks for a link gets that address too, and the code that waits.
    std::optional<std::string> given;
    std::thread asking([&] { given = ask_for_link(dir.path + "/node.sock"); });
    const auto until = std::chrono::steady_clock::now() + kAnswerWait;
    while (paired.code().empty() && std::chrono::steady_clock::now() < until) invitation.poll();
    asking.join();
    REQUIRE(given);
    CHECK(*given == link(named, kKey, paired.code()));
    CHECK_FALSE(ask_for_link(dir.path + "/nobody.sock"));
}
