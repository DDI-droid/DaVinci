// An iPad that is paired at home reaches its cluster and its boards from outside, through a real router between two networks (router.sh).
#include <arpa/inet.h>
#include <dlfcn.h>
#include <doctest/doctest.h>
#include <fcntl.h>
#include <netdb.h>
#include <sched.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "davinci/lib/machines.hpp"
#include "davinci/net/limits.hpp"
#include "node_support.hpp"
#include "pad.hpp"

using namespace node_run;
using namespace std::chrono_literals;

namespace {

// The iPad is on a network with IPv6 only.
std::atomic<bool> only_ipv6 = false;

// An IPv4 address as such a network names it, and any other host as it is.
std::string translated(const char* host) {
    in6_addr named{};
    if (!host || ::inet_pton(AF_INET, host, &named.s6_addr[12]) != 1) return host ? host : "";
    named.s6_addr[1] = 0x64;
    named.s6_addr[2] = 0xff;
    named.s6_addr[3] = 0x9b;
    char text[INET6_ADDRSTRLEN];
    return ::inet_ntop(AF_INET6, &named, text, sizeof(text));
}

} // namespace

// On such a network Apple's resolver names the IPv6 address that leads to an IPv4 one, which glibc's never does.
extern "C" int getaddrinfo(const char* host, const char* service, const addrinfo* hints, addrinfo** found) {
    static const auto system = reinterpret_cast<decltype(&::getaddrinfo)>(::dlsym(RTLD_NEXT, "getaddrinfo"));
    return system(only_ipv6 ? translated(host).c_str() : host, service, hints, found);
}

namespace {

using Clock = std::chrono::steady_clock;

// Each needs root, for its networks, and the program miniupnpd.
const auto kNeedsRouter = doctest::skip(std::getenv("DV_FAR_ROUTER") == nullptr);

constexpr const char *kPad = "n7-app-pad", *kStranger = "far-stranger";
// Where the main node is at home, over IPv6 too, and where the router has it outside.
const std::string kInside = "10.7.0.2:", kInside6 = "[2001:db8:7::2]:", kOutside = "11.7.0.1:";

double ms_since(Clock::time_point then) { return std::chrono::duration<double, std::milli>(Clock::now() - then).count(); }

void enter(const std::string& network) {
    const int fd = ::open(network.c_str(), O_RDONLY | O_CLOEXEC);
    REQUIRE(fd >= 0);
    REQUIRE(::setns(fd, CLONE_NEWNET) == 0);
    ::close(fd);
}

// What starts from now on is there: "node" on the main node's machine, "home" on another in that home, "away" outside.
void go(const std::string& place) { enter("/run/netns/far-" + place); }

Run router(const std::string& command, const std::string& options = {}) { return run(options + " bash " + DV_TESTS_DIR + "/agent/router.sh " + command + " 2>&1"); }

// How often anything in the home has asked the router for a port, at 5351, or looked for one that speaks UPnP, at 1900.
int asked_at(const std::string& port) {
    const Run rules = run("ip netns exec far-router nft list chain inet filter arriving 2>&1");
    const std::string count = "dport " + port + " counter packets ";
    const std::size_t at = rules.output.find(count);
    REQUIRE_MESSAGE(at != std::string::npos, rules.output);
    return std::stoi(rules.output.substr(at + count.size()));
}

// A home with a router, and the main node in it.
struct Home {
    ScratchDir dir;
    Variable data{"XDG_DATA_HOME", dir.path + "/data"};
    std::string log = dir.path + "/node.log";
    std::optional<Node> node;

