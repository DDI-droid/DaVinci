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

#include "cluster.hpp"
#include "davinci/net/cluster.hpp"
#include "davinci/net/limits.hpp"
#include "davinci/net/quic/udp.hpp"
#include "davinci/net/wire.hpp"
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

// Processes of a main node that share a list, and a board of its own that devices dial.
struct Cluster {
    ScratchDir dir;
    std::atomic<Paired::Clock::time_point> now{Paired::Clock::now()};

    Paired list() {
        return Paired(dir.path + "/paired", [this] { return now.load(); });
    }
    static quic_test::Machine main(Paired& paired) {
        dv::net::NetworkConfig network;
        network.main = true;
        network.paired = &paired;
        quic_test::Start start;
        start.tune = [&paired](dv::net::QuicConfig& config) { config.accept_peer = dv::net::Network::peer_hook(paired); };
        return quic_test::start("paired-main", network, std::move(start));
    }
};

dv::net::QuicIdentity identity_of(const std::string& name) {
    const quic_test::Identity identity = quic_test::make_identity(name);
    return {identity.certificate, identity.key};
}

// The node process on the network, which answers each ask with an empty list unless it is to stay silent, and the devices that dial it.
struct Front {
    explicit Front(Paired& paired, bool answers = true, const std::string& listen = "127.0.0.1:0")
        : cluster(identity_of("paired-main"), {listen}, paired, [this, answers](dv::net::LinkId from, const dv::net::Ask& ask) {
              asked.push_back(ask);
              if (answers) cluster.answer(from, {.number = ask.number});
          }) {}
    // A device that shows this code, if any, and asks for the list.
    std::unique_ptr<dv::net::ClusterLink> device(const std::string& name, const std::string& code = {}) {
        auto link = std::make_unique<dv::net::ClusterLink>(identity_of(name), dv::MachineKind::IPad, address(), code);
        link->list();
        return link;
    }
    std::string address() const { return cluster.stack().local_addresses().front() + "#" + cluster.stack().key(); }
    template <class Done> bool until(Done&& done) {
        return quic_test::wait_until(
            [&] {
                cluster.poll();
                return done();
            },
            quic_test::kJoinMs);
    }
    // Whether the device gets its answer before it is turned away.
    bool lets_in(dv::net::ClusterLink& device) {
        bool in = false;
        CHECK(until([&] { return (in = device.poll().has_value()) || device.not_paired(); }));
        return in;
    }

    std::vector<dv::net::Ask> asked;
    dv::node_process::Cluster cluster;
};

} // namespace

TEST_CASE("pairing: a code is sixteen random bytes, good for one device and for fifteen minutes; a new one takes its place") {
    Cluster cluster;
    Paired paired = cluster.list();
    CHECK(paired.code().empty());
    CHECK_FALSE(paired.expects_one());
    CHECK_FALSE(paired.pair(kKey, dv::MachineKind::IPad, dv::net::PairingCode{}));

    const std::string first = paired.new_code(), second = paired.new_code();
    CHECK(first.size() == 32);
    CHECK(second != first);
    CHECK(paired.code() == second);
    CHECK_FALSE(paired.pair(kKey, dv::MachineKind::IPad, bytes_of_code(first)));
    cluster.now = cluster.now.load() + std::chrono::minutes(15);
    CHECK(paired.code().empty());
    CHECK_FALSE(paired.expects_one());
    CHECK_FALSE(paired.pair(kKey, dv::MachineKind::IPad, bytes_of_code(second)));
    CHECK(paired.list().empty());

    const std::string third = paired.new_code();
    cluster.now = cluster.now.load() + std::chrono::minutes(15) - std::chrono::seconds(1);
    CHECK(paired.pair(kKey, dv::MachineKind::IPad, bytes_of_code(third)));
    CHECK(paired.has(kKey));
    CHECK(paired.code().empty());
    CHECK_FALSE(paired.pair(std::string(64, 'a'), dv::MachineKind::IPad, bytes_of_code(third)));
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

    REQUIRE(paired.pair(kKey, dv::MachineKind::IPad, bytes_of_code(paired.new_code())));
    cluster.now = cluster.now.load() + std::chrono::minutes(15);
    CHECK(second_later().empty());
}

