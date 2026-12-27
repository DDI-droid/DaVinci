// Several iPads on one board over loopback: what dv.share costs a step with one iPad, a drag on one of three iPads until the others show it, and an iPad joining a full board.
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "davinci/framework.hpp"
#include "davinci/lib/board.hpp"
#include "davinci/lib/machines.hpp"
#include "davinci/lib/share.hpp"
#include "davinci/lib/tree_sync.hpp"
#include "davinci/net/limits.hpp"
#include "davinci/net/network.hpp"
#include "davinci/net/quic/quic_stack.hpp"

namespace {

using dv::Id;
using dv::Placement;
using dv::World;
using Clock = std::chrono::steady_clock;

constexpr int kSteps = 20000;
constexpr int kDrag = 1200;
constexpr int kFull = 100000;
constexpr size_t kBack = 500;
constexpr double kHz = 120;
constexpr uint16_t kPadDevice = 900;
constexpr std::chrono::seconds kPatience{120};

uint64_t now_ns() { return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count()); }

struct Identity {
    std::string certificate, key;
};

dv::net::QuicConfig stack_config(bool main, const Identity& identity) {
    dv::net::QuicConfig c;
    c.limits = dv::net::default_limits();
    c.identity.certificate_file = identity.certificate;
    c.identity.key_file = identity.key;
    c.accept_peer = dv::net::Network::peer_hook(main);
    c.listen = {"127.0.0.1:0"};
    return c;
}

dv::net::NetworkConfig network_config(bool main, std::string main_endpoint) {
    dv::net::NetworkConfig c;
    c.main = main;
    c.kind = dv::MachineKind::IPad;
    c.main_endpoint = std::move(main_endpoint);
    return c;
}

dv::sync::SyncConfig sync_config(bool main) {
    dv::sync::SyncConfig c;
    c.main = main;
    return c;
}

std::unique_ptr<World> new_world(bool main) {
    std::unique_ptr<World> w = World::create(main ? dv::kNodeDevice : kPadDevice);
    dv::register_framework(*w);
    return w;
}

// The main node, or an iPad that dials it, each set up as its program does.
struct Machine {
    explicit Machine(const Identity& identity, const std::string& main_endpoint = {})
        : world(new_world(main_endpoint.empty())), stack(stack_config(main_endpoint.empty(), identity)),
          network(*world, stack, network_config(main_endpoint.empty(), main_endpoint)), tree_sync(*world, network, sync_config(main_endpoint.empty())),
          library(*world) {
        library.open();
    }
    std::unique_ptr<World> world;
    dv::net::QuicStack stack;
    dv::net::Network network;
    dv::sync::TreeSync tree_sync;
    dv::board::Library library;
    Id board;
};

// Steps a world on a thread of its own at a rate, with something to do after each step, until it goes.
class Stepping {
public:
    Stepping(World& w, double hz, std::function<void()> after = {}) : thread_([this, &w, hz, after = std::move(after)] {
        const auto period = std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(1 / hz));
        for (auto next = Clock::now(); !stop_; next += period) {
            std::this_thread::sleep_until(next);
            w.step();
            if (after) after();
        }
    }) {}
    ~Stepping() {
        stop_ = true;
        thread_.join();
    }

private:
    std::atomic<bool> stop_{false};
    std::thread thread_;
};

struct Spread {
    double p50 = -1, p99 = -1, max = -1;
};

Spread spread_of(std::vector<double> values) {
    if (values.empty()) return {};
    std::sort(values.begin(), values.end());
    const auto at = [&](double q) { return values[std::min(values.size() - 1, size_t(q * double(values.size())))]; };
    return {at(0.5), at(0.99), values.back()};
}

double x_of(World& w, Id id) {
    const Placement* place = w.alive(id) ? w.get<Placement>(id) : nullptr;
    return place ? place->pos.x : 0;
}

size_t on_board(const Machine& m) { return m.board ? m.world->kids(m.board).size() : 0; }

struct Bench {
    explicit Bench(const std::vector<Identity>& ids) : identities(ids), main(ids[0]) {}

    bool until(const std::function<bool()>& done) {
        const auto end = Clock::now() + kPatience;
        while (Clock::now() < end) {
            const uint64_t began = now_ns();
            main.world->step();
            longest_step_ms = std::max(longest_step_ms, double(now_ns() - began) / 1e6);
            for (const auto& p : pads) p->world->step();
            if (done()) return true;
            std::this_thread::sleep_for(std::chrono::microseconds(200));
        }
        return false;
    }
    // Another iPad joins; true once it has this many entities on its board.
    bool add(size_t has) {
        pads.push_back(std::make_unique<Machine>(identities[pads.size() + 1], main.stack.local_addresses().front() + "#" + main.stack.key()));
        Machine& p = *pads.back();
        return until([&] { return p.tree_sync.joined() && (p.board = dv::machines::own_board(*p.world)) && on_board(p) >= has; });
    }