    explicit Home(const std::string& options = {}) {
        const Run up = router("up", options);
        REQUIRE_MESSAGE(up.code == 0, up.output);
    }
    ~Home() {
        node.reset();
        router("down");
        enter("/proc/1/ns/net");
        only_ipv6 = false;
    }
    void start(const std::vector<std::string>& more = {}) {
        std::vector<std::string> options = {"--all-interfaces", "--port", "7700"};
        options.insert(options.end(), more.begin(), more.end());
        go("node");
        node.emplace("", log, kCompileMs, options);
    }
    // Whether its log says that it is reached here from outside.
    bool says_outside(const std::string& at) const {
        return within(20s, [&] { return text_of(log).find("from outside this home, paired iPads reach this main node at " + at + "\n") != std::string::npos; });
    }
    // An iPad in the home that has just scanned the code.
    Asking pair() const {
        go("home");
        return Asking(pairing_in(log), kPad);
    }
};

// Whether the cluster tells the iPad where it is reached from outside.
bool knows_outside(Asking& cluster) {
    return within(20s, [&] {
        cluster.link.poll();
        return cluster.link.cluster().find(kOutside) != std::string::npos;
    });
}

// The app with one board open: it dials where the first answer says that names an address it can use, and where a later one says too.
struct OpenBoard {
    Asking& cluster;
    std::uint64_t board;
    Clock::time_point asked = Clock::now();
    std::string endpoint = cluster.open(board);
    quic_test::Machine pad = as_the_app(kPad, endpoint);

    static quic_test::Machine as_the_app(const std::string& name, const std::string& endpoint) {
        quic_test::Start start;
        start.tune = [](dv::net::QuicConfig& config) {
            quic_test::as_shipped(config);
            config.limits = dv::net::default_limits();
            config.listen.clear();
        };
        return quic_test::joining(name, dv::MachineKind::IPad, endpoint, std::move(start));
    }
    template <class Predicate> bool until(Predicate&& done) {
        return quic_test::wait_until(
            [&] {
                while (const auto answer = cluster.link.poll())
                    if (answer->board == board && answer->port) pad.network->set_main_endpoint(cluster.link.board_endpoint(*answer));
                pad.world->step();
                return done();
            },
            quic_test::kJoinMs);
    }
    bool joined() {
        return until([&] { return pad.sync->joined(); });
    }
    dv::net::QuicLinkStats stats() const { return pad.stack->link_stats(pad.network->main_link()).value_or(dv::net::QuicLinkStats{}); }
    bool up() const { return quic_test::up(*pad.world, pad.network->machine(), dv::kMainMachine); }
    // Where the board's own tree says that it is reached, in the order they are dialed.
    std::vector<std::string> named() const {
        const dv::Id end = dv::machines::end_to(*pad.world, pad.network->machine(), dv::kMainMachine);
        const auto* to_board = end ? pad.world->get<dv::Connection>(end) : nullptr;
        return to_board ? dv::machines::endpoints(*to_board) : std::vector<std::string>{};
    }
    bool knows(const std::string& host) const {
        const std::vector<std::string> all = named();
        return std::any_of(all.begin(), all.end(), [&](const std::string& endpoint) { return endpoint.starts_with(host); });
    }
};

// The iPad's app is put away in one place and opened again in another.
void carry(const std::string& place, Asking& cluster, OpenBoard* open = nullptr) {
    cluster.link.pause();
    if (open) open->pad.stack->pause();
    go(place);
    cluster.link.unpause();
    if (open) open->pad.stack->unpause();
}

// Whether the board that was open is connected anew.
bool comes_back(OpenBoard& open, std::uint64_t connections) {
    return open.until([&] { return open.stats().connections > connections && open.up(); });
}

// Another machine of the home, to which the router sends this port already.
std::unique_ptr<dv::net::QuicStack> neighbour(const std::string& port, std::uint32_t lease_seconds = 600) {
    go("home");
    dv::net::QuicConfig config = quic_test::make_config(quic_test::make_identity("far-neighbour"), {"0.0.0.0:" + port});
    config.port_mapping.enabled = true;
    config.port_mapping.lifetime_seconds = lease_seconds;
    auto stack = std::make_unique<dv::net::QuicStack>(std::move(config));
    REQUIRE(quic_test::wait_until([&] { return stack->external_address().has_value(); }, quic_test::kJoinMs));
    CHECK(*stack->external_address() == kOutside + port);
    return stack;
}

} // namespace

