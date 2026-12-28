// Seeded runs of the forest on real stacks: the main node and machines change the machines' trees at once under drops, reconnects and restarts; once quiet, every tree matches.
#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "davinci/payloads.hpp"
#include "davinci/save.hpp"
#include "scratch_dir.hpp"
#include "sync_rig.hpp"

namespace quic_test {
namespace {

constexpr uint64_t kSimBoard = 77;
const Tune kShortIdle = [](QuicConfig& config) { config.idle_timeout_ms = std::uint32_t(2000 * kSlowdown); };

uint64_t env_number(const char* name, uint64_t fallback) {
    const char* v = std::getenv(name);
    return v && *v ? std::strtoull(v, nullptr, 10) : fallback;
}

std::string env_text(const char* name) {
    const char* v = std::getenv(name);
    return v ? v : "";
}

int64_t now_ms() { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

// A machine's tree in a world, its element first.
std::vector<Id> tree_in(World& w, Id root) {
    std::vector<Id> out;
    if (!w.alive(root)) return out;
    out.push_back(root);
    for (size_t i = 0; i < out.size(); ++i)
        for (dv::Handle kid : w.kids(out[i])) out.push_back(kid.id);
    return out;
}

// How a machine's tree in its own world differs from the main node's copy.
struct Diff {
    size_t missing = 0, extra = 0, different = 0;
    std::vector<uint64_t> first;
    bool none() const { return !missing && !extra && !different; }
    void add(size_t& count, Id id) {
        ++count;
        if (first.size() < 4) first.push_back(id.v);
    }
    std::string text() const {
        std::string ids;
        for (uint64_t v : first) ids += " " + std::to_string(v);
        return std::to_string(missing) + " missing, " + std::to_string(extra) + " extra, " + std::to_string(different) + " different, first" + ids;
    }
};

Diff compare(World& main, World& machine, Id root) {
    Diff d;
    dv::Writer a, b;
    for (Id id : tree_in(main, root)) {
        if (!machine.alive(id)) d.add(d.missing, id);
        else if (dv::sync::hash_element(main, id, a) != dv::sync::hash_element(machine, id, b)) d.add(d.different, id);
    }
    for (Id id : tree_in(machine, root))
        if (!main.alive(id) || machines::machine_of(main, id) != root) d.add(d.extra, id);
    return d;
}

// How one end of a connection stands, as its machine's network wrote it.
std::string end_text(World& w, Id machine, Id peer) {
    const dv::ConnectionState* s = state_of(w, machine, peer);
    if (!s) return "none";
    static const char* const names[] = {"connecting", "up", "down", "failed"};
    return std::string(names[size_t(s->status) & 3]) + (s->reason[0] ? std::string(" (") + s->reason + ")" : std::string());
}

// A link as its network and its stack see it: the network's epoch, the stack's connections, both epochs and the records it holds.
std::string link_text(Machine& m, dv::net::LinkId link) {
    if (!link) return "no link";
    const auto stats = m.stack->link_stats(link);
    if (!stats) return "link " + std::to_string(link) + " unknown to the stack";
    auto low = [](uint64_t v) { return std::to_string(v & 0xFFFF); };
    return "link " + std::to_string(link) + " epoch " + low(m.network->epoch(link)) + ", " + std::to_string(stats->connections) + " connections, own epoch " +
           low(stats->own_epoch) + ", peer epoch " + low(stats->peer_epoch) + ", " + std::to_string(stats->held_records) + " records held";
}

// What a seed's run of the simulation does, and the first invariant it found broken.
class Sim {
public:
    Sim(uint64_t seed, std::string dir, bool log) : rng_(seed), seed_(seed), dir_(std::move(dir)), log_(log) {}
    ~Sim() {
        if (main_.world) main_.world->on_error = nullptr;
        for (auto& x : members_)
            if (x->m.world) x->m.world->on_error = nullptr;
    }
    std::string run();
    // The last things the run did and every fault, for a failure seen only on CI.
    const std::deque<std::string>& recent() const { return recent_; }
    const std::deque<std::string>& faults() const { return faults_; }
    // Every note and every change of where an element is and what it holds on each side, for a failure's whole story.
    const std::vector<std::string>& full_log() const { return full_; }
    // Machine changes the main node refused because the machine no longer had their bytes, its world gone.
    size_t bytes_gone() const { return bytes_gone_; }

private:
    struct Member : App {
        size_t index = 0;
        std::unique_ptr<UdpRelay> relay;
        Id element;
        int64_t open_at = 0;
        bool lost_world = false;
    };
    // What a machine changed: an element it made (its place and note), a place, a note, an outline, or a delete.
    enum class Thing : uint8_t { Made, Place, Note, Shape, Deleted };
    // One machine change: its step, the main-node step it was made with, and the value it wrote.
    struct Own {
        Thing thing = Thing::Made;
        uint64_t step = 0, applied = 0, parent = 0;
        int32_t note = kNone;
        dv::Hash128 shape{};
    };
    // The main node's own changes to an element: the last step of each, for its place, its note and its outline.
    struct MainLast {
        uint64_t place = 0, note = 0, shape = 0;
    };
    // What the main node holds of an element, from its own changes and the machine changes it took, in the order it made and took them.
    struct Expect {
        uint64_t parent = 0;
        int32_t note = kNone;
        dv::Hash128 shape{};
        bool shaped = false;
    };

    uint64_t pick(uint64_t n) { return n ? rng_() % n : 0; }
    bool chance(double p) { return double(rng_() >> 11) * 0x1.0p-53 < p; }
    void note(const std::string& what, bool fault = false) {
        if (log_) std::printf("sim %llu step %llu: %s\n", (unsigned long long)seed_, (unsigned long long)steps_, what.c_str());
        const std::string line = "step " + std::to_string(steps_) + ": " + what;
        recent_.push_back(line);
        if (recent_.size() > 80) recent_.pop_front();
        if (fault) faults_.push_back(line);
        if (faults_.size() > 200) faults_.pop_front();
        all_.push_back(line);
        full_.push_back(line);
    }
    // Every note naming the element, to say how a broken invariant came about.
    std::string history(uint64_t v) const {
        const std::string id = std::to_string(v);
        std::string out;
        for (const std::string& line : all_)
            for (size_t at = line.find(id); at != std::string::npos; at = line.find(id, at + 1)) {
                const size_t end = at + id.size();
                if ((at && std::isdigit(uint8_t(line[at - 1]))) || (end < line.size() && std::isdigit(uint8_t(line[end])))) continue;
                out += "\n  " + line;
                break;
            }
        return "; its history:" + out;
    }
    // A side's reports go into the run's notes, an element id also in decimal, so a failure's history shows what sync refused.
    void hear(World& w, const std::string& side) {
        w.on_error = [this, side](const std::string& m) {
            std::string line = side + " reports: " + m;
            if (const size_t at = m.find(" changed "); at != std::string::npos) line += " (" + std::to_string(std::strtoull(m.c_str() + at + 9, nullptr, 16)) + ")";
            note(line);
        };
    }
    bool in_some_tree(World& w, Id id) {
        const Id root = machines::machine_of(w, id);
        for (auto& x : members_)
            if (root == x->element) return true;
        return false;
    }
    std::string side_of(World& w) {
        if (&w == main_.world.get()) return "the main node";
        for (auto& x : members_)
            if (&w == x->m.world.get()) return x->name;
        return "?";
    }
    // Where an element is on each side: its parent and the tree it is in.
    std::string where(uint64_t v) {
        auto on = [&](World& w, const std::string& side) {
            const Id id(v);
            if (!w.alive(id)) return side + ": not there";
            return side + ": under " + std::to_string(w.parent(id).v) + " in the tree of " + std::to_string(machines::machine_of(w, id).v);
        };
        std::string out = on(*main_.world, "the main node");
        for (auto& x : members_) out += ", " + on(*x->m.world, x->name);
        out += "; the main node's sync of it: " + main_.sync->describe(Id(v));
        for (auto& x : members_) out += "; " + x->name + "'s sync of it: " + x->m.sync->describe(Id(v));
        return out;
    }
    std::string at(World& w) { return "step " + std::to_string(steps_) + " by " + side_of(w); }
    std::string syncs() {
        std::string out = "; the main node's sync: " + main_.sync->describe();
        for (auto& x : members_) out += "; " + x->name + "'s sync: " + x->m.sync->describe();
        return out;
    }

    void start_main(std::unique_ptr<World> world, const std::string& listen);
    void start_member(Member& x);
    std::string join_all();
    void edit(World& w, size_t tree);
    void fault(Member& x);
    void restart_main();
    void step();
    void watch();
    std::string unsettled(bool every);
    std::string quiet();
    std::string uploading();
    std::string check();
    void judge(const dv::sync::Judged& j);
    const Own* last_own(uint64_t v, uint64_t through, std::initializer_list<Thing> things);
    uint64_t applied_of(Member& x);
    std::string stamp(World& w, size_t tree);

    std::mt19937_64 rng_;
    uint64_t seed_;
    std::string dir_;
    bool log_;
    uint64_t steps_ = 0;
    Machine main_;
    std::unique_ptr<dv::save::Saver> saver_;
    std::vector<std::unique_ptr<Member>> members_;
    std::unique_ptr<Forest> forest_;
    bool main_restarted_ = false;
    // The step the main node's run began at once it started again from its save.
    uint64_t main_began_ = 0;
    // Where each element was on each side as the last step ended, and what it held.
    std::vector<std::unordered_map<uint64_t, std::pair<uint64_t, int32_t>>> seen_;
    std::vector<std::string> full_;
    // Every element the run made and the tree it was made in.
    std::unordered_map<uint64_t, size_t> made_;
    std::vector<std::vector<uint64_t>> made_in_;
    // Each element's machine changes in the order made, the main node's own changes, and what the main node should hold of it.
    std::unordered_map<uint64_t, std::vector<Own>> own_;
    std::unordered_map<uint64_t, MainLast> main_last_;
    std::unordered_map<uint64_t, Expect> expect_;
    // Per element and kind of change, the last machine step the main node decided through.
    std::unordered_map<uint64_t, std::array<uint64_t, 5>> decided_;
    // Per element, the machine step whose outline this run of the main node took last.
    std::unordered_map<uint64_t, uint64_t> outline_in_;
    // Elements gone from the main node for good: deleted there, by a machine delete it took, or made by a machine and never taken.
    std::unordered_set<uint64_t> removed_;
    // The first decision the rules do not allow, or the first deleted element back.
    std::string wrong_;
    size_t bytes_gone_ = 0;
    int32_t next_value_ = 1;
    std::deque<std::string> recent_, faults_;
    std::vector<std::string> all_;
    // When and where each value was written, each element deleted and each payload made.
    std::unordered_map<int32_t, std::string> written_;
    std::unordered_map<uint64_t, std::string> deleted_at_;
    std::map<std::pair<uint64_t, uint64_t>, std::string> payload_at_;
};

void Sim::start_main(std::unique_ptr<World> world, const std::string& listen) {
    Start s;
    s.world = std::move(world);
    s.listen = listen;
    s.tune = kShortIdle;
    main_ = main_with_types(std::move(s));
    hear(*main_.world, "the main node");
    main_.sync->on_judged = [this](const dv::sync::Judged& j) { judge(j); };
    saver_ = std::make_unique<dv::save::Saver>(*main_.world, dir_ + "/main", kSimBoard);
}

void Sim::start_member(Member& x) {
    Start s;
    s.tune = kShortIdle;
    x.open(std::move(s));
    hear(*x.m.world, x.name);
}

std::string Sim::join_all() {
    for (auto& x : members_) {
        Machine& m = x->m;
        if (!forest_->until([&] {
                x->element = forest_->element(m);
                return x->element && m.sync->joined() && main_.sync->joined(x->element);
            }))
            return x->name + " never joined";
    }
    return {};
}

// One random change to a machine's tree by this side: a create, a delete of a subtree, a move within the tree, a value or a payload.
void Sim::edit(World& w, size_t tree) {
    const Id root = members_[tree]->element;
    if (!w.alive(root)) return;
    std::vector<Id> mine;
    for (uint64_t v : made_in_[tree])
        if (w.alive(Id(v)) && machines::machine_of(w, Id(v)) == root) mine.push_back(Id(v));
    const uint64_t r = pick(100);
    auto any = [&] { return mine.empty() || chance(0.2) ? root : mine[pick(mine.size())]; };
    const bool by_main = &w == main_.world.get();
    // The main node's change lands in its next step; a machine's goes out with its next step, made with what its tree holds now.
    const uint64_t when = w.step_number();
    Own own;
    if (!by_main) {
        own.step = members_[tree]->m.sync->next_step();
        own.applied = applied_of(*members_[tree]);
    }
    auto mine_too = [&](Id id, Thing thing) {
        own.thing = thing;
        own_[id.v].push_back(own);
    };
    if (r < 30 || mine.size() < 3) {
        const Id parent = any();
        const Id id = w.create(parent);
        if (!id) return;
        const int32_t v = next_value_++;
        w.set(id, Note{v});
        written_[v] = at(w);
        made_[id.v] = tree;
        made_in_[tree].push_back(id.v);
        if (by_main) {
            main_last_[id.v].place = main_last_[id.v].note = when;
            expect_[id.v] = Expect{parent.v, v};
        } else {
            own.parent = parent.v;
            own.note = v;
            mine_too(id, Thing::Made);
        }
        note(side_of(w) + ": create " + std::to_string(id.v) + " under " + std::to_string(parent.v) + " holding " + std::to_string(v) + stamp(w, tree));
    } else if (r < 42) {
        const Id target = mine[pick(mine.size())];
        std::vector<Id> below = tree_in(w, target);
        std::string ids;
        for (size_t i = below.size(); i-- > 0;) {
            deleted_at_[below[i].v] = at(w);
            if (by_main) removed_.insert(below[i].v);
            else mine_too(below[i], Thing::Deleted);
            w.destroy(below[i]);
            ids += " " + std::to_string(below[i].v);
        }
        note(side_of(w) + ": delete" + ids + stamp(w, tree));
    } else if (r < 57) {
        const Id target = mine[pick(mine.size())];
        const Id parent = any();
        // A move to where it is already changes nothing in the world, so it is no change to order a tie by.
        if (w.parent(target) == parent) return;
        for (Id up = parent; up; up = w.parent(up))
            if (up == target) return;
        if (!w.set_parent(target, parent)) return;
        if (by_main) {
            main_last_[target.v].place = when;
            expect_[target.v].parent = parent.v;
        } else {
            own.parent = parent.v;
            mine_too(target, Thing::Place);
        }
        note(side_of(w) + ": move " + std::to_string(target.v) + " under " + std::to_string(parent.v) + stamp(w, tree));
    } else if (r < 90) {
        const Id target = mine[pick(mine.size())];
        const int32_t v = next_value_++;
        w.set(target, Note{v});
        written_[v] = at(w);
        if (by_main) {
            main_last_[target.v].note = when;
            expect_[target.v].note = v;
        } else {
            own.note = v;
            mine_too(target, Thing::Note);
        }
        note(side_of(w) + ": set " + std::to_string(target.v) + " to " + std::to_string(v) + stamp(w, tree));
    } else {
        const Id target = mine[pick(mine.size())];
        // Each payload's bytes are its own, so every outline written is a change.
        const int32_t v = next_value_++;
        std::vector<std::byte> data = bytes(200 + pick(20000), uint8_t(v));
        std::memcpy(data.data(), &v, sizeof(v));
        const dv::Hash128 h = w.payloads().put(data.data(), data.size(), w.step_number());
        w.set(target, Shape{h});
        payload_at_[{h.hi, h.lo}] = at(w);
        if (by_main) {
            main_last_[target.v].shape = when;
            expect_[target.v].shape = h;
            expect_[target.v].shaped = true;
        } else {
            own.shape = h;
            mine_too(target, Thing::Shape);
        }
        note(side_of(w) + ": payload of " + std::to_string(data.size()) + " bytes on " + std::to_string(target.v) + stamp(w, tree));
    }
}

// A fault on one machine: its link drops for a while or for longer than the idle time, its connection breaks, or its app starts again from its save, with its link up or down.
void Sim::fault(Member& x) {
    const uint64_t r = pick(10000);
    if (x.open_at && r < 70) return;
    if (r < 40) {
        x.open_at = now_ms() + int64_t(20 + pick(400));
        x.relay->block(true);
        note(x.name + " drops for a moment", true);
    } else if (r < 50) {
        x.open_at = now_ms() + int64_t(2500 * kSlowdown) + int64_t(pick(1500));
        x.relay->block(true);
        note(x.name + " drops for longer than the idle time", true);
    } else if (r < 70) {
        const Id end = machines::end_to(*main_.world, kMainMachine, x.element);
        if (end && QuicStackTesting::break_connection(*main_.stack, main_.network->link_of(end))) note(x.name + "'s connection breaks", true);
    } else if (r < 85) {
        x.close();
        start_member(x);
        note(x.name + " starts again from its save" + (x.open_at ? ", its link down" : ""), true);
    } else if (r < 92) {
        x.lost_world = true;
        x.close();
        std::filesystem::remove_all(x.world_dir());
        start_member(x);
        note(x.name + " starts again without its world" + (x.open_at ? ", its link down" : ""), true);
    }
}

// The main node stops cleanly and starts again from its save, on the same address.
void Sim::restart_main() {
    const std::string address = address_of(*main_.stack);
    saver_.reset();
    main_.stop();
    dv::save::Loaded loaded = dv::save::load(dir_ + "/main");
    REQUIRE(loaded.world);
    // As the node binary does: payloads the save names are read from its packs.
    loaded.world->payloads().backing = dv::save::payload_reader(dir_ + "/main");
    start_main(std::move(loaded.world), address);
    main_restarted_ = true;
    outline_in_.clear();
    main_began_ = main_.world->step_number();
    note("the main node starts again from its save", true);
}

void Sim::step() {
    for (auto& x : members_)
        if (x->open_at && now_ms() >= x->open_at) {
            x->open_at = 0;
            x->relay->block(false);
        }
    forest_->run(1);
    ++steps_;
    watch();
}

// Every change of where an element is on each side and what it holds, as each step ends, so the log shows how sync moved it.
void Sim::watch() {
    seen_.resize(members_.size() + 1);
    auto look = [&](World& w, const std::string& side, std::unordered_map<uint64_t, std::pair<uint64_t, int32_t>>& seen) {
        for (const auto& [v, tree] : made_) {
            const std::pair<uint64_t, int32_t> now(w.alive(Id(v)) ? w.parent(Id(v)).v + 1 : 0, note_of(w, Id(v)));
            std::pair<uint64_t, int32_t>& was = seen.try_emplace(v, 0, kNone).first->second;
            if (now == was) continue;
            was = now;
            const std::string what = now.first ? " has " + std::to_string(v) + " under " + std::to_string(now.first - 1) + " holding " + std::to_string(now.second)
                                               : " lost " + std::to_string(v);
            const std::string line = "step " + std::to_string(steps_) + ": watch: " + side + what;
            full_.push_back(line);
            if (log_) std::printf("sim %llu %s\n", (unsigned long long)seed_, line.c_str());
        }
    };
    look(*main_.world, "the main node", seen_[0]);
    for (size_t i = 0; i < members_.size(); ++i) look(*members_[i]->m.world, members_[i]->name, seen_[i + 1]);
    // Deletes stick: an element gone from the main node never shows there again.
    if (wrong_.empty())
        for (uint64_t v : removed_)
            if (main_.world->alive(Id(v))) {
                wrong_ = "deleted element " + std::to_string(v) + " (deleted at " + deleted_at_[v] + ") is back on the main node; " + where(v) + history(v);
                break;
            }
}

std::string Sim::run() {
    std::filesystem::create_directories(dir_ + "/main");
    start_main(nullptr, "127.0.0.1:0");
    const size_t count = 2 + pick(2);
    made_in_.resize(count);
    for (size_t i = 0; i < count; ++i) {
        auto x = std::make_unique<Member>();
        x->index = i;
        x->name = "sim-m" + std::to_string(i);
        x->folder = dir_ + "/" + x->name;
        x->relay = std::make_unique<UdpRelay>(address_of(*main_.stack));
        x->endpoint = x->relay->address() + "#" + main_.stack->key();
        start_member(*x);
        members_.push_back(std::move(x));
    }
    forest_ = std::make_unique<Forest>(Forest{main_, {}});
    for (auto& x : members_) forest_->machines.push_back(&x->m);
    if (std::string e = join_all(); !e.empty()) return e;

    for (int round = 0; round < 2; ++round) {
        const uint64_t chaos = 400 + pick(800);
        for (uint64_t i = 0; i < chaos; ++i) {
            for (size_t t = 0; t < members_.size(); ++t) {
                if (chance(0.3)) edit(*main_.world, t);
                if (chance(0.3)) edit(*members_[t]->m.world, t);
            }
            // Faults come between steps, as an app is stopped between frames, never midway through one.
            step();
            for (auto& x : members_) fault(*x);
            if (!main_restarted_ && chance(0.0004)) restart_main();
        }
        if (std::string e = quiet(); !e.empty()) return "round " + std::to_string(round) + ": " + e;
        if (std::string e = check(); !e.empty()) return "round " + std::to_string(round) + ": " + e;
    }
    if (std::string e = uploading(); !e.empty()) return "with an upload under way: " + e;
    return {};
}

// A machine names bytes it puts only at the end: while the main node holds that entity, changes go on without faults and everything else still settles.
std::string Sim::uploading() {
    Member& x = *members_[0];
    World& xw = *x.m.world;
    const std::vector<std::byte> data = bytes(200000, 7);
    const Id slow = xw.create(x.element);
    xw.set(slow, Shape{dv::content_hash(data.data(), data.size())});
    note(x.name + ": create " + std::to_string(slow.v) + ", its bytes to come");
    for (int i = 0; i < 100; ++i) {
        for (size_t t = 0; t < members_.size(); ++t) {
            if (chance(0.3)) edit(*main_.world, t);
            if (chance(0.3)) edit(*members_[t]->m.world, t);
        }
        step();
    }
    std::string left;
    uint64_t first = 0;
    const bool settled = wait_until(
        [&] {
            step();
            for (auto& m : members_) {
                const Diff d = compare(*main_.world, *m->m.world, m->element);
                if (!d.missing && !d.different && d.extra == size_t(m.get() == &x)) continue;
                left = m->name + "'s tree: " + d.text();
                first = d.first.empty() ? slow.v : d.first.front();
                return false;
            }
            left = "the main node holds changes to " + std::to_string(main_.sync->held()) + " entities, not one";
            first = slow.v;
            return main_.sync->held() == 1;
        },
        int(30000 * kSlowdown));
    if (!settled) return "the rest never settled: " + left + "; " + where(first) + history(first) + syncs();
    xw.payloads().put(data.data(), data.size(), xw.step_number());
    if (std::string e = quiet(); !e.empty()) return e;
    return check();
}

// What keeps the run from settling: the first thing found, or every one.
std::string Sim::unsettled(bool every) {
    std::vector<std::string> found;
    for (auto& x : members_) {
        if (!x->m.sync->joined() || !main_.sync->joined(x->element)) {
            found.push_back(x->name + " has not joined again: its sync " + (x->m.sync->joined() ? "joined" : "not joined") + ", the main node's " +
                            (main_.sync->joined(x->element) ? "joined" : "not joined") + "; its end " + end_text(*x->m.world, x->element, kMainMachine) +
                            ", the main node's end " + end_text(*main_.world, kMainMachine, x->element) + "; its " + link_text(x->m, x->m.network->main_link()) +
                            "; the main node's " + link_text(main_, main_.network->link_of(machines::end_to(*main_.world, kMainMachine, x->element))));
            if (!every) return found.front();
            continue;
        }
        // A machine just joined again can match the main node while its last steps are still on their way there.
        if (const size_t n = x->m.sync->outbox()) {
            found.push_back(x->name + " has " + std::to_string(n) + " steps the main node has not read and saved");
            if (!every) return found.front();
        }
        const Diff d = compare(*main_.world, *x->m.world, x->element);
        if (!d.none()) {
            found.push_back(x->name + "'s tree: " + d.text() + "; " + where(d.first.front()) + history(d.first.front()));
            if (!every) return found.front();
        }
        for (World* w : {main_.world.get(), x->m.world.get()})
            for (Id id : tree_in(*w, x->element)) {
                const Shape* s = w->get<Shape>(id);
                if (!s || w->payloads().held(s->outline, w->step_number())) continue;
                const auto made = payload_at_.find({s->outline.hi, s->outline.lo});
                found.push_back(x->name + "'s tree lacks a payload on " + std::to_string(id.v) + " on " + side_of(*w) + "; made " +
                                (made == payload_at_.end() ? std::string("nowhere this run saw") : made->second) + "; the main node holds it: " +
                                (main_.world->payloads().held(s->outline, main_.world->step_number()) ? "yes" : "no") + ", " + x->name + " holds it: " +
                                (x->m.world->payloads().held(s->outline, x->m.world->step_number()) ? "yes" : "no") + history(id.v));
                if (!every) return found.front();
            }
    }
    // A change held for its payloads is still on its way: the bytes come, or the machine says it no longer has them.
    if (const size_t n = main_.sync->held()) {
        found.push_back("the main node holds changes to " + std::to_string(n) + " elements for their payloads");
        if (!every) return found.front();
    }
    for (auto& x : members_)
        if (const size_t n = x->m.sync->held()) {
            found.push_back(x->name + " holds changes to " + std::to_string(n) + " elements for their payloads");
            if (!every) return found.front();
        }
    // What a machine hides under a place its own pending delete removed comes back, or goes, once that delete is decided.
    for (auto& x : members_)
        if (const size_t n = x->m.sync->hidden()) {
            const Id first = x->m.sync->hidden_ids().front();
            found.push_back(x->name + " keeps " + std::to_string(n) + " elements of the main node's copy hidden, " + std::to_string(first.v) + " first; " + where(first.v) +
                            history(first.v));
            if (!every) return found.front();
        }
    std::string out;
    for (const std::string& f : found) out += (out.empty() ? "" : " || ") + f;
    return out;
}

// Every link opens again and nothing changes; each machine joins, holds the main node's copy and every payload its tree names.
std::string Sim::quiet() {
    for (auto& x : members_) {
        x->open_at = 0;
        x->relay->block(false);
    }
    const bool settled = wait_until(
        [&] {
            step();
            return unsettled(false).empty();
        },
        int(30000 * kSlowdown));
    return settled ? std::string() : "never settled: " + unsettled(true) + syncs();
}

// The main-node step a machine's change made now carries: the last its tree holds whole, none of a main-node run it has not joined.
uint64_t Sim::applied_of(Member& x) {
    const uint64_t a = x.m.sync->made_with();
    return x.m.sync->run() == main_.sync->run() ? a : std::min(a, main_began_ ? main_began_ - 1 : uint64_t(0));
}

std::string Sim::stamp(World& w, size_t tree) {
    if (&w == main_.world.get()) return " (main step " + std::to_string(w.step_number()) + ")";
    return " (step " + std::to_string(members_[tree]->m.sync->next_step()) + ", made with " + std::to_string(applied_of(*members_[tree])) + ")";
}

// An element's last machine change of these kinds in steps through the one given.
const Sim::Own* Sim::last_own(uint64_t v, uint64_t through, std::initializer_list<Thing> things) {
    const Own* found = nullptr;
    for (const Own& o : own_[v])
        if (o.step <= through && std::find(things.begin(), things.end(), o.thing) != things.end()) found = &o;
    return found;
}

// Each machine change the main node decides, judged as it decides: refused for a tie only over a main-node change to it after the step it was made with, a delete only over what the main node made or moved there, taken only with none.
void Sim::judge(const dv::sync::Judged& j) {
    using dv::sync::Msg;
    using Why = dv::sync::Judged::Why;
    const auto tree = made_.find(j.id.v);
    if (tree == made_.end()) return;
    Member& x = *members_[tree->second];
    World& w = *main_.world;
    const uint64_t v = j.id.v;
    Thing thing = Thing::Made;
    if (j.kind == Msg::Parent) thing = Thing::Place;
    else if (j.kind == Msg::Destroy) thing = Thing::Deleted;
    else if (j.kind == Msg::Set || j.kind == Msg::Remove) {
        if (j.type == w.type<Note>()) thing = Thing::Note;
        else if (j.type == w.type<Shape>()) thing = Thing::Shape;
        else return;
    } else if (j.kind != Msg::Create) return;
    static const char* const whys[] = {"took", "refused for a tie", "refused as gone", "refused, its place gone", "refused as a loop", "refused as made again",
                                       "refused, its bytes gone"};
    static const char* const things[] = {"create", "move", "note", "outline", "delete"};
    const std::string what = "the main node " + std::string(whys[size_t(j.why)]) + " " + x.name + "'s " + (j.kind == Msg::Remove ? "removal of the " : "") +
                             things[size_t(thing)] + " of " + std::to_string(v) + (j.place ? " (" + std::to_string(j.place.v) + ")" : std::string()) +
                             " from its step " + std::to_string(j.step) + ", made with " + std::to_string(j.applied) +
                             (j.overlap ? ", over " + std::to_string(j.overlap.v) + " at " + std::to_string(j.overlap_step) : std::string());
    note(what);
    auto wrong = [&](const std::string& why) {
        if (wrong_.empty()) wrong_ = "step " + std::to_string(steps_) + ": " + what + ": " + why + history(v);
    };

    // The change carries the main-node step the machine made it with.
    const Own* made = last_own(v, j.step, {Thing::Made});
    const uint64_t top = j.kind == Msg::Destroy && j.place ? j.place.v : v;
    bool carried = false;
    if (j.kind == Msg::Destroy) {
        // A step sent again after the main node started from its save may carry a delete made before a later one.
        for (const Own& o : own_[top]) carried = carried || (o.step <= j.step && o.thing == Thing::Deleted && o.applied == j.applied);
    } else if (j.kind == Msg::Create) {
        carried = made && made->applied == j.applied;
    } else {
        for (const Own& o : own_[v])
            carried = carried || (o.step <= j.step && o.applied == j.applied && (o.thing == thing || o.thing == Thing::Made));
    }
    if (!carried) wrong("none of the machine's changes it read was made with " + std::to_string(j.applied));

    switch (j.why) {
    case Why::Taken:
    case Why::Tie: {
        uint64_t at = 0, on = 0;
        if (j.kind == Msg::Destroy) {
            // Only what the main node made or moved there since refuses a delete, never what the machine deleted itself.
            if (j.place)
                for (Id u : tree_in(w, j.place)) {
                    const bool counts = j.why == Why::Tie ? u == j.overlap : !last_own(u.v, j.step, {Thing::Deleted});
                    if (!counts || main_last_[u.v].place <= at) continue;
                    at = main_last_[u.v].place;
                    on = u.v;
                }
        } else if (thing == Thing::Place) {
            at = main_last_[v].place;
        } else if (thing == Thing::Note) {
            at = main_last_[v].note;
        } else if (thing == Thing::Shape) {
            at = main_last_[v].shape;
        }
        if (j.why == Why::Tie && at <= j.applied)
            wrong("no main-node change to it after " + std::to_string(j.applied) + (at ? "; its last at " + std::to_string(at) : std::string()));
        if (j.why == Why::Taken && at > j.applied) wrong("the main node changed " + std::to_string(on ? on : v) + " at " + std::to_string(at) + ", after it");
        if (j.why == Why::Taken && j.kind == Msg::Create && removed_.count(v)) wrong("an element already deleted, made again");
        break;
    }
    case Why::Gone:
        if (w.alive(j.id)) wrong("the main node has it");
        break;
    case Why::PlaceGone:
        if (w.alive(j.place)) wrong("the main node has " + std::to_string(j.place.v));
        break;
    case Why::Loop: {
        bool under = false;
        for (Id u : tree_in(w, j.id)) under = under || u == j.place;
        if (!under) wrong(std::to_string(j.place.v) + " is not under it on the main node");
        break;
    }
    case Why::MadeAgain:
        if (!removed_.count(v)) wrong("it was never deleted");
        break;
    case Why::BytesGone:
        ++bytes_gone_;
        if (!x.lost_world) wrong(x.name + " never lost its world");
        break;
    }

    // Which of its outlines went in: one record may carry several, the newest refused with its bytes gone.
    const Own* outline = nullptr;
    if (j.why == Why::Taken && thing == Thing::Shape && j.kind == Msg::Set) {
        const Shape* s = w.get<Shape>(j.id);
        for (const Own& o : own_[v])
            if (s && o.step <= j.step && o.thing == Thing::Shape && o.shape == s->outline) outline = &o;
        if (!outline) return wrong("the outline it holds is none the machine wrote by then");
        uint64_t& in = outline_in_[v];
        if (outline->step < in) wrong("its outline of step " + std::to_string(outline->step) + " went in over that of step " + std::to_string(in));
        in = outline->step;
    }

    // What the main node holds now, and how far each kind of the element's changes is decided.
    std::array<uint64_t, 5>& d = decided_[v];
    auto decide = [&](Thing t, uint64_t through) { d[size_t(t)] = std::max(d[size_t(t)], through); };
    if (j.kind == Msg::Create && made) {
        for (Thing t : {Thing::Made, Thing::Place, Thing::Note, Thing::Shape}) decide(t, made->step);
    } else {
        decide(thing, outline ? outline->step : j.step);
    }
    if (j.why == Why::Taken) {
        Expect& e = expect_[v];
        if (j.kind == Msg::Destroy) {
            if (j.place)
                for (Id u : tree_in(w, j.place)) removed_.insert(u.v);
            removed_.insert(v);
        } else if (j.kind == Msg::Create) {
            e = Expect{j.place.v};
            if (made)
                if (const Own* n = last_own(v, made->step, {Thing::Made, Thing::Note})) e.note = n->note;
            if (made)
                if (const Own* s = last_own(v, made->step, {Thing::Shape})) {
                    e.shape = s->shape;
                    e.shaped = true;
                }
        } else if (thing == Thing::Place) {
            e.parent = j.place.v;
        } else if (thing == Thing::Note) {
            const Own* n = last_own(v, j.step, {Thing::Made, Thing::Note});
            e.note = j.kind == Msg::Remove || !n ? kNone : n->note;
        } else if (thing == Thing::Shape) {
            e.shaped = outline != nullptr;
            if (outline) e.shape = outline->shape;
        }
    }
    if (j.kind == Msg::Create && j.why != Why::Taken && j.why != Why::Tie && !w.alive(j.id)) removed_.insert(v);
}

// Once quiet: no wrong decision; each machine change decided; a deleted element nowhere; every other in its tree on both sides, holding what was last written and taken.
std::string Sim::check() {
    World& w = *main_.world;
    if (!wrong_.empty()) return wrong_ + "; " + syncs();
    for (const auto& [v, list] : own_) {
        if (removed_.count(v)) continue;
        const std::array<uint64_t, 5>& d = decided_[v];
        for (const Own& o : list)
            if (d[size_t(o.thing)] < o.step && d[size_t(Thing::Deleted)] < o.step) {
                static const char* const things[] = {"create", "move", "note", "outline", "delete"};
                return members_[made_[v]]->name + "'s " + things[size_t(o.thing)] + " of " + std::to_string(v) + " in its step " + std::to_string(o.step) +
                       " was never decided; " + where(v) + history(v) + syncs();
            }
    }
    for (const auto& [v, tree] : made_) {
        World& own = *members_[tree]->m.world;
        const Id root = members_[tree]->element;
        // No path leaves an element without a parent, on any side.
        if (own.alive(Id(v)) && !own.parent(Id(v))) return "element " + std::to_string(v) + " is loose on " + members_[tree]->name + "; " + where(v) + history(v) + syncs();
        if (removed_.count(v)) {
            if (w.alive(Id(v))) return "deleted element " + std::to_string(v) + " (deleted at " + deleted_at_[v] + ") is back on the main node; " + where(v) + history(v);
            if (own.alive(Id(v)) && machines::machine_of(own, Id(v)) == root)
                return "deleted element " + std::to_string(v) + " (deleted at " + deleted_at_[v] + ") is back on " + members_[tree]->name + "; " + where(v) + history(v);
            continue;
        }
        if (w.alive(Id(v)) && !in_some_tree(w, Id(v)))
            return "element " + std::to_string(v) + " is loose on the main node, outside every tree; " + where(v) + history(v) + syncs();
        if (!w.alive(Id(v)) || !own.alive(Id(v))) return "element " + std::to_string(v) + " was lost; " + where(v) + history(v) + syncs();
        if (machines::machine_of(w, Id(v)) != root || machines::machine_of(own, Id(v)) != root)
            return "element " + std::to_string(v) + " left its tree, on the main node under " + std::to_string(w.parent(Id(v)).v) + " and on " +
                   members_[tree]->name + " under " + std::to_string(own.parent(Id(v)).v) + history(v);
        const Expect& e = expect_[v];
        if (w.parent(Id(v)).v != e.parent)
            return "element " + std::to_string(v) + " is under " + std::to_string(w.parent(Id(v)).v) + " on the main node, not " + std::to_string(e.parent) + "; " +
                   where(v) + history(v);
        if (note_of(w, Id(v)) != e.note)
            return "element " + std::to_string(v) + " holds " + std::to_string(note_of(w, Id(v))) + " on the main node, not " + std::to_string(e.note) + "; " + where(v) +
                   history(v);
        const Shape* s = w.get<Shape>(Id(v));
        if (bool(s) != e.shaped || (s && !(s->outline == e.shape)))
            return "element " + std::to_string(v) + "'s outline on the main node is not the one last written and taken; " + where(v) + history(v);
    }
    return {};
}

// Reports a seed that runs far longer than any should, so a hang names its seed.
class Watchdog {
public:
    explicit Watchdog(int64_t limit_ms) : limit_ms_(limit_ms), thread_([this] { watch(); }) {}
    ~Watchdog() {
        stop_.store(true);
        thread_.join();
    }
    void begin(uint64_t seed) {
        seed_.store(seed);
        since_.store(now_ms());
    }

private:
    void watch() {
        while (!stop_.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            if (now_ms() - since_.load() > limit_ms_) {
                const std::string what = "sim seed " + std::to_string(seed_.load()) + " hung; replay: DV_SIM_SEED=" + std::to_string(seed_.load());
                std::fprintf(stderr, "%s\n", what.c_str());
                if (const std::string out = env_text("DV_SIM_OUT"); !out.empty()) std::ofstream(out, std::ios::app) << what << "\n";
                std::abort();
            }
        }
    }
    int64_t limit_ms_;
    std::atomic<bool> stop_{false};
    std::atomic<uint64_t> seed_{0};
    std::atomic<int64_t> since_{now_ms()};
    std::thread thread_;
};

TEST_CASE("sync sim: seeded runs of the main node and machines changing the machines' trees at once under drops, reconnects and restarts keep every invariant") {
    const uint64_t one = env_number("DV_SIM_SEED", 0);
    const uint64_t first = one ? one : env_number("DV_SIM_FIRST", 1);
    const uint64_t seeds = one ? 1 : env_number("DV_SIM_SEEDS", 3);
    const uint64_t seconds = one ? 0 : env_number("DV_SIM_SECONDS", 0);
    const bool log = !env_text("DV_SIM_LOG").empty();
    Watchdog watchdog(int64_t(env_number("DV_SIM_HANG", 300)) * 1000);
    const int64_t until = now_ms() + int64_t(seconds) * 1000;
    uint64_t ran = 0;
    size_t bytes_gone = 0;
    const std::string log_dir = env_text("DV_SIM_LOGDIR");
    std::vector<std::string> failures;
    const int64_t began = now_ms();
    // A failing seed is kept with its replay command and the run goes on, so one run finds every failure in its time.
    for (uint64_t seed = first; seconds ? now_ms() < until : ran < seeds; ++seed, ++ran) {
        watchdog.begin(seed);
        ScratchDir dir;
        std::string failure;
        {
            Sim sim(seed, dir.path, log);
            failure = sim.run();
            bytes_gone += sim.bytes_gone();
            if (!failure.empty() && !log_dir.empty()) {
                std::filesystem::create_directories(log_dir);
                std::ofstream out(log_dir + "/sim-" + std::to_string(seed) + ".log");
                out << "sim seed " << seed << ": " << failure << "\n";
                for (const std::string& line : sim.full_log()) out << line << "\n";
            }
            if (!failure.empty() && !log) {
                for (const std::string& line : sim.faults()) std::printf("sim %llu fault at %s\n", (unsigned long long)seed, line.c_str());
                for (const std::string& line : sim.recent()) std::printf("sim %llu %s\n", (unsigned long long)seed, line.c_str());
            }
        }
        if (!failure.empty()) {
            const std::string what = "sim seed " + std::to_string(seed) + ": " + failure + "; replay: DV_SIM_SEED=" + std::to_string(seed) +
                                     " DV_SIM_LOG=1 dv_quic_tests -tc='sync sim: seeded*'";
            std::printf("%s\n", what.c_str());
            if (const std::string out = env_text("DV_SIM_OUT"); !out.empty()) std::ofstream(out, std::ios::app) << what << "\n";
            failures.push_back(what);
        }
    }
    std::printf("sync sim: %llu seeds from %llu in %.1f s; %zu failed; %zu machine changes refused because the machine no longer had their bytes\n",
                (unsigned long long)ran, (unsigned long long)first, double(now_ms() - began) / 1000, failures.size(), bytes_gone);
    for (const std::string& what : failures) FAIL_CHECK(what);
}

TEST_CASE("sync join: a machine joins a tree of 100k elements over a link that keeps dropping, with changes made meanwhile on both sides, and ends holding the main node's copy") {
    constexpr int kElements = 100000;
    Machine main;
    {
        ServerNamespace in_server;
        Start server;
        server.listen = profile().server_host + ":0";
        main = main_with_types(std::move(server));
    }
    World& w = *main.world;
    // The machine meets the main node once, so its element is there, and goes.
    Start first;
    first.listen = profile().client_host + ":0";
    Machine x = joining("n4-big", dv::MachineKind::IPad, main, std::move(first));
    Forest forest{main, {&x}};
    const Id xe = join(forest, x);
    forest.machines.clear();
    x.stop();

    // A parent for every ten.
    std::vector<Id> leaves;
    Id group;
    for (int i = 0; i < kElements; ++i) {
        const Id id = w.create(i % 10 ? group : xe);
        REQUIRE(id);
        w.set(id, Note{i});
        if (i % 10) leaves.push_back(id);
        else group = id;
    }
    w.step();

    Start again;
    again.listen = profile().client_host + ":0";
    x = joining("n4-big", dv::MachineKind::IPad, main, std::move(again));
    forest.machines.push_back(&x);
    std::mt19937_64 rng(7);
    int breaks = 0, steps = 0, joined_at = -1, broke_at = 0, breaks_in_join = 0;
    const int64_t began = now_ms();
    int64_t join_ms = 0;
    std::vector<Id> theirs;
    const bool held = wait_until(
        [&] {
            ++steps;
            if (steps % 7 == 0) w.set(leaves[rng() % leaves.size()], Note{-steps});
            if (steps % 11 == 0) {
                const size_t at = rng() % leaves.size();
                w.destroy(leaves[at]);
                leaves.erase(leaves.begin() + long(at));
            }
            if (steps % 13 == 0) leaves.push_back(make(w, xe, -steps));
            if (joined_at >= 0 && steps % 17 == 0) theirs.push_back(make(*x.world, xe, steps));
            // The first break comes while the join is under way, the others every 150 steps.
            if (breaks < 8 && ((joined_at < 0 && !breaks) || steps - broke_at >= 150))
                if (const Id end = machines::end_to(w, kMainMachine, xe); end && up(w, kMainMachine, xe) &&
                                                                          QuicStackTesting::break_connection(*main.stack, main.network->link_of(end))) {
                    ++breaks;
                    breaks_in_join += joined_at < 0;
                    broke_at = steps;
                }
            forest.run(1);
            if (joined_at < 0 && x.sync->joined() && main.sync->joined(xe)) {
                joined_at = steps;
                join_ms = now_ms() - began;
            }
            return joined_at >= 0 && steps - joined_at > 300 && breaks >= 3;
        },
        int(240000 * kSlowdown));
    REQUIRE(held);
    std::printf("SYNC big_join [%s] join_ms=%lld join_steps=%d breaks_in_join=%d breaks=%d\n", profile().tag.c_str(), (long long)join_ms, joined_at,
                breaks_in_join, breaks);
    CHECK(breaks_in_join >= 1);
    Diff d;
    const bool same = forest.until([&] { return (d = compare(w, *x.world, xe)).none(); }, int(60000 * kSlowdown));
    INFO(d.text());
    CHECK(same);
    CHECK(tree_in(*x.world, xe).size() > size_t(kElements * 9 / 10));
    for (Id id : theirs) CHECK(w.alive(id));
}

} // namespace
} // namespace quic_test