    // The median time of a main node's step in which one thing on the board changes, with dv.share off and on in turn, in ns.
    std::array<double, 2> steps_ns(Id moved) {
        std::array<std::vector<double>, 2> took;
        World& w = *main.world;
        for (int i = 0; i < kSteps; ++i) {
            const bool on = i % 2 != 0;
            w.enable_system("dv.share", on);
            w.write<Placement>(moved)->pos.x = i;
            const uint64_t began = now_ns();
            w.step();
            took[on].push_back(double(now_ns() - began));
            pads.front()->world->step();
        }
        return {spread_of(std::move(took[0])).p50, spread_of(std::move(took[1])).p50};
    }

    // The iPad's longest step, in ms, while it reads that this many entities are deleted and has made as many itself that the main node has not read.
    double back_ms(size_t many) {
        World &w = *main.world, &pad = *pads.front()->world;
        const Id board = pads.front()->board;
        std::vector<Id> gone;
        for (size_t i = 0; i < many; ++i) gone.push_back(w.create(board));
        const auto there = [&](Id id) { return pad.alive(id); };
        if (!until([&] { return std::all_of(gone.begin(), gone.end(), there); })) return -1;
        for (Id id : gone) w.destroy(id);
        w.step();
        for (size_t i = 0; i < many; ++i) pad.create(board);
        double longest = 0;
        for (const auto end = Clock::now() + kPatience; std::any_of(gone.begin(), gone.end(), there);) {
            if (Clock::now() > end) return -1;
            const uint64_t began = now_ns();
            pad.step();
            longest = std::max(longest, double(now_ns() - began) / 1e6);
            std::this_thread::sleep_for(std::chrono::microseconds(200));
        }
        return longest;
    }

    std::vector<Identity> identities;
    Machine main;
    std::vector<std::unique_ptr<Machine>> pads;
    double longest_step_ms = 0;
};

// When each position of a drag was made, and how long until a world shows it or a later one.
struct Seen {
    void look(World& w, Id id, const std::vector<std::atomic<uint64_t>>& made) {
        const int x = int(x_of(w, id));
        const uint64_t now = now_ns();
        for (; last < x; ++last) ms.push_back(double(now - made[size_t(last + 1)].load()) / 1e6);
    }
    int last = 0;
    std::vector<double> ms;
};

void print(const char* name, const std::vector<double>& ms) {
    const Spread s = spread_of(ms);
    std::printf("\"%s\":{\"seen\":%zu,\"p50_ms\":%.3f,\"p99_ms\":%.3f,\"max_ms\":%.3f},", name, ms.size(), s.p50, s.p99, s.max);
}

int failed(const char* why) {
    std::printf("{\"failed\":\"%s\"}\n", why);
    return 1;
}

