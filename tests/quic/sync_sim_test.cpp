// Seeded runs of the forest on real stacks: the main node and machines change the machines' trees at once under drops, reconnects and restarts; once quiet, every tree matches.
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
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
    // Elements loose on the main node, outside every tree, after a delete it took over a change below it it had forgotten in its restart.
    size_t orphans() const { return orphans_; }
    // Ties with a main-node change from before its restart, which it no longer knows of, so either side's may stand.
    size_t forgotten_ties() const { return forgotten_ties_; }
    // Every note and every change of where an element is and what it holds on each side, for a failure's whole story.
    const std::vector<std::string>& full_log() const { return full_; }
    // Payloads gone with the world of the machine that made them, which started again before the main node had them (user 12-20: accepted).
    size_t lost_payloads() const { return lost_counted_.size(); }

private:
    struct Member {
        size_t index = 0;
        std::string name, session;
        std::unique_ptr<UdpRelay> relay;
        Machine m;
        Id element;
        int64_t open_at = 0;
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
        w.on_error = [this, side, main = &w == main_.world.get()](const std::string& m) {
            std::string line = side + " reports: " + m;
            if (const size_t at = m.find(" changed "); at != std::string::npos) line += " (" + std::to_string(std::strtoull(m.c_str() + at + 9, nullptr, 16)) + ")";
            note(line);
            if (const size_t at = m.find(" deleted "); main && at != std::string::npos && m.find("; kept") != std::string::npos) {
                const size_t to = m.find("change to "), holds = m.find("which holds ");
                const bool changed = to != std::string::npos;
                const size_t by = changed ? to + 10 : holds + 12;
                judge_refusal(std::strtoull(m.c_str() + at + 9, nullptr, 16), changed || holds != std::string::npos ? std::strtoull(m.c_str() + by, nullptr, 16) : 0, changed);
            }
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
    void start_member(Member& x, std::unique_ptr<World> world);
    std::string join_all();
    void edit(World& w, size_t tree);
    void fault(Member& x);
    void restart_main();
    void step();
    void watch();
    std::string unsettled(bool every);
    std::string quiet();
    std::string check();
    std::string value_rule(uint64_t v);
    bool kept(uint64_t v, bool& either);
    bool gone(uint64_t id, std::unordered_set<uint64_t>& seen);
    bool forgotten(uint64_t id);
    void judge_refusal(uint64_t v, uint64_t why, bool changed);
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
    size_t orphans_ = 0, forgotten_ties_ = 0;
    // Where each element was on each side as the last step ended, and what it held.
    std::vector<std::unordered_map<uint64_t, std::pair<uint64_t, int32_t>>> seen_;
    std::vector<std::string> full_;
    // Each value written: by the main node at its step, or by a machine with how far it had applied the main node's steps; each element's values in the order written.
    struct Write {
        bool main = false;
        uint64_t at = 0;
    };
    std::unordered_map<int32_t, Write> writes_;
    std::unordered_map<uint64_t, std::vector<int32_t>> wrote_;
    // The main node's steps of its changes to each element; how far a machine had applied as it last deleted one; what the main node deleted.
    std::unordered_map<uint64_t, std::vector<uint64_t>> main_changed_;
    std::unordered_map<uint64_t, uint64_t> machine_deleted_;
    // Which of a machine's delete edits took each element, the elements of one edit going in one step.
    std::unordered_map<uint64_t, uint64_t> delete_edit_;
    uint64_t delete_edits_ = 0;
    std::unordered_set<uint64_t> main_deleted_;
    // Every element the run made, the tree it was made in, every parent it ever had, every value written to it, and every element deleted.
    std::unordered_map<uint64_t, size_t> made_;
    std::vector<std::vector<uint64_t>> made_in_;
    std::unordered_map<uint64_t, std::unordered_set<uint64_t>> parents_;
    // Machine deletes the main node refused, each judged right as it refused it, and the first it refused wrongly.
    std::unordered_set<uint64_t> refused_;
    std::string wrong_refusal_;
    std::unordered_map<uint64_t, std::unordered_set<int32_t>> values_;
    std::unordered_set<uint64_t> deleted_;
    int32_t next_value_ = 1;
    std::deque<std::string> recent_, faults_;
    std::vector<std::string> all_;
    // When and where each value was written, each element deleted and each payload made.
    std::unordered_map<int32_t, std::string> written_;
    std::unordered_map<uint64_t, std::string> deleted_at_;
    std::map<std::pair<uint64_t, uint64_t>, std::string> payload_at_;
    // Which machine made each payload, and those that went with its world before the main node had them.
    std::unordered_map<dv::Hash128, size_t, dv::Hash128Hash> payload_by_;
    std::unordered_set<dv::Hash128, dv::Hash128Hash> lost_with_world_, lost_counted_;
};

void Sim::start_main(std::unique_ptr<World> world, const std::string& listen) {
    Start s;
    s.world = std::move(world);
    s.listen = listen;
    s.tune = kShortIdle;
    main_ = main_with_types(std::move(s));
    hear(*main_.world, "the main node");
    saver_ = std::make_unique<dv::save::Saver>(*main_.world, dir_ + "/main", kSimBoard);
}

void Sim::start_member(Member& x, std::unique_ptr<World> world) {
    Start s;
    s.world = std::move(world);
    s.sync.session_file = x.session;
    s.main_address = x.relay->address();
    s.tune = kShortIdle;
    x.m = joining(x.name, dv::MachineKind::IPad, main_, std::move(s));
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
    const uint64_t when = by_main ? w.step_number() : applied_of(*members_[tree]);
    auto wrote = [&](Id id, int32_t v) {
        writes_[v] = Write{by_main, when};
        wrote_[id.v].push_back(v);
        if (by_main) main_changed_[id.v].push_back(when);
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
        parents_[id.v].insert(parent.v);
        values_[id.v].insert(v);
        wrote(id, v);
        note(side_of(w) + ": create " + std::to_string(id.v) + " under " + std::to_string(parent.v) + " holding " + std::to_string(v) + stamp(w, tree));
    } else if (r < 42) {
        const Id target = mine[pick(mine.size())];
        std::vector<Id> below = tree_in(w, target);
        std::string ids;
        const uint64_t edit = ++delete_edits_;
        for (size_t i = below.size(); i-- > 0;) {
            deleted_.insert(below[i].v);
            deleted_at_[below[i].v] = at(w);
            if (by_main) main_deleted_.insert(below[i].v);
            else {
                machine_deleted_[below[i].v] = when;
                delete_edit_[below[i].v] = edit;
            }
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
        parents_[target.v].insert(parent.v);
        if (by_main) main_changed_[target.v].push_back(when);
        note(side_of(w) + ": move " + std::to_string(target.v) + " under " + std::to_string(parent.v) + stamp(w, tree));
    } else if (r < 90) {
        const Id target = mine[pick(mine.size())];
        const int32_t v = next_value_++;
        w.set(target, Note{v});
        written_[v] = at(w);
        values_[target.v].insert(v);
        wrote(target, v);
        note(side_of(w) + ": set " + std::to_string(target.v) + " to " + std::to_string(v) + stamp(w, tree));
    } else {
        const Id target = mine[pick(mine.size())];
        const std::vector<std::byte> data = bytes(200 + pick(20000), uint8_t(next_value_++));
        const dv::Hash128 h = w.payloads().put(data.data(), data.size(), w.step_number());
        w.set(target, Shape{h});
        payload_at_[{h.hi, h.lo}] = at(w);
        payload_by_[h] = by_main ? SIZE_MAX : tree;
        if (by_main) main_changed_[target.v].push_back(when);
        note(side_of(w) + ": payload of " + std::to_string(data.size()) + " bytes on " + std::to_string(target.v) + stamp(w, tree));
    }
}

// A fault on one machine: its link drops for a while or for longer than the idle time, its connection breaks, or its app starts again.
void Sim::fault(Member& x) {
    if (x.open_at) return;
    const uint64_t r = pick(10000);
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
        std::erase(forest_->machines, &x.m);
        start_member(x, x.m.leave());
        forest_->machines.push_back(&x.m);
        note(x.name + " starts again on its world", true);
    } else if (r < 92) {
        for (const auto& [h, by] : payload_by_)
            if (by == x.index && !main_.world->payloads().held(h, main_.world->step_number())) lost_with_world_.insert(h);
        x.m.sync->flush_storage();
        std::erase(forest_->machines, &x.m);
        x.m.stop();
        start_member(x, nullptr);
        forest_->machines.push_back(&x.m);
        note(x.name + " starts again without its world", true);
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
        x->session = dir_ + "/" + x->name + ".session";
        x->relay = std::make_unique<UdpRelay>(address_of(*main_.stack));
        start_member(*x, nullptr);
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
    }
    return check();
}

// What keeps the run from settling: the first thing found, or every one; a payload gone with its maker's world only counts.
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
        const Diff d = compare(*main_.world, *x->m.world, x->element);
        if (!d.none()) {
            found.push_back(x->name + "'s tree: " + d.text() + "; " + where(d.first.front()) + history(d.first.front()));
            if (!every) return found.front();
        }
        for (World* w : {main_.world.get(), x->m.world.get()})
            for (Id id : tree_in(*w, x->element)) {
                const Shape* s = w->get<Shape>(id);
                if (!s || w->payloads().held(s->outline, w->step_number())) continue;
                if (lost_with_world_.count(s->outline)) {
                    lost_counted_.insert(s->outline);
                    continue;
                }
                const auto made = payload_at_.find({s->outline.hi, s->outline.lo});
                found.push_back(x->name + "'s tree lacks a payload on " + std::to_string(id.v) + " on " + side_of(*w) + "; made " +
                                (made == payload_at_.end() ? std::string("nowhere this run saw") : made->second) + "; the main node holds it: " +
                                (main_.world->payloads().held(s->outline, main_.world->step_number()) ? "yes" : "no") + ", " + x->name + " holds it: " +
                                (x->m.world->payloads().held(s->outline, x->m.world->step_number()) ? "yes" : "no") + history(id.v));
                if (!every) return found.front();
            }
    }
    // A change held for its payloads is still on its way; one whose payload went with its maker's world goes at the hold's limit.
    if (const size_t n = main_.sync->held()) {
        found.push_back("the main node holds changes to " + std::to_string(n) + " elements for their payloads");
        if (!every) return found.front();
    }
    for (auto& x : members_)
        if (const size_t n = x->m.sync->held()) {
            found.push_back(x->name + " holds changes to " + std::to_string(n) + " elements for their payloads");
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

// How far a machine had applied the main node's steps as it changed something now, counted in the main node's run: none of a run it has not joined.
uint64_t Sim::applied_of(Member& x) {
    const uint64_t a = x.m.sync->main_step();
    return x.m.sync->run() == main_.sync->run() ? a : std::min(a, main_began_ ? main_began_ - 1 : uint64_t(0));
}

std::string Sim::stamp(World& w, size_t tree) {
    if (&w == main_.world.get()) return " (main step " + std::to_string(w.step_number()) + ")";
    return " (applied " + std::to_string(applied_of(*members_[tree])) + ")";
}

// The main node wins ties (user 12-20): a machine's delete is not taken when the main node changed the element after the machine's last step it had applied.
bool Sim::kept(uint64_t v, bool& either) {
    either = false;
    const auto by = machine_deleted_.find(v);
    if (main_deleted_.count(v) || by == machine_deleted_.end()) return false;
    bool keep = false;
    for (uint64_t step : main_changed_[v]) {
        if (step <= by->second) continue;
        // One the main node made before its restart it no longer knows of.
        if (main_began_ && step < main_began_) either = true;
        else keep = true;
    }
    if (keep) either = false;
    return keep;
}

// As the main node refuses a machine's delete, the one it names is the element or below it there, and holds a change the main node made after the machine's step and still knows of, or is not one that delete took.
void Sim::judge_refusal(uint64_t v, uint64_t why, bool changed) {
    const auto by = machine_deleted_.find(v);
    if (by == machine_deleted_.end()) return;
    bool right = false;
    for (Id u : tree_in(*main_.world, Id(v))) {
        if (u.v != why) continue;
        if (changed)
            for (uint64_t step : main_changed_[u.v]) right = right || (step > by->second && step >= main_began_);
        else if (const auto edit = delete_edit_.find(u.v); edit == delete_edit_.end() || edit->second != delete_edit_[v])
            right = true;
    }
    if (right) {
        refused_.insert(v);
        return;
    }
    if (wrong_refusal_.empty())
        wrong_refusal_ = "the main node refused the delete of " + std::to_string(v) + " by " + members_[made_[v]]->name + ", which had applied " + std::to_string(by->second) +
                         ", for " + std::to_string(why) + (changed ? ", with no change of its own to that since" : ", which that delete took") + "; " + where(v) +
                         history(v) + "; for " + std::to_string(why) + history(why).substr(2) + syncs();
}

// Whether a machine deleted the element, or a parent it ever had, before it had anything of the main node's run since its restart, so a change the main node forgot may have kept it.
bool Sim::forgotten(uint64_t id) {
    if (!main_began_) return false;
    std::unordered_set<uint64_t> seen;
    std::vector<uint64_t> up{id};
    for (size_t i = 0; i < up.size(); ++i) {
        if (!seen.insert(up[i]).second) continue;
        if (const auto by = machine_deleted_.find(up[i]); by != machine_deleted_.end() && by->second < main_began_) return true;
        for (uint64_t p : parents_[up[i]]) up.push_back(p);
    }
    return false;
}

// An element is gone legitimately once it, or any parent it ever had, was deleted and not kept.
bool Sim::gone(uint64_t id, std::unordered_set<uint64_t>& seen) {
    bool either = false;
    if (deleted_.count(id)) {
        const bool keep = kept(id, either);
        const bool stayed = main_.world->alive(Id(id)) && (either || (refused_.count(id) && !main_deleted_.count(id)));
        if (!keep && !stayed) return true;
    }
    if (!seen.insert(id).second) return false;
    for (uint64_t p : parents_[id])
        if (gone(p, seen)) return true;
    return false;
}

std::string Sim::check() {
    World& w = *main_.world;
    if (!wrong_refusal_.empty()) return wrong_refusal_;
    for (const auto& [v, tree] : made_) {
        // Nothing is left loose on the main node: a delete is not taken over a change below it, unless the main node made that before its restart and forgot it.
        if (w.alive(Id(v)) && !in_some_tree(w, Id(v))) {
            if (forgotten(v)) {
                ++orphans_;
                continue;
            }
            return "element " + std::to_string(v) + " is loose on the main node, outside every tree; " + where(v) + history(v) + syncs();
        }
        std::unordered_set<uint64_t> seen;
        if (gone(v, seen)) continue;
        World& own = *members_[tree]->m.world;
        if (!w.alive(Id(v)) || !own.alive(Id(v))) return "element " + std::to_string(v) + " was lost; " + where(v) + history(v) + syncs();
        const Id root = members_[tree]->element;
        if (machines::machine_of(w, Id(v)) != root || machines::machine_of(own, Id(v)) != root)
            return "element " + std::to_string(v) + " left its tree, on the main node under " + std::to_string(w.parent(Id(v)).v) + " and on " +
                   members_[tree]->name + " under " + std::to_string(own.parent(Id(v)).v) + history(v);
        const int32_t value = note_of(w, Id(v));
        if (!values_[v].count(value)) return "element " + std::to_string(v) + " holds " + std::to_string(value) + ", which no side wrote to it";
    }
    for (uint64_t v : deleted_) {
        if (w.alive(Id(v)) && !in_some_tree(w, Id(v))) continue;
        bool either = false;
        const bool keep = kept(v, either);
        forgotten_ties_ += either;
        if (either) continue;
        if (keep) {
            if (!w.alive(Id(v)))
                return "element " + std::to_string(v) + ", which the main node changed after " + members_[made_[v]]->name + " deleted it having applied " +
                       std::to_string(machine_deleted_[v]) + ", is not on the main node; " + where(v) + history(v) + syncs();
            continue;
        }
        // Refused for a change below it, judged as the main node refused it.
        if (w.alive(Id(v)) && refused_.count(v) && !main_deleted_.count(v)) continue;
        if (w.alive(Id(v))) {
            const int32_t value = note_of(w, Id(v));
            const auto by = written_.find(value);
            return "deleted element " + std::to_string(v) + " (deleted at " + deleted_at_[v] + ") is back on the main node under " + std::to_string(w.parent(Id(v)).v) +
                   ", holding " + std::to_string(value) + (by == written_.end() ? std::string() : " written at " + by->second) + "; " + where(v) + history(v) +
                   (w.parent(Id(v)) ? "; its parent's" + history(w.parent(Id(v)).v).substr(5) : std::string());
        }
        for (auto& x : members_)
            if (x->m.world->alive(Id(v)) && machines::machine_of(*x->m.world, Id(v)) == x->element)
                return "deleted element " + std::to_string(v) + " is back on " + x->name + history(v);
    }
    for (const auto& [v, tree] : made_)
        if (w.alive(Id(v)) && in_some_tree(w, Id(v)))
            if (std::string e = value_rule(v); !e.empty()) return e;
    return {};
}

// The main node wins ties (user 12-20): its last value stands unless the machine wrote once it had it; a machine's stands unless the main node wrote after the machine's last step it had applied, and its later ones were each refused so.
std::string Sim::value_rule(uint64_t v) {
    const int32_t value = note_of(*main_.world, Id(v));
    const auto shown = writes_.find(value);
    if (shown == writes_.end()) return {};
    const std::vector<int32_t>& order = wrote_[v];
    int32_t last_main = kNone;
    for (int32_t x : order)
        if (writes_[x].main) last_main = x;
    auto said = [&](int32_t x) { return std::to_string(x) + " (" + written_[x] + ", " + (writes_[x].main ? "main step " : "applied ") + std::to_string(writes_[x].at) + ")"; };
    auto story = [&] { return "; " + where(v) + history(v); };
    if (shown->second.main) {
        if (value != last_main) return "element " + std::to_string(v) + " holds the main node's " + said(value) + " over its later " + said(last_main) + story();
        for (int32_t x : order)
            if (!writes_[x].main && writes_[x].at >= shown->second.at)
                return "element " + std::to_string(v) + " holds the main node's " + said(value) + " though the machine wrote " + said(x) + " once it had it" + story();
        return {};
    }
    // A main-node change from before its restart it no longer knows of may lose.
    auto ties = [&](uint64_t applied, bool& either) {
        bool tie = false;
        for (int32_t x : order)
            if (writes_[x].main && writes_[x].at > applied) {
                if (main_began_ && writes_[x].at < main_began_) either = true;
                else tie = true;
            }
        return tie;
    };
    bool either = false;
    if (ties(shown->second.at, either))
        return "element " + std::to_string(v) + " holds the machine's " + said(value) + " though the main node wrote after it" + story();
    bool after = false;
    for (int32_t x : order) {
        if (x == value) {
            after = true;
            continue;
        }
        if (!after || writes_[x].main) continue;
        bool refused_either = false;
        if (!ties(writes_[x].at, refused_either) && !refused_either)
            return "element " + std::to_string(v) + " holds the machine's " + said(value) + " though it wrote " + said(x) + " later with no tie" + story();
        either = either || refused_either;
    }
    forgotten_ties_ += either;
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
    size_t orphans = 0, lost = 0, forgotten = 0;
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
            orphans += sim.orphans();
            lost += sim.lost_payloads();
            forgotten += sim.forgotten_ties();
            if (!failure.empty() && !log_dir.empty()) {
                std::filesystem::create_directories(log_dir);
                std::ofstream out(log_dir + "/sim-" + std::to_string(seed) + ".log");
                out << "sim seed " << seed << ": " << failure << "\n";
                for (const std::string& line : sim.full_log()) out << line << "\n";
            }
            if (sim.lost_payloads()) std::printf("sim %llu: %zu payloads went with their maker's world\n", (unsigned long long)seed, sim.lost_payloads());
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
    std::printf("sync sim: %llu seeds from %llu in %.1f s; %zu failed; %zu payloads went with their maker's world (accepted); %zu elements loose on the main "
                "node after its restart; %zu ties with a main-node change from before its restart\n",
                (unsigned long long)ran, (unsigned long long)first, double(now_ms() - began) / 1000, failures.size(), lost, orphans, forgotten);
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