TEST_CASE("far reach: an iPad that was paired at home finds its cluster from outside, and opens a board there and then a second one" * kNeedsRouter) {
    Home home;
    home.start();
    Asking cluster = home.pair();
    const std::uint64_t first = cluster.make("First"), second = cluster.make("Second");
    REQUIRE_MESSAGE(knows_outside(cluster), text_of(home.log));
    CHECK(asked_at("5351") > 0);
    CHECK(home.says_outside(kOutside + "7700 and " + kInside6 + "7700"));
    CHECK(cluster.link.cluster().starts_with(kInside));

    carry("away", cluster);
    const auto opened = Clock::now();
    REQUIRE(cluster.boards().size() == 2);
    const double found = ms_since(opened);
    MESSAGE("with the address at home dead, the cluster answered " << found << " ms after the app opened outside");
    CHECK(found < 500);

    OpenBoard one{cluster, first};
    REQUIRE_MESSAGE(one.joined(), one.endpoint << ": " << text_of(home.log));
    MESSAGE("joined at " << one.stats().peer_path << " " << ms_since(one.asked) << " ms after it was asked for");
    OpenBoard two{cluster, second};
    REQUIRE_MESSAGE(two.joined(), two.endpoint << ": " << text_of(home.log));
    CHECK(one.stats().peer_path.starts_with(kOutside));
    CHECK(two.stats().peer_path.starts_with(kOutside));
    CHECK(one.stats().peer_path != two.stats().peer_path);
    CHECK(one.until([&] { return one.up(); }));
    CHECK(one.stats().connections == 1);
}

TEST_CASE("far reach: where another machine of the home has the ports on the router already, the iPad comes in at those the router gave instead" * kNeedsRouter) {
    Home home;
    // Its container networks have more addresses than a machine names on the board.
    REQUIRE(run("for i in 1 2 3 4 5 6 7 8 9; do ip -n far-node addr add 10.8.$i.1/24 dev net || exit 1; done").code == 0);
    const auto a = neighbour("7700"), b = neighbour("7701");
    home.start();
    Asking cluster = home.pair();
    const std::uint64_t first = cluster.make("First"), second = cluster.make("Second");
    REQUIRE_MESSAGE(knows_outside(cluster), text_of(home.log));
    CHECK(cluster.link.cluster().find(kOutside + "7700") == std::string::npos);
    OpenBoard one{cluster, first};
    REQUIRE(one.joined());
    CHECK(one.stats().peer_path == kInside + "7701");
    REQUIRE(one.until([&] { return one.knows(kOutside); }));

    const std::uint64_t connections = one.stats().connections;
    carry("away", cluster, &one);
    REQUIRE_MESSAGE(comes_back(one, connections), one.stats().last_failure);
    const std::string path = one.stats().peer_path;
    CHECK(path.starts_with(kOutside));
    CHECK(path != kOutside + "7701");

    // Told where the board is from here, it keeps the connection it has there.
    REQUIRE(one.pad.network->open_board_at(cluster.open(first)));
    const auto told = Clock::now();
    one.until([&] { return ms_since(told) > 500; });
    CHECK(one.up());
    CHECK(one.stats().connections == connections + 1);

    // One that has to be started listens before the router has given it a port.
    OpenBoard two{cluster, second};
    REQUIRE_MESSAGE(two.joined(), two.endpoint << ": " << text_of(home.log));
    MESSAGE("joined at " << two.stats().peer_path << " " << ms_since(two.asked) << " ms after it was asked for");
    CHECK(two.stats().peer_path.starts_with(kOutside));

    // Started again while the iPad is away, the main node answers before its router does.
    const std::string known = cluster.link.cluster();
    REQUIRE(router("silence").code == 0);
    home.node->stop();
    home.start();
    REQUIRE(cluster.boards().size() == 2);
    CHECK(cluster.link.cluster() == known);
}