TEST_CASE("pairing: the list is a file with a device a line: its key, its kind and the day; it never holds a code, and what one program changes counts for another once that reads it again") {
    Cluster cluster;
    Paired paired = cluster.list(), other = cluster.list();
    const std::string code = paired.new_code(), node = std::string(64, 'b');
    REQUIRE(paired.pair(kKey, dv::MachineKind::IPad, bytes_of_code(code)));
    // It answers from memory, as handshakes wait for the answer.
    CHECK_FALSE(other.has(kKey));
    CHECK(other.read_now());
    CHECK(other.has(kKey));
    REQUIRE(other.pair(node, dv::MachineKind::Node, bytes_of_code(other.new_code())));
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

TEST_CASE("pairing: a device that pairs again keeps one line in the list, also when another main node with the same key paired it a moment ago") {
    Cluster cluster;
    Paired paired = cluster.list(), other = cluster.list();
    REQUIRE(paired.pair(kKey, dv::MachineKind::Node, bytes_of_code(paired.new_code())));
    REQUIRE(other.pair(kKey, dv::MachineKind::IPad, bytes_of_code(other.new_code())));
    REQUIRE(other.list().size() == 1);
    CHECK(text_in(cluster.dir.path + "/paired") == kKey + " iPad " + other.list().front().since + "\n");
}

TEST_CASE("pairing: while the list cannot be read whole, the devices known from it stay paired and nothing is written over it") {
    Cluster cluster;
    Paired paired = cluster.list();
    REQUIRE(paired.pair(kKey, dv::MachineKind::IPad, bytes_of_code(paired.new_code())));
    const std::string file = cluster.dir.path + "/paired", whole = text_in(file), torn = whole + std::string(20, 'c') + "\n", node = std::string(64, 'b');
    std::ofstream(file) << torn;
    CHECK_FALSE(paired.read_now());
    CHECK(paired.has(kKey));
    const std::string code = paired.new_code();
    CHECK_FALSE(paired.pair(node, dv::MachineKind::Node, bytes_of_code(code)));
    CHECK_FALSE(paired.remove(kKey));
    CHECK(paired.has(kKey));
    CHECK(text_in(file) == torn);

    std::ofstream(file) << whole;
    CHECK(paired.read_now());
    CHECK(paired.pair(node, dv::MachineKind::Node, bytes_of_code(code)));
    CHECK(paired.list().size() == 2);
}

TEST_CASE("pairing: over QUIC, a device whose key cannot be saved is turned away, and the code goes on waiting") {
    Cluster cluster;
    Paired paired = cluster.list();
    Front front(paired);
    const std::string code = paired.new_code();
    // A folder stands where the new list goes.
    std::filesystem::create_directories(cluster.dir.path + "/paired.new/taken");
    CHECK_FALSE(front.lets_in(*front.device("paired-a", code)));
    CHECK(paired.list().empty());
    CHECK(paired.code() == code);
    std::filesystem::remove_all(cluster.dir.path + "/paired.new");
    CHECK(front.lets_in(*front.device("paired-a", code)));
}

TEST_CASE("pairing: over QUIC, a record whose header claims more than any memory costs the node process nothing: it turns the device away, and the right device still gets in") {
    Cluster cluster;
    Paired paired = cluster.list();
    Front front(paired);
    const std::string code = paired.new_code();
    constexpr dv::net::LinkId kLink = 1;
    dv::net::QuicConfig config = quic_test::make_config(quic_test::make_identity("paired-raw"));
    config.limits = dv::net::default_limits();
    dv::net::QuicStack stack(std::move(config));
    const std::vector<std::byte> endpoint = quic_test::bytes_of(front.address());
    REQUIRE(stack.apply(dv::net::LinkIntent{dv::net::LinkIntentKind::Open, kLink, std::span<const std::byte>(endpoint)}) == dv::net::IntentResult::Accepted);
    quic_test::Side side(stack, kLink);
    const auto until = [&](const auto& done) {
        return front.until([&] {
            side.pump();
            return done();
        });
    };
    REQUIRE(until([&] { return side.ups >= 1; }));
    const dv::net::Record huge = quic_test::data_record(1, 1, dv::net::wire::kMaxVarint);
    REQUIRE(stack.send(kLink, std::span<const dv::net::Record>(&huge, 1)).accepted_records == 1);
    CHECK(until([&] { return side.last_error == dv::net::LinkError::KeyProofFailed; }));
    CHECK(paired.code() == code);
    CHECK(front.lets_in(*front.device("paired-a", code)));
}

TEST_CASE("pairing: over QUIC, a device with the code gets in and the code is spent; it needs none after that, not when the node process starts again either") {
    Cluster cluster;
    std::string key;
    {
        Paired paired = cluster.list();
        Front front(paired);
        const std::string code = paired.new_code();
        const auto device = front.device("paired-a", code);
        CHECK(front.lets_in(*device));
        REQUIRE(paired.list().size() == 1);
        // It counts once it is on disk.
        CHECK(text_in(cluster.dir.path + "/paired").find(paired.list().front().key + " iPad ") == 0);
        CHECK(paired.code().empty());
        key = front.cluster.stack().key();
        CHECK_FALSE(front.lets_in(*front.device("paired-b", code)));
        CHECK(front.lets_in(*front.device("paired-a")));
    }
    Paired paired = cluster.list();
    Front again(paired);
    REQUIRE(again.cluster.stack().key() == key);
    CHECK(again.lets_in(*again.device("paired-a")));
}

TEST_CASE("pairing: over QUIC, a device with a wrong code or none is told that it isn't paired and nothing it asks is heard; the code goes on waiting") {
    Cluster cluster;
    Paired paired = cluster.list();
    Front front(paired);
    CHECK_FALSE(front.lets_in(*front.device("paired-a", kCode)));
    const std::string code = paired.new_code();
    CHECK_FALSE(front.lets_in(*front.device("paired-a", kCode)));
    CHECK_FALSE(front.lets_in(*front.device("paired-a")));
    CHECK(front.asked.empty());
    CHECK(paired.list().empty());
    CHECK(paired.code() == code);
    CHECK(front.lets_in(*front.device("paired-a", code)));
}

TEST_CASE("pairing: over QUIC, of two devices that show one code at once one gets in, and the code lets nobody in after that") {
    Cluster cluster;
    Paired paired = cluster.list();
    Front front(paired);
    const std::string code = paired.new_code();
    const auto a = front.device("paired-a", code), b = front.device("paired-b", code);
    bool a_in = false, b_in = false;
    REQUIRE(front.until([&] {
        a_in |= a->poll().has_value();
        b_in |= b->poll().has_value();
        return (a_in && b->not_paired()) || (b_in && a->not_paired());
    }));
    CHECK(a_in != b_in);
    CHECK(paired.list().size() == 1);
    paired.new_code();
    CHECK_FALSE(front.lets_in(*front.device("paired-late", code)));
    CHECK(paired.list().size() == 1);
}

TEST_CASE("pairing: over QUIC, a code lets nobody in once fifteen minutes have passed") {
    Cluster cluster;
    Paired paired = cluster.list();
    Front front(paired);
    const std::string code = paired.new_code();
    cluster.now = cluster.now.load() + std::chrono::minutes(15);
    CHECK_FALSE(front.lets_in(*front.device("paired-a", code)));
    CHECK(paired.list().empty());
}

TEST_CASE("pairing: over QUIC, a device that another program takes off the list loses its connection to the node process, also while a code waits for another device; with a code it gets in again") {
    Cluster cluster;
    Paired paired = cluster.list();
    Front front(paired);
    auto device = front.device("paired-a", paired.new_code());
    REQUIRE(front.lets_in(*device));
    paired.new_code();
    Paired other = cluster.list();
    REQUIRE(other.remove(paired.list().front().key));
    CHECK(paired.read_now());
    CHECK(front.until([&] {
        device->poll();
        return device->not_paired();
    }));
    device.reset();
    CHECK(front.lets_in(*front.device("paired-a", paired.new_code())));
}

TEST_CASE("pairing: over QUIC, no step of a board waits while the list is read again, and a device paired a moment ago gets in") {
    Cluster cluster;
    Paired paired = cluster.list(), node_process = cluster.list();
    quic_test::Machine main = Cluster::main(paired);
    quic_test::Machine device = quic_test::joining("paired-a", dv::MachineKind::IPad, main);
    REQUIRE(node_process.pair(device.stack->key(), dv::MachineKind::IPad, bytes_of_code(node_process.new_code())));
    quic_test::Forest forest{main, {&device}};
    quic_test::join(forest, device);

    Longest steps;
    const SlowChange change(cluster.dir.path);
    while (change.goes_on()) steps.of([&] { main.world->step(); });
    MESSAGE("longest step of the main node " << steps.ms << " ms, while the list was held for " << SlowChange::kTakes.count() << " ms");
    CHECK(steps.ms < double(SlowChange::kTakes.count()) / 3);
}

TEST_CASE("pairing: over QUIC, a device that another program takes off the list loses its link to a board within about a second") {
    Cluster cluster;
    Paired paired = cluster.list();
    quic_test::Machine main = Cluster::main(paired);
    quic_test::Machine device = quic_test::joining("paired-a", dv::MachineKind::IPad, main);
    REQUIRE(paired.pair(device.stack->key(), dv::MachineKind::IPad, bytes_of_code(paired.new_code())));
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

TEST_CASE("cluster link: an ask that was on its way when the iPad went away is answered once it is back") {
    Cluster cluster;
    Paired paired = cluster.list();
    Front front(paired);
    const auto device = front.device("paired-a", paired.new_code());
    REQUIRE(front.lets_in(*device));
    const std::uint32_t ask = device->list();
    CHECK_FALSE(device->poll());
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    device->pause();
    CHECK(front.asked.back().number != ask);
    device->unpause();
    std::optional<dv::net::Answer> answer;
    CHECK(front.until([&] { return (answer = device->poll()).has_value(); }));
    REQUIRE(answer);
    CHECK(answer->number == ask);
}

TEST_CASE("cluster link: what the node process heard but didn't answer is asked again once that has started again, also at another address") {
    Cluster cluster;
    Paired paired = cluster.list();
    auto silent = std::make_unique<Front>(paired, false);
    const auto device = silent->device("paired-a", paired.new_code());
    REQUIRE(silent->until([&] { return !device->poll() && silent->asked.size() == 2; }));
    const std::uint32_t ask = silent->asked.back().number;
    silent.reset();
    Front again(paired);
    device->set_address(again.address().substr(0, again.address().find('#')));
    std::optional<dv::net::Answer> answer;
    CHECK(again.until([&] {
        answer = device->poll();
        return answer && answer->number == ask;
    }));
    CHECK(device->board_endpoint({.port = 7}) == "127.0.0.1:7#" + again.cluster.stack().key());
}

TEST_CASE("cluster link: where the cluster says it is dialed, asked or not, is where it is dialed from then on, at home first, and what is kept with the pairing") {
    Cluster cluster;
    Paired paired = cluster.list();
    auto front = std::make_unique<Front>(paired);
    const auto device = front->device("paired-a", paired.new_code());
    REQUIRE(front->lets_in(*device));
    const std::string key = "#" + front->cluster.stack().key(), home = front->cluster.stack().local_addresses().front(), outside = "203.0.113.7:7702";
    CHECK(device->cluster() == home + key);

    front->cluster.tell({.cluster = {"127.0.0.1:9", home}, .cluster_outside = outside});
    std::optional<dv::net::Answer> news;
    REQUIRE(front->until([&] { return (news = device->poll()).has_value(); }));
    CHECK(news->number == 0);
    CHECK(device->cluster() == "127.0.0.1:9," + home + "," + outside + key);

    // With that alone it finds the cluster again.
    dv::net::ClusterLink kept(identity_of("paired-a"), dv::MachineKind::IPad, device->cluster());
    device->pause();
    kept.list();
    CHECK(front->lets_in(kept));
    CHECK(kept.cluster() == device->cluster());

    // One that has just started doesn't know yet where its router lets it be reached.
    front->cluster.tell({.cluster = {home}});
    REQUIRE(front->until([&] { return (news = kept.poll()) && news->number == 0; }));
    CHECK(kept.cluster() == home + "," + outside + key);
}

TEST_CASE("cluster link: a board is dialed where the cluster was reached and then from outside, and by an iPad that is outside only there") {
    Cluster cluster;
    Paired paired = cluster.list();
    Front front(paired);
    const auto device = front.device("paired-a", paired.new_code());
    REQUIRE(front.lets_in(*device));
    const std::string key = "#" + front.cluster.stack().key(), outside = "203.0.113.7", here = "127.0.0.1";
    CHECK(device->board_endpoint({.port = 7, .cluster_outside = outside + ":6"}) == here + ":7" + key);
    CHECK(device->board_endpoint({.port = 7, .outside = outside + ":8", .cluster_outside = outside + ":6"}) == here + ":7," + outside + ":8" + key);
    CHECK(device->board_endpoint({.port = 7, .outside = here + ":8", .cluster_outside = here + ":6"}) == here + ":8" + key);
    // Another program may have the board's number on the router, so it waits for the answer that says which is the board's.
    CHECK(device->board_endpoint({.port = 7, .cluster_outside = here + ":6"}).empty());
}

TEST_CASE("cluster link: an ask whose answer says that more follows goes again when the cluster is reached anew, until its last answer") {
    Cluster cluster;
    Paired paired = cluster.list();
    Front front(paired, false);
    const auto device = front.device("paired-a", paired.new_code());
    REQUIRE(front.until([&] { return !device->poll() && front.asked.size() == 2; }));
    const std::uint32_t ask = device->open(5);
    const auto asked = [&] { return std::count_if(front.asked.begin(), front.asked.end(), [&](const dv::net::Ask& a) { return a.number == ask; }); };
    const auto answer = [&](dv::net::Answer with) {
        with.number = ask;
        front.cluster.tell(with);
        std::optional<dv::net::Answer> got;
        CHECK(front.until([&] { return (got = device->poll()).has_value(); }));
        return got.value_or(dv::net::Answer{});
    };
    REQUIRE(front.until([&] { return !device->poll() && asked() == 1; }));
    const dv::net::Answer first = answer({.board = 5, .port = 7, .more = true});
    CHECK(first.port == 7);
    CHECK(first.more);
    device->pause();
    device->unpause();
    CHECK(front.until([&] { return !device->poll() && asked() == 2; }));
    CHECK(answer({.board = 5, .port = 7, .outside = "203.0.113.7:8"}).outside == "203.0.113.7:8");
    device->pause();
    device->unpause();
    const std::uint32_t last = device->list();
    CHECK(front.until([&] { return !device->poll() && front.asked.back().number == last; }));
    CHECK(asked() == 2);
}

TEST_CASE("cluster link: with an address where nothing answers it still finds the node process where it was before") {
    Cluster cluster;
    Paired paired = cluster.list();
    auto front = std::make_unique<Front>(paired);
    const auto device = front->device("paired-a", paired.new_code());
    REQUIRE(front->lets_in(*device));
    const std::string reached = front->cluster.stack().local_addresses().front();
    device->set_address("127.0.0.1:9");
    front.reset();
    // Until then it dials where it last heard the node process.
    REQUIRE(quic_test::wait_until(
        [&] {
            device->poll();
            return !device->problem().empty();
        },
        quic_test::kJoinMs));
    CHECK_FALSE(device->heard());
    Front again(paired, true, reached);
    REQUIRE_MESSAGE(again.cluster.stack().error().empty(), again.cluster.stack().error());
    const std::uint32_t ask = device->list();
    std::optional<dv::net::Answer> answer;
    CHECK(again.until([&] {
        answer = device->poll();
        return answer && answer->number == ask;
    }));
}

TEST_CASE("cluster link: a message that goes on past the size it named is refused, and takes no memory past that") {
    // Hands out the same bytes of one message again and again.
    struct Endless final : dv::net::Stack {
        dv::net::IntentResult apply(const dv::net::LinkIntent&) override { return dv::net::IntentResult::Accepted; }
        std::size_t poll_status(std::span<dv::net::LinkStatus>) override { return 0; }
        dv::net::SendResult send(dv::net::LinkId, std::span<const dv::net::Record>) override { return {}; }
        dv::net::ReceiveResult receive(dv::net::LinkId, std::span<dv::net::RecordFragment> into) override {
            dv::net::ReceiveResult result;
            for (; result.fragments < into.size() && sent < 1000; ++result.fragments, ++sent) {
                dv::net::RecordFragment& fragment = into[result.fragments] = {};
                fragment.traffic = dv::net::TrafficKind::Event;
                fragment.record_offset = 1;
                fragment.record_size = 100;
                fragment.payload = payload;
            }
            return result;
        }
        const std::shared_ptr<const std::vector<std::byte>> bytes = std::make_shared<const std::vector<std::byte>>(60);
        const dv::net::BufferHandle payload = std::make_shared<const dv::net::Buffer>(bytes, std::span<const std::byte>(*bytes));
        int sent = 0;
    } stack;
    dv::net::MessageReader reader;
    CHECK_FALSE(reader.read(stack, 1, [](std::span<const std::byte>) { FAIL("it isn't a whole message"); }));
    CHECK(stack.sent < 1000);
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
    const std::string first = "127.0.0.1:7700", second = reachable("0.0.0.0:7700"), host = "davinci-0123456789ab.local.";
    std::string at;
    std::vector<std::string> shown;
    Invitation invitation(paired, kKey, dir.path + "/node.sock", [&] { return at; }, [&](const std::string& address) { shown.push_back(address); });
    CHECK(shown == std::vector<std::string>{""});

    at = first;
    invitation.look();
    CHECK(shown.back() == first);
    CHECK(ask(invitation, Browser(first), MDNS_RECORDTYPE_A, host).address + ":7700" == first);

    at = second;
    invitation.look();
    CHECK(shown.back() == second);
    CHECK(ask(invitation, Browser(second), MDNS_RECORDTYPE_A, host).address + ":7700" == second);
    invitation.look();
    CHECK(shown.size() == 3);

    at.clear();
    invitation.look();
    CHECK(shown.back().empty());
    CHECK(shown.size() == 4);
    CHECK(ask(invitation, Browser(second), MDNS_RECORDTYPE_A, host, std::chrono::seconds(1)).names.empty());
}

TEST_CASE("pairing: an address the user names is the link's, shown once, while Bonjour goes on giving the address this machine has") {
    ScratchDir dir;
    Paired paired(dir.path + "/paired");
    const std::string named = "100.64.0.7:7700", first = "127.0.0.1:7700", second = reachable("0.0.0.0:7700"), host = "davinci-0123456789ab.local.";
    std::string at = first;
    std::vector<std::string> shown;
    Invitation invitation(paired, kKey, dir.path + "/node.sock", [&] { return at; }, [&](const std::string& address) { shown.push_back(address); }, named);
    CHECK(ask(invitation, Browser(first), MDNS_RECORDTYPE_A, host).address + ":7700" == first);

    at = second;
    invitation.look();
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