// One iPad drags, every machine steps at 120 Hz on its own; prints what each saw and what each link carried.
bool drag(Bench& b, Id box) {
    World& w = *b.main.world;
    Machine& from = *b.pads.front();
    std::array<Id, 3> at{};
    for (size_t k = 0; k < at.size(); ++k) at[k] = dv::share::in_tree(w, box, w.parent(b.pads[k]->board));
    const auto sent_to = [&](size_t k) {
        const dv::net::LinkId link = b.main.network.link_of(dv::machines::end_to(w, dv::kMainMachine, w.parent(b.pads[k]->board)));
        const auto stats = b.main.stack.link_stats(link);
        return stats ? stats->bytes_sent : 0;
    };
    const auto sent_from = [&] {
        const auto stats = from.stack.link_stats(from.network.main_link());
        return stats ? stats->bytes_sent : 0;
    };
    const std::array<uint64_t, 4> before{sent_from(), sent_to(0), sent_to(1), sent_to(2)};
    std::vector<std::atomic<uint64_t>> made(kDrag + 1);
    std::array<Seen, 3> seen;
    std::atomic<int> there{0};
    const auto began = Clock::now();
    {
        const auto look = [&](size_t k, World& world, Id id) {
            return [&, k, id] {
                const bool had = seen[k].last == kDrag;
                seen[k].look(world, id, made);
                if (!had && seen[k].last == kDrag) ++there;
            };
        };
        // Slightly other rates, so the machines' steps meet at every phase.
        const Stepping node(w, kHz * 1.013, look(0, w, at[0]));
        const Stepping second(*b.pads[1]->world, kHz * 0.991, look(1, *b.pads[1]->world, at[1]));
        const Stepping third(*b.pads[2]->world, kHz * 1.007, look(2, *b.pads[2]->world, at[2]));
        const auto period = std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(1 / kHz));
        auto next = Clock::now();
        for (int i = 1; (i <= kDrag || there < 3) && Clock::now() < began + kPatience; ++i, next += period) {
            std::this_thread::sleep_until(next);
            if (i <= kDrag) {
                made[size_t(i)] = now_ns();
                from.world->write<Placement>(at[0])->pos.x = i;
            }
            from.world->step();
        }
    }
    const std::array<uint64_t, 4> after{sent_from(), sent_to(0), sent_to(1), sent_to(2)};
    std::printf("{\"case\":\"drag\",\"changes\":%d,", kDrag);
    print("main_node", seen[0].ms);
    print("second_ipad", seen[1].ms);
    print("third_ipad", seen[2].ms);
    const auto each = [&](size_t i) { return double(after[i] - before[i]) / kDrag; };
    std::printf("\"bytes_a_change\":{\"from_the_ipad\":%.0f,\"to_it\":%.0f,\"to_the_second\":%.0f,\"to_the_third\":%.0f}}\n", each(0), each(1), each(2), each(3));
    return there == 3;
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 9) {
        std::fprintf(stderr, "bench_share: a certificate and a key file for the main node and for each of three iPads\n");
        return 2;
    }
    std::vector<Identity> identities;
    for (int i = 1; i < argc; i += 2) identities.push_back({argv[i], argv[i + 1]});
    {
        Bench b(identities);
        if (!b.add(0)) return failed("the iPad did not join");
        const Id moved = b.pads.front()->world->create(b.pads.front()->board);
        b.pads.front()->world->set(moved, Placement{});
        if (!b.until([&] { return b.main.world->has<Placement>(moved); })) return failed("the main node did not get the entity");
        const std::array<double, 2> step = b.steps_ns(moved);
        std::printf("{\"case\":\"step_with_one_ipad\",\"share_off_ns\":%.0f,\"share_on_ns\":%.0f}\n", step[0], step[1]);
        const double back = b.back_ms(kBack);
        if (back < 0) return failed("the iPad did not get the deletes");
        std::printf("{\"case\":\"ipad_reads_deletes_with_changes_of_its_own\",\"of_each\":%zu,\"longest_step_ms\":%.2f}\n", kBack, back);
    }
    {
        Bench b(identities);
        for (int i = 0; i < 3; ++i)
            if (!b.add(0)) return failed("an iPad did not join");
        World& first = *b.pads.front()->world;
        const Id box = first.create(b.pads.front()->board);
        first.set(box, Placement{});
        if (!b.until([&] { return std::all_of(b.pads.begin(), b.pads.end(), [](const auto& p) { return on_board(*p) > 0; }); })) return failed("the entity did not reach all iPads");
        if (!drag(b, box)) return failed("the drag did not reach all iPads");
    }
    Bench b(identities);
    if (!b.add(0)) return failed("the iPad did not join");
    World& w = *b.main.world;
    const Id board = b.pads.front()->board;
    std::vector<Id> all;
    for (int i = 0; i < kFull; ++i) w.set(all.emplace_back(w.create(board)), Placement{{double(i), 0, 0}});
    const auto joining = [&](size_t has, const std::function<bool()>& run) {
        b.longest_step_ms = 0;
        const uint64_t began = now_ns();
        const bool ok = run();
        std::printf("{\"case\":\"%s\",\"entities\":%zu,\"ms\":%.0f,\"longest_main_step_ms\":%.1f}\n", b.pads.size() == 1 ? "first_ipad_gets_a_full_board" : "ipad_joins_a_full_board", has,
                    double(now_ns() - began) / 1e6, b.longest_step_ms);
        return ok;
    };
    if (!joining(kFull, [&] { return b.until([&] { return on_board(*b.pads.front()) >= size_t(kFull); }); })) return failed("the first iPad did not get the board");
    for (int i = 0; i < 2; ++i)
        if (!joining(kFull, [&] { return b.add(kFull); })) return failed("a joining iPad did not get the board");
    std::vector<double> found;
    for (int i = 0; i < kFull; i += kFull / 100) {
        const Id id = all[size_t(i)];
        const uint64_t began = now_ns();
        if (!dv::share::in_tree(w, id, w.parent(b.pads.back()->board))) return failed("an entity is not in the last iPad's tree");
        found.push_back(double(now_ns() - began));
    }
    std::printf("{\"case\":\"find_an_entity_in_another_tree\",\"copies\":%d,\"us\":%.1f}\n", 2 * kFull, spread_of(std::move(found)).p50 / 1000);
    return 0;
}