TEST_CASE("far reach: an iPad that was outside reaches its cluster and its board inside again once it is home, though the router turns its traffic round" * kNeedsRouter) {
    Home home;
    home.start();
    Asking cluster = home.pair();
    const std::uint64_t first = cluster.make("First");
    REQUIRE_MESSAGE(knows_outside(cluster), text_of(home.log));
    {
        const Pairing found = found_in(home.log);
        Asking stranger({kOutside + "7700", found.key, {}}, kStranger);
        stranger.boards();
        REQUIRE_MESSAGE(stranger.link.not_paired(), "the router doesn't turn the home's traffic round");
    }

    carry("away", cluster);
    OpenBoard one{cluster, first};
    REQUIRE(one.joined());
    REQUIRE(one.stats().peer_path.starts_with(kOutside));
    // The step after the one that brings the address at home gives it to the connection.
    REQUIRE(one.until([&, steps = 0]() mutable { return one.knows(kInside) && ++steps > 1; }));

    const std::uint64_t connections = one.stats().connections;
    carry("home", cluster, &one);
    REQUIRE(comes_back(one, connections));
    CHECK_MESSAGE(one.stats().peer_path == kInside + "7701", one.stats().path_history);
    CHECK(cluster.open(first).starts_with(kInside + "7701"));
}

TEST_CASE("far reach: a router that speaks only UPnP lets the iPad in too, and a board that has to be started doesn't look for that router again" * kNeedsRouter) {
    Home home("PCP=no");
    home.start();
    Asking cluster = home.pair();
    const std::uint64_t first = cluster.make("First");
    REQUIRE_MESSAGE(knows_outside(cluster), text_of(home.log));
    carry("away", cluster);
    OpenBoard one{cluster, first};
    REQUIRE_MESSAGE(one.joined(), one.endpoint << ": " << text_of(home.log));
    const double took = ms_since(one.asked);
    MESSAGE("joined " << took << " ms after it was asked for");
    CHECK(took < 1500);
}

TEST_CASE("far reach: an iPad that leaves the house with the app open goes on from outside at once, and inside when it is back, though the router answers first" * kNeedsRouter) {
    Home home;
    home.start();
    Asking cluster = home.pair();
    OpenBoard one{cluster, cluster.make("First")};
    REQUIRE(one.joined());
    REQUIRE_MESSAGE(knows_outside(cluster), text_of(home.log));
    REQUIRE(one.until([&] { return one.knows(kOutside); }));
    const Run detour = router("detour");
    REQUIRE_MESSAGE(detour.code == 0, detour.output);
    for (const bool outside : {true, false}) {
        const std::string way = outside ? "leave" : "return";
        CAPTURE(way);
        const Clock::time_point went = Clock::now();
        REQUIRE(router(way).code == 0);
        CHECK(one.until([&] { return one.up() && one.stats().peer_path.starts_with(kOutside) == outside; }));
        const double took = ms_since(went);
        MESSAGE(way << ": the board goes on at " << one.stats().peer_path << " " << took << " ms later: " << one.stats().path_history);
        CHECK(took < 3000);
        CHECK(cluster.boards().size() == 1);
    }
}

TEST_CASE("far reach: a main node whose first card leads to another node only names its address in the home first, so an iPad that comes home is inside again" * kNeedsRouter) {
    Home home("CABLE=yes");
    home.start();
    Asking cluster = home.pair();
    OpenBoard one{cluster, cluster.make("First")};
    REQUIRE(one.joined());
    REQUIRE_MESSAGE(knows_outside(cluster), text_of(home.log));
    REQUIRE(one.until([&] { return one.knows(kOutside); }));
    REQUIRE(one.knows("10.9.0.1:"));
    const std::vector<std::string> named = one.named();
    CHECK(named.front() == kInside + "7701");
    const auto over_ipv6 = std::find_if(named.begin(), named.end(), [](const std::string& endpoint) { return endpoint.starts_with('['); });
    REQUIRE(over_ipv6 != named.end());
    CHECK(*over_ipv6 == kInside6 + "7701");

    const Run detour = router("detour");
    REQUIRE_MESSAGE(detour.code == 0, detour.output);
    REQUIRE(router("leave").code == 0);
    REQUIRE(one.until([&] { return one.up() && one.stats().peer_path.starts_with(kOutside); }));
    REQUIRE(router("return").code == 0);
    CHECK_MESSAGE(one.until([&] { return one.up() && one.stats().peer_path == kInside + "7701"; }), one.stats().path_history);
}

