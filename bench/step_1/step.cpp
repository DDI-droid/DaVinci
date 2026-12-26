// An idle board's step and a busy one's, with the parts a main node opens: network, library, saver and sync.
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "davinci/lib/board.hpp"
#include "davinci/lib/tree_sync.hpp"
#include "davinci/net/limits.hpp"
#include "davinci/net/network.hpp"
#include "davinci/net/quic/quic_stack.hpp"
#include "davinci/save.hpp"

using namespace dv;

namespace {

constexpr int kWarmup = 500;

double quantile(std::vector<double> v, double q) {
    std::sort(v.begin(), v.end());
    return v[size_t(q * double(v.size() - 1))];
}

void measure(const char* name, World& w, int steps) {
    std::vector<double> us;
    for (int i = 0; i < kWarmup + steps; ++i) {
        const auto begin = std::chrono::steady_clock::now();
        w.step();
        const std::chrono::duration<double, std::micro> took = std::chrono::steady_clock::now() - begin;
        if (i >= kWarmup) us.push_back(took.count());
    }
    std::printf("%s %.3f %.3f %.3f\n", name, quantile(us, 0.1), quantile(us, 0.5), quantile(us, 0.95));
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 4) return 1;
    const std::string cert = argv[1], key = argv[2], dir = argv[3];
    {
        auto bare = World::create(0);
        measure("empty_world", *bare, 20000);
    }
    auto w = World::create(kNodeDevice);
    register_framework(*w);
    net::QuicConfig config;
    config.limits = net::default_limits();
    config.identity.certificate_file = cert;
    config.identity.key_file = key;
    config.accept_peer = net::Network::peer_hook(true);
    config.listen = {"127.0.0.1:0"};
    net::QuicStack stack(std::move(config));
    if (!stack.error().empty()) {
        std::fprintf(stderr, "%s\n", stack.error().c_str());
        return 1;
    }
    net::NetworkConfig network_config;
    network_config.main = true;
    net::Network network(*w, stack, network_config);
    board::Library library(*w);
    const Id root = library.open();
    save::Saver saver(*w, dir, 1);
    sync::SyncConfig sync_config;
    sync_config.main = true;
    sync::TreeSync sync(*w, network, sync_config);
    std::vector<Id> boxes;
    for (int i = 0; i < 10000; ++i) {
        boxes.push_back(w->create(root));
        w->set(boxes.back(), Placement{});
    }
    for (int i = 0; i < 100; ++i) w->step();
    measure("idle_board", *w, 20000);
    size_t moved = 0;
    size_t at = 0;
    w->system("bench.move", [&](World& world) {
        for (size_t i = 0; i < moved; ++i, at = (at + 1) % boxes.size()) world.write<Placement>(boxes[at])->pos.x += 1;
    });
    moved = 10;
    measure("moves_10", *w, 5000);
    moved = 1000;
    measure("moves_1000", *w, 3000);
    saver.flush();
    return 0;
}