TEST_CASE("far reach: an iPad that gets another address at home keeps its connection and its way, though the router answers first" * kNeedsRouter) {
    Home home;
    home.start();
    Asking cluster = home.pair();
    OpenBoard one{cluster, cluster.make("First")};
    REQUIRE(one.joined());
    REQUIRE_MESSAGE(knows_outside(cluster), text_of(home.log));
    REQUIRE(one.until([&] { return one.knows(kOutside); }));
    const Run detour = router("detour");
    REQUIRE_MESSAGE(detour.code == 0, detour.output);

    const std::uint64_t connections = one.stats().connections;
    REQUIRE(router("renew").code == 0);
    CHECK(one.until([&] { return one.up() && one.stats().local_path.starts_with("10.7.0.4:"); }));
    // Long enough for every answer to a few more rounds of probes.
    const Clock::time_point moved = Clock::now();
    one.until([&] { return ms_since(moved) > 500; });
    MESSAGE(one.stats().path_history);
    CHECK(one.up());
    CHECK(one.stats().connections == connections);
    CHECK(one.stats().peer_path == kInside + "7701");
    CHECK(cluster.boards().size() == 1);
}

TEST_CASE("far reach: over UPnP the router sends the port to a machine's new address at home once that asks again" * kNeedsRouter) {
    const Home home("PCP=no SECURE=no");
    const auto machine = neighbour("7700", 2);
    REQUIRE(run("ip -n far-home addr del 10.7.0.3/24 dev net && ip -n far-home addr add 10.7.0.9/24 dev net && ip -n far-home route add default via 10.7.0.1").code == 0);
    std::string sent;
    const bool moved = within(20s, [&] {
        sent = run("ip netns exec far-router nft list chain inet filter prerouting_miniupnpd 2>&1").output;
        return sent.find("10.7.0.9:7700") != std::string::npos;
    });
    CHECK_MESSAGE(moved, sent);
}

TEST_CASE("far reach: with ports forwarded by hand and their address outside named, the iPad comes in there, to the cluster and to a board" * kNeedsRouter) {
    Home home("MAPS=no FORWARDS=yes");
    home.start({"--address", "11.7.0.1"});
    Asking cluster = home.pair();
    const std::uint64_t first = cluster.make("First");
    CHECK(cluster.link.cluster().starts_with(kInside));

    carry("away", cluster);
    REQUIRE(cluster.boards().size() == 1);
    OpenBoard one{cluster, first};
    REQUIRE_MESSAGE(one.joined(), one.endpoint << ": " << text_of(home.log));
    CHECK(one.stats().peer_path == kOutside + "7701");
}

TEST_CASE("far reach: a router that has restarted knows no port any more, and has them again from the main node by itself" * kNeedsRouter) {
    Home home("LEASE=4");
    home.start();
    Asking cluster = home.pair();
    REQUIRE_MESSAGE(knows_outside(cluster), text_of(home.log));
    REQUIRE(router("restart").code == 0);
    const auto restarted = Clock::now();
    // A new connection, as the router still lets those through that it had.
    const std::string key = found_in(home.log).key;
    cluster.link.pause();
    go("away");
    Asking outside({kOutside + "7700", key, {}}, kPad);
    CHECK_MESSAGE(outside.answer(outside.link.list()).has_value(), text_of(home.log));
    MESSAGE("reached " << ms_since(restarted) << " ms after the restart, with ports given for 4 s");
}

TEST_CASE("far reach: with --no-port-mapping the router is asked for nothing, and the iPad comes in at home as ever" * kNeedsRouter) {
    Home home;
    home.start({"--no-port-mapping"});
    Asking cluster = home.pair();
    OpenBoard one{cluster, cluster.make("First")};
    REQUIRE(one.joined());
    CHECK(one.stats().peer_path == kInside + "7701");
    CHECK(asked_at("5351") == 0);
    CHECK(asked_at("1900") == 0);
}

TEST_CASE("far reach: where no router gives ports the main node says so, and it stops without waiting for one" * kNeedsRouter) {
    Home home("MAPS=no");
    home.start();
    Asking cluster = home.pair();
    CHECK(cluster.make("First"));
    REQUIRE(within(20s, [] { return asked_at("1900") > 0; }));
    const auto stopped = Clock::now();
    CHECK(home.node->stop() == 0);
    MESSAGE("stopped in " << ms_since(stopped) << " ms while it looked for a router");
    CHECK(ms_since(stopped) < 3000);
    home.start();
    said(home.log, "no router gives this main node a port: paired iPads reach it at home only");
}

TEST_CASE("far reach: an iPad that was put away at home is back at its board without a second round of probes" * kNeedsRouter) {
    Home home;
    home.start();
    Asking cluster = home.pair();
    OpenBoard one{cluster, cluster.make("First")};
    REQUIRE(one.joined());
    REQUIRE(one.until([&] { return one.knows(kOutside); }));
    std::vector<double> took;
    for (int i = 0; i < 5; ++i) {
        const std::uint64_t connections = one.stats().connections;
        carry("home", cluster, &one);
        const auto opened = Clock::now();
        REQUIRE(comes_back(one, connections));
        took.push_back(ms_since(opened));
        CHECK(one.stats().peer_path == kInside + "7701");
    }
    std::sort(took.begin(), took.end());
    MESSAGE("back in " << took.front() << " to " << took.back() << " ms, most often " << took[2]);
    CHECK(took[2] < 100);
}

TEST_CASE("far reach: over IPv6 the iPad comes in at the main node's own address, once the router has opened its firewall for it" * kNeedsRouter) {
    // The last router has no address outside itself, as at many providers.
    const std::string both = kOutside + "7700 and " + kInside6 + "7700";
    for (const auto& how : {std::pair{"AWAY=6", both}, std::pair{"AWAY=6 PCP=no", both}, std::pair{"AWAY=6 WAN=100.64.0.1", kInside6 + "7700"}}) {
        const std::string options = how.first;
        CAPTURE(options);
        Home home(options);
        home.start();
        Asking cluster = home.pair();
        const std::uint64_t first = cluster.make("First");
        CHECK_MESSAGE(home.says_outside(how.second), text_of(home.log));

        carry("away", cluster);
        OpenBoard one{cluster, first};
        REQUIRE_MESSAGE(one.joined(), one.endpoint << ": " << text_of(home.log));
        MESSAGE(options << ": joined " << ms_since(one.asked) << " ms after it was asked for");
        CHECK(one.stats().peer_path == kInside6 + "7701");
    }
}

TEST_CASE("far reach: a network with IPv6 only reaches a home with IPv4 only at the addresses the iPad's system names for it" * kNeedsRouter) {
    Home home("AWAY=translated");
    home.start();
    Asking cluster = home.pair();
    const std::uint64_t first = cluster.make("First");
    REQUIRE_MESSAGE(knows_outside(cluster), text_of(home.log));
    CHECK(cluster.link.cluster().find('[') == std::string::npos);

    only_ipv6 = true;
    carry("away", cluster);
    OpenBoard one{cluster, first};
    REQUIRE_MESSAGE(one.joined(), one.endpoint << ": " << text_of(home.log));
    CHECK(one.endpoint.starts_with(kOutside + "7701#"));
    CHECK(one.stats().peer_path == "[64:ff9b::b07:1]:7701");
}

TEST_CASE("far reach: a machine that isn't paired gets nothing from outside, neither from the cluster nor from a board" * kNeedsRouter) {
    Home home;
    home.start();
    Asking cluster = home.pair();
    OpenBoard one{cluster, cluster.make("First")};
    REQUIRE(one.joined());
    REQUIRE_MESSAGE(knows_outside(cluster), text_of(home.log));
    REQUIRE(one.until([&] { return one.knows(kOutside); }));

    go("away");
    const std::string key = found_in(home.log).key;
    Asking stranger({kOutside + "7700", key, {}}, kStranger);
    CHECK_FALSE(stranger.answer(stranger.link.list()));
    CHECK(stranger.link.not_paired());
    quic_test::Machine at_board = OpenBoard::as_the_app(kStranger, kOutside + "7701#" + key);
    CHECK(quic_test::wait_until(
        [&] {
            at_board.world->step();
            return at_board.network->not_paired();
        },
        quic_test::kJoinMs));
    CHECK_FALSE(at_board.sync->joined());
    CHECK_FALSE(at_board.network->machine());
}
