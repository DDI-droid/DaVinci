// Seeded simulation of a board under faults; DV_SIM_SEED replays one seed, DV_TRACE=id logs where an element is held.
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <random>
#include <set>
#include <sstream>
#include <thread>

#include "session_rig.hpp"

namespace {

uint64_t env_or(const char* name, uint64_t fallback) {
    const char* v = std::getenv(name);
    return v && *v ? std::strtoull(v, nullptr, 10) : fallback;
}

std::string replay(uint64_t seed) {
    std::string flag = env_or("DV_SIM_OWNERSHIP", 0) ? "DV_SIM_OWNERSHIP=1 " : "";
    return "replay: " + flag + "DV_SIM_SEED=" + std::to_string(seed) + " ./build/tests/dv_tests -tc='simulation*'\n";
}

std::string scratch_root() { return std::filesystem::exists("/dev/shm") ? "/dev/shm" : std::filesystem::temp_directory_path().string(); }

struct SimDir {
    std::string path;
    SimDir() {
        std::string tmpl = scratch_root() + "/dvsim-XXXXXX";
        std::vector<char> buf(tmpl.begin(), tmpl.end());
        buf.push_back(0);
        path = mkdtemp(buf.data());
    }
    ~SimDir() { std::filesystem::remove_all(path); }
};

void replace_dir(const std::string& from, const std::string& to) {
    std::filesystem::remove_all(to);
    std::filesystem::copy(from, to, std::filesystem::copy_options::recursive);
}

// One seeded run. Every choice comes from the seed, so a failing run replays exactly.
struct Sim {
    struct Pad {
        uint64_t key = 0;
        std::unique_ptr<World> w;
        std::unique_ptr<Client> c;
        std::unique_ptr<save::Saver> saver;
        std::shared_ptr<SimWire> wire;
        std::string storage, world_dir, checkpoint;
        bool has_checkpoint = false;
        Id pen;
        int online_since = -1, pen_from = -1, pen_last = -1, fast_since = 0;
        std::set<uint64_t> requests;
        std::map<uint32_t, int> decided;
        // How many of each element's writes its world had published, and the last checkpoint holds.
        std::map<uint64_t, size_t> published, saved;
        // Elements of its last big step, deleted whole by the next.
        std::vector<Id> bulk;
    };

    uint64_t seed;
    std::mt19937_64 rng;
    SimDir dir;
    Timing t;
    std::unique_ptr<World> node;
    std::unique_ptr<Server> server;
    std::unique_ptr<save::Saver> saver;
    bool node_checkpoint = false;
    uint64_t node_durable = 0;
    std::vector<Pad> pads;
    std::set<uint64_t> final_deletes, recent_deletes, pens;
    std::set<std::pair<uint64_t, uint64_t>> lost_payloads;
    std::map<uint32_t, int> node_decided;
    std::map<uint32_t, uint16_t> request_from;
    std::vector<std::string> log;
    std::string failure;
    int tick = 0, node_up_since = 0;
    std::atomic<int>* beat = nullptr;
    // The session layer runs by default; requests, takes and moves (rebuilt in stage 2) only with DV_SIM_OWNERSHIP=1.
    bool ownership_on = env_or("DV_SIM_OWNERSHIP", 0) != 0;
    uint32_t next_value = 1;
    // Each element's Note values in the order written (unique, so the final value names the write that won), and the oldest it may be.
    std::map<uint64_t, std::vector<uint32_t>> written;
    std::map<uint64_t, size_t> oldest, node_published, node_saved;
    // What the node held after each step its disk may not have yet, so a crash keeps only what was durable.
    std::map<uint64_t, std::map<uint64_t, size_t>> node_published_at;
    std::set<uint64_t> may_vanish, unchecked, owner_deleted;
    bool lockstep = true;
    static constexpr int kQuietTicks = 160, kSettleBy = 120, kJoinTicks = 60;

    explicit Sim(uint64_t s) : seed(s), rng(s) {
        t.state_ticks = 3;
        t.summary_every = 4;
        t.frame_budget = 16 << 10;
        t.link_backlog = 64 << 10;
        t.bulk_budget = 32 << 10;
        t.chunk_bytes = 8 << 10;
        t.range_bytes = 4 << 10;
        t.pull_wait = 6;
        t.hold_limit = 60;
        t.catch_up_steps = 120 + rng() % 400;
        start_node(nullptr);
        Id root = node->create();
        node->set(root, Root{});
        node->set(root, StepRate{60});
        int n = 2 + int(rng() % 2);
        for (int i = 0; i < n; ++i) add_pad();
        join_all();
    }

    // Pads join before the run, the saver flushed each tick so first pairings land on the same tick every replay.
    void join_all() {
        auto all = [&] {
            for (size_t i = 0; i < pads.size(); ++i)
                if (!joined(i)) return false;
            return true;
        };
        for (int k = 0; k < kJoinTicks && !all(); ++k) {
            step_all();
            saver->flush();
        }
        if (!all()) fail("the pads did not join within " + std::to_string(kJoinTicks) + " ticks of the start");
    }

    int pick(int n) { return n ? int(rng() % uint64_t(n)) : 0; }
    bool chance(int percent) { return int(rng() % 100) < percent; }
    void note(const std::string& s) { log.push_back(std::to_string(tick) + ": " + s); }

    void start_node(std::unique_ptr<World> loaded) {
        node = loaded ? std::move(loaded) : World::create(0, size_t(1) << 30);
        node->payloads().backing = save::payload_reader(dir.path + "/node");
        server = std::make_unique<Server>(*node, 1, t);
        register_types(*node);
        node->component<save::NotSaved>(Storage::Sparse, kTypeNoSave);
        server->request_policy = [this](World&, const RequestView& v) { return decide(node_decided, "the node", v); };
        save::Config cfg;
        cfg.sync_every = 1u << 30;
        cfg.snapshot_every = 1u << 30;
        saver = std::make_unique<save::Saver>(*node, dir.path + "/node", 1, cfg);
        node->on_publish([this](World&, std::span<const Change>, std::span<const LoggedOp> ops) {
            for (const LoggedOp& o : ops)
                if (o.op.op == Op::Destroy) recent_deletes.insert(o.op.id.v);
        });
        node_up_since = tick;
    }

    // Each request carries its own value; an owner's write that later took that value is not the request again.
    bool decide(std::map<uint32_t, int>& seen, const std::string& who, const RequestView& v) {
        if (v.op == ReqOp::Set && v.size == sizeof(ss::Note)) {
            ss::Note n;
            std::memcpy(&n, v.data, sizeof(n));
            auto from = request_from.find(n.color);
            if (from != request_from.end() && from->second == v.requester && ++seen[n.color] > 1)
                fail("request " + std::to_string(n.color) + " decided twice by " + who);
        }
        return true;
    }

    void fail(const std::string& why) {
        if (failure.empty()) failure = why;
    }

    // An owner's Note write the oracle follows; elements the node may drop on a crash and pens are left out.
    void write_note(World& w, Id e) {
        uint32_t v = next_value++;
        w.set(e, ss::Note{float(v), 0});
        if (e.v == traced()) note("write " + std::to_string(v) + " on device " + std::to_string(w.device()));
        if (ownership_on || pens.count(e.v) || unchecked.count(e.v) || (bound_on<save::NotSaved>(w) && w.has<save::NotSaved>(e))) return;
        auto& list = written[e.v];
        list.push_back(v);
        oldest[e.v] = list.size() - 1;
    }

    static uint64_t traced() {
        static const uint64_t id = env_or("DV_TRACE", 0);
        return id;
    }

    void forget_writes(Id e) {
        written.erase(e.v);
        oldest.erase(e.v);
    }

    // An id no copy anywhere still holds may be given out again after crashes; its history starts over.
    Id created(Id e) {
        forget_writes(e);
        may_vanish.erase(e.v);
        unchecked.erase(e.v);
        return e;
    }

    // After its owner lost what it had not saved, an element may hold any write since the last save, or vanish if made after it.
    void lose_unsaved(uint16_t device, const std::map<uint64_t, size_t>* saved) {
        for (auto& [v, list] : written) {
            if (Id(v).device() != device) continue;
            if (saved && saved->count(v)) {
                oldest[v] = std::min(oldest[v], saved->at(v));
                if (v == traced()) note("saved write " + std::to_string(saved->at(v)) + ", oldest now " + std::to_string(oldest[v]));
                continue;
            }
            oldest[v] = 0;
            may_vanish.insert(v);
        }
    }

    // Which write of each of device's elements a world holds now.
    // Known limit of the crash rule: an owner's delete its crash undid races writes made since; such elements are not followed.
    void forget_rewound_deletes(World& w) {
        for (uint64_t v : owner_deleted)
            if (Id(v).device() == w.device() && w.alive(Id(v))) {
                unchecked.insert(v);
                forget_writes(Id(v));
            }
    }

    std::map<uint64_t, size_t> held_writes(World& w, uint16_t device) {
        std::map<uint64_t, size_t> out;
        if (!bound_on<ss::Note>(w)) return out;
        for (auto& [v, list] : written) {
            const ss::Note* n = Id(v).device() == device && w.alive(Id(v)) ? w.get<ss::Note>(Id(v)) : nullptr;
            auto it = n ? std::find(list.begin(), list.end(), uint32_t(n->size)) : list.end();
            if (it != list.end()) out[v] = size_t(it - list.begin());
        }
        return out;
    }

    void add_pad() {
        Pad p;
        p.key = 7000 + pads.size();
        size_t i = pads.size();
        p.storage = dir.path + "/pad" + std::to_string(i) + "/c";
        p.world_dir = dir.path + "/pad" + std::to_string(i) + "/w";
        p.checkpoint = dir.path + "/pad" + std::to_string(i) + "/ckpt";
        std::filesystem::create_directories(dir.path + "/pad" + std::to_string(i));
        pads.push_back(std::move(p));
        fresh_world(i);
        connect(i);
    }

    void open_pad(size_t i, std::unique_ptr<World> w) {
        Pad& p = pads[i];
        p.c.reset();
        p.saver.reset();
        p.w = std::move(w);
        p.w->payloads().backing = save::payload_reader(p.world_dir);
        p.c = std::make_unique<Client>(*p.w, p.key, t, p.storage);
        save::Config cfg;
        cfg.sync_every = 1u << 30;
        cfg.snapshot_every = 1u << 30;
        p.saver = std::make_unique<save::Saver>(*p.w, p.world_dir, 1, cfg);
        p.c->request_policy = [this, i](World&, const RequestView& v) { return decide(pads[i].decided, "pad" + std::to_string(i), v); };
        p.requests.clear();
        p.decided.clear();
        p.pen = Id{};
        p.online_since = -1;
    }

    void fresh_world(size_t i) {
        Pad& p = pads[i];
        if (p.w) lose_payloads(*p.w, int(i), "");
        if (p.c && p.c->device() != kNodeDevice) lose_unsaved(p.c->device(), nullptr);
        p.c.reset();
        p.saver.reset();
        std::filesystem::remove_all(p.storage);
        std::filesystem::remove_all(p.world_dir);
        p.has_checkpoint = false;
        p.bulk.clear();
        open_pad(i, World::create(0, size_t(1) << 30));
    }

    void connect(size_t i) {
        Pad& p = pads[i];
        if (p.wire) p.wire->cut();
        p.wire = std::make_shared<SimWire>();
        server->attach(std::make_unique<SimEnd>(p.wire, true));
        p.c->connect(std::make_unique<SimEnd>(p.wire, false));
        p.online_since = tick;
    }

    void disconnect(size_t i) {
        Pad& p = pads[i];
        p.c->disconnect();
        if (p.wire) p.wire->cut();
        p.online_since = -1;
    }

    bool joined(size_t i) { return pads[i].c->joined() && pads[i].online_since >= 0; }

    // Whether the board has given this world the type yet; asking does not register it.
    template <class T> bool bound_on(World& w) {
        TypeId t = w.store().find_type(Reflect<T>::name);
        return t != kNoType && !unbound(t);
    }

    template <class T> std::vector<Id> with(World& w) {
        std::vector<Id> out;
        if (!bound_on<T>(w)) return out;
        w.query<const T>().each([&](Id id, const T&) {
            if (!is_override(w, id)) out.push_back(id);
        });
        return out;
    }

    std::vector<Id> elements(World& w, bool with_note) {
        std::vector<Id> out = with<ss::Note>(w);
        if (!with_note) {
            std::vector<Id> outlines = with<ss::Outline>(w);
            out.insert(out.end(), outlines.begin(), outlines.end());
        }
        return out;
    }

    bool is_override(World& w, Id id) { return &w == node.get() && node->has<OverrideOf>(id); }

    Id any_of(const std::vector<Id>& ids) { return ids.empty() ? Id{} : ids[size_t(pick(int(ids.size())))]; }

    // An element this world owns that no pen streams, or none.
    Id own_still(World& w, const std::vector<Id>& ids) {
        Id e = any_of(ids);
        return e && w.owns(e) && !pens.count(e.v) ? e : Id{};
    }

    // Fresh bytes, or grow_from's bytes with more after them, so the receiver may take only the new part.
    Hash128 new_payload(World& w, Hash128 grow_from) {
        constexpr size_t kGrowLimit = size_t(1) << 20;
        std::vector<uint32_t> data;
        const auto* old = grow_from ? w.payloads().get(grow_from) : nullptr;
        if (old && old->size() < kGrowLimit && chance(50)) {
            data.resize(old->size() / 4);
            std::memcpy(data.data(), old->data(), data.size() * 4);
        }
        size_t more = size_t(4 << 10) + size_t(pick(32 << 10));
        for (size_t k = 0; k < more; ++k) data.push_back(uint32_t(rng()));
        return w.payloads().put(data.data(), data.size() * 4, w.step_number());
    }

    // A parent for e that is neither e nor under it, or the board itself.
    Id new_parent(World& w, Id e, const std::vector<Id>& ids) {
        Id p = chance(30) ? Id{} : any_of(ids);
        for (Id a = p; a; a = w.parent(a))
            if (a == e || pens.count(a.v)) return Id{};
        return p;
    }

    void request(size_t i, Id e) {
        uint32_t v = next_value++;
        uint64_t req = pads[i].w->set(e, ss::Note{float(v), v});
        if (req) pads[i].requests.insert(req);
        request_from[v] = pads[i].c->device();
        note("pad" + std::to_string(i) + " request " + std::to_string(req) + " on " + std::to_string(e.v) + " value " + std::to_string(v));
    }

    void move_or_take(World& w, const std::string& who, Id e) {
        if (!e || pens.count(e.v)) return;
        if (w.owns(e) && !pads.empty()) {
            uint16_t to = pads[size_t(pick(int(pads.size())))].c->device();
            if (to && to != w.device()) w.move_to(e, to);
            note(who + " move " + std::to_string(e.v));
        } else if (!w.owns(e)) {
            w.take(e);
            note(who + " take " + std::to_string(e.v));
        }
    }

    void change_outline(World& w, const std::string& who) {
        Id e = own_still(w, with<ss::Outline>(w));
        if (!e) return;
        w.set(e, ss::Outline{new_payload(w, w.get<ss::Outline>(e)->points)});
        note(who + " outline " + std::to_string(e.v));
    }

    void reparent(World& w, const std::string& who, const std::vector<Id>& ids) {
        Id e = own_still(w, ids);
        if (!e) return;
        Id p = new_parent(w, e, ids);
        if (p == w.parent(e)) return;
        w.set_parent(e, p);
        note(who + " reparent " + std::to_string(e.v) + " under " + std::to_string(p.v));
    }

    void remove_outline(World& w, const std::string& who) {
        Id e = own_still(w, with<ss::Outline>(w));
        if (!e) return;
        w.remove<ss::Outline>(e);
        note(who + " remove outline " + std::to_string(e.v));
    }

    void remove_note(World& w, const std::string& who, const std::vector<Id>& ids) {
        Id e = own_still(w, ids);
        if (!e) return;
        unchecked.insert(e.v);
        forget_writes(e);
        w.remove<ss::Note>(e);
        note(who + " remove note " + std::to_string(e.v));
    }

    // More writes in one step than a link may hold unsent, then as many deletes.
    void big_step(size_t i) {
        Pad& p = pads[i];
        World& w = *p.w;
        std::string who = "pad" + std::to_string(i);
        if (!bound_on<ss::Path>(w)) return;
        if (!p.bulk.empty()) {
            for (Id e : p.bulk)
                if (w.alive(e) && w.owns(e) && w.kids(e).empty()) {
                    w.destroy(e);
                    may_vanish.insert(e.v);
                }
            p.bulk.clear();
            note(who + " big delete");
            return;
        }
        int n = 30 + pick(50);
        for (int k = 0; k < n; ++k) {
            ss::Path path{1024, {}};
            for (float& f : path.pts) f = float(rng() % 100000);
            Id e = created(w.create());
            w.set(e, path);
            p.bulk.push_back(e);
        }
        p.fast_since = tick;
        note(who + " big step " + std::to_string(n));
    }

    Id viewer_of_any_pad() {
        uint16_t d = pads[size_t(pick(int(pads.size())))].c->device();
        return d == kNodeDevice ? Id{} : server->viewer_of(d);
    }

    void audience(Id e) {
        if (!e) return;
        if (node->has<Audience>(e) && chance(50)) {
            node->remove<Audience>(e);
            note("node audience off " + std::to_string(e.v));
            return;
        }
        Id viewer = viewer_of_any_pad();
        if (!viewer) return;
        bool only = chance(50);
        node->set(e, Audience{sorted_list(*node, {viewer.v}), only ? AudienceMode::Only : AudienceMode::Except});
        note("node audience " + std::string(only ? "only " : "except ") + std::to_string(viewer.v) + " on " + std::to_string(e.v));
    }

    // One viewer's own value for a node element, made, changed or ended.
    void override_value(Id e) {
        if (!e) return;
        Id viewer = viewer_of_any_pad();
        if (!viewer) return;
        Id existing;
        node->query<const OverrideOf>().each([&](Id o, const OverrideOf& of) {
            if (of.target == e && of.viewer == viewer) existing = o;
        });
        if (existing && chance(40)) {
            node->destroy(existing);
            note("node override ends " + std::to_string(existing.v));
            return;
        }
        Id o = existing ? existing : created(node->create());
        node->set(o, OverrideOf{e, viewer});
        node->set(o, ss::Note{float(next_value++), 0});
        note("node override " + std::to_string(o.v) + " of " + std::to_string(e.v) + " for " + std::to_string(viewer.v));
    }

    void step_rate() {
        Id r = root(*node);
        if (!r) return;
        float hz = float(30 << pick(3));
        node->set(r, StepRate{hz});
        note("node step rate " + std::to_string(int(hz)));
    }

    void pad_op(size_t i) {
        World& w = *pads[i].w;
        if (!bound_on<ss::Note>(w)) return;
        std::vector<Id> all = elements(w, true);
        std::string who = "pad" + std::to_string(i);
        int op = pick(100);
        if (op < 22) {
            Id parent = chance(30) ? any_of(all) : Id{};
            if (parent && pens.count(parent.v)) parent = Id{};
            Id e = created(w.create(parent));
            if (chance(15) && bound_on<save::NotSaved>(w)) w.add<save::NotSaved>(e);
            write_note(w, e);
            note(who + " create " + std::to_string(e.v));
        } else if (op < 42) {
            Id e = any_of(all);
            if (!e || pens.count(e.v)) return;
            if (w.owns(e)) write_note(w, e);
            else if (ownership_on) request(i, e);
        } else if (op < 52) {
            Id e = own_still(w, all);
            if (!e || !w.kids(e).empty()) return;
            w.destroy(e);
            may_vanish.insert(e.v);
            owner_deleted.insert(e.v);
            note(who + " delete " + std::to_string(e.v));
        } else if (op < 58) {
            if (ownership_on) move_or_take(w, who, any_of(all));
        } else if (op < 62) {
            if (!bound_on<ss::Outline>(w)) return;
            Id e = created(w.create());
            w.set(e, ss::Outline{new_payload(w, {})});
            note(who + " payload " + std::to_string(e.v));
        } else if (op < 67) {
            change_outline(w, who);
        } else if (op < 71) {
            reparent(w, who, all);
        } else if (op < 74) {
            remove_outline(w, who);
        } else if (op < 75) {
            remove_note(w, who, all);
        } else if (op < 76 && chance(25)) {
            big_step(i);
        }
    }

    void node_op() {
        std::vector<Id> all = elements(*node, true);
        int op = pick(100);
        if (op < 25) {
            Id e = created(node->create());
            write_note(*node, e);
            note("node create " + std::to_string(e.v));
        } else if (op < 45) {
            if (Id e = own_still(*node, all)) write_note(*node, e);
        } else if (op < 55) {
            Id e = own_still(*node, all);
            if (!e || !node->kids(e).empty()) return;
            node->destroy(e);
            may_vanish.insert(e.v);
            note("node delete " + std::to_string(e.v));
        } else if (op < 60) {
            if (ownership_on) move_or_take(*node, "node", any_of(all));
        } else if (op < 64) {
            Id e = created(node->create());
            node->set(e, ss::Outline{new_payload(*node, {})});
            note("node payload " + std::to_string(e.v));
        } else if (op < 67) {
            change_outline(*node, "node");
        } else if (op < 70) {
            reparent(*node, "node", all);
        } else if (op < 73) {
            audience(own_still(*node, all));
        } else if (op < 76) {
            override_value(own_still(*node, all));
        } else if (op < 77) {
            step_rate();
        } else if (op < 79) {
            remove_outline(*node, "node");
        }
    }

    // The node's disk is what a crash keeps: whatever it has synced, by a checkpoint here or on its own.
    void node_checkpoint_now() {
        saver->flush();
        keep_node_disk();
        note("node checkpoint");
    }

    void keep_node_disk() {
        replace_dir(dir.path + "/node", dir.path + "/node_ckpt");
        node_checkpoint = true;
        node_durable = node->durable_step();
        auto after = node_published_at.upper_bound(node_durable);
        node_saved = after == node_published_at.begin() ? node_published : std::prev(after)->second;
        if (after != node_published_at.begin()) node_published_at.erase(node_published_at.begin(), std::prev(after));
        final_deletes.insert(recent_deletes.begin(), recent_deletes.end());
        recent_deletes.clear();
    }

    void node_crash() {
        if (!node_checkpoint) return;
        note("node crash");
        lose_payloads(*node, -1, dir.path + "/node_ckpt");
        lose_unsaved(kNodeDevice, &node_saved);
        for (size_t i = 0; i < pads.size(); ++i)
            if (pads[i].wire) pads[i].wire->cut();
        saver.reset();
        server.reset();
        node.reset();
        recent_deletes.clear();
        replace_dir(dir.path + "/node_ckpt", dir.path + "/node");
        save::Loaded l = save::load(dir.path + "/node", size_t(1) << 30);
        if (!l.world) return fail("the node's checkpoint did not load: " + l.error);
        start_node(std::move(l.world));
        node_published = held_writes(*node, kNodeDevice);
        node_published_at.clear();
        keep_node_disk();
        node_decided.clear();
        for (size_t i = 0; i < pads.size(); ++i) pads[i].online_since = -1;
    }

    void pad_checkpoint(size_t i) {
        Pad& p = pads[i];
        if (!p.c->joined()) return;
        p.saver->flush();
        p.c->flush_storage();
        std::filesystem::remove_all(p.checkpoint);
        std::filesystem::create_directories(p.checkpoint);
        std::filesystem::copy(p.world_dir, p.checkpoint + "/w", std::filesystem::copy_options::recursive);
        if (std::filesystem::exists(p.storage)) std::filesystem::copy(p.storage, p.checkpoint + "/c", std::filesystem::copy_options::recursive);
        p.has_checkpoint = true;
        p.saved = p.published;
        note("pad" + std::to_string(i) + " checkpoint");
    }

    // Payloads held only by a world that crashes or is wiped are gone with it, unless what it keeps holds them.
    void lose_payloads(World& w, int pad, const std::string& kept) {
        std::vector<std::byte> bytes;
        auto on_disk = [&](const std::string& d, Hash128 h) { return !d.empty() && save::payload_reader(d)(h, bytes); };
        std::set<std::pair<uint64_t, uint64_t>> named;
        auto names = [&](World& x) {
            if (bound_on<ss::Outline>(x)) x.query<const ss::Outline>().each([&](Id, const ss::Outline& o) { named.insert({o.points.lo, o.points.hi}); });
        };
        names(w);
        if (node) names(*node);
        for (auto& q : pads)
            if (q.w) names(*q.w);
        for (auto [lo, hi] : named) {
            Hash128 h{lo, hi};
            bool safe = on_disk(kept, h) || (pad >= 0 && (node->payloads().get(h) || on_disk(dir.path + "/node", h)));
            for (size_t k = 0; k < pads.size() && !safe; ++k)
                safe = int(k) != pad && (pads[k].w->payloads().get(h) || on_disk(pads[k].world_dir, h));
            if (!safe) lost_payloads.insert({lo, hi});
        }
    }

    void pad_crash(size_t i) {
        Pad& p = pads[i];
        if (!p.has_checkpoint) return;
        note("pad" + std::to_string(i) + " crash");
        lose_payloads(*p.w, int(i), p.checkpoint + "/w");
        if (p.c->device() != kNodeDevice) lose_unsaved(p.c->device(), &p.saved);
        disconnect(i);
        p.c.reset();
        p.saver.reset();
        std::filesystem::remove_all(p.world_dir);
        std::filesystem::remove_all(p.storage);
        std::filesystem::copy(p.checkpoint + "/w", p.world_dir, std::filesystem::copy_options::recursive);
        if (std::filesystem::exists(p.checkpoint + "/c")) std::filesystem::copy(p.checkpoint + "/c", p.storage, std::filesystem::copy_options::recursive);
        save::Loaded l = save::load(p.world_dir, size_t(1) << 30);
        if (!l.world) return fail("pad checkpoint did not load: " + l.error);
        open_pad(i, std::move(l.world));
        forget_rewound_deletes(*p.w);
        p.published = held_writes(*p.w, p.w->device());
        replace_dir(p.world_dir, p.checkpoint + "/w");
        note("pad" + std::to_string(i) + " restarts with ids from " + std::to_string(p.w->store().next_counter(p.w->store().device)));
    }

    void keep_pen(size_t i) {
        Pad& p = pads[i];
        if (!joined(i) || !bound_on<ss::Note>(*p.w) || !bound_on<LiveSync>(*p.w)) return;
        if (!p.pen || !p.w->alive(p.pen) || !p.w->owns(p.pen)) {
            p.pen = created(p.w->create());
            p.w->set(p.pen, ss::Note{0, 0});
            TypeId note_type = p.w->type<ss::Note>();
            live_sync(*p.w, p.pen, 60, 0, std::span<const TypeId>(&note_type, 1));
            pens.insert(p.pen.v);
            p.pen_from = tick;
        }
        if (p.pen_last != tick - 1) p.pen_from = tick;
        p.pen_last = tick;
        p.w->set(p.pen, ss::Note{float(tick), 0});
    }

    // DV_TRACE=id logs, on every change, where the element and its payloads are held, and every write the oracle follows.
    std::string watched;
    void watch() {
        const uint64_t id = traced();
        if (!id) return;
        auto where = [&](World& w) {
            if (!w.alive(Id(id))) return std::string("-");
            std::string s = "owner " + std::to_string(w.owner(Id(id)));
            if (const ss::Outline* o = w.get<ss::Outline>(Id(id))) s += w.payloads().get(o->points) ? " +payload" : " -payload";
            if (const ss::Note* n = bound_on<ss::Note>(w) ? w.get<ss::Note>(Id(id)) : nullptr) s += " note " + std::to_string(uint32_t(n->size));
            return s;
        };
        std::string now = "node[" + where(*node) + "]";
        for (size_t i = 0; i < pads.size(); ++i) now += " pad" + std::to_string(i) + "[" + where(*pads[i].w) + "]";
        if (now != watched) note("watch " + now);
        watched = now;
    }

    // Each pad draws what it holds, as its renderer would: a payload not here is asked for.
    void draw() {
        for (auto& p : pads)
            if (bound_on<ss::Outline>(*p.w)) p.w->query<const ss::Outline>().each([&](Id, const ss::Outline& o) { p.w->payloads().fetch(o.points); });
    }

    // Out of lockstep, a pad now and then skips a tick or steps twice, as iPads do against the board.
    void step_all() {
        draw();
        for (auto& p : pads)
            if (p.wire) p.wire->tick();
        node->step();
        node_published = held_writes(*node, kNodeDevice);
        node_published_at[node->step_number()] = node_published;
        if (node->durable_step() != node_durable) keep_node_disk();
        for (auto& p : pads) {
            if (p.wire) p.wire->tick();
            int steps = lockstep ? 1 : chance(10) ? 0 : chance(10) ? 2 : 1;
            for (int k = 0; k < steps; ++k) p.w->step();
            p.c->flush_storage();
            if (steps && p.c->device() != kNodeDevice) p.published = held_writes(*p.w, p.c->device());
        }
        watch();
        ++tick;
        if (beat) beat->store(tick);
    }

    // While a pad's link is up and fast enough, its live pen reaches the node within a few ticks, payloads or not; a big step's writes go first.
    void check_live() {
        for (size_t i = 0; i < pads.size(); ++i) {
            Pad& p = pads[i];
            if (!p.pen || !joined(i) || !p.wire || p.wire->rate < (16u << 10) || p.pen_last != tick - 1) continue;
            int since = std::max({p.pen_from, p.online_since, p.fast_since, node_up_since});
            const ss::Note* there = node->alive(p.pen) ? node->get<ss::Note>(p.pen) : nullptr;
            if (tick - since < 40 || !there || node->owner(p.pen) != p.c->device()) continue;
            if (tick - int(there->size) > 20) fail("pad" + std::to_string(i) + "'s live pen lags " + std::to_string(tick - int(there->size)) + " ticks");
        }
    }

    void chaos(int ticks) {
        lockstep = false;
        for (int k = 0; k < ticks && failure.empty(); ++k) {
            for (size_t i = 0; i < pads.size(); ++i) {
                if (chance(40)) pad_op(i);
                keep_pen(i);
                if (chance(2)) {
                    if (pads[i].online_since >= 0) {
                        note("pad" + std::to_string(i) + " disconnect");
                        disconnect(i);
                    } else {
                        note("pad" + std::to_string(i) + " connect");
                        connect(i);
                    }
                }
                if (chance(2) && pads[i].wire) {
                    pads[i].wire->rate = chance(50) ? SIZE_MAX : size_t(2 << 10) << pick(6);
                    pads[i].fast_since = tick;
                }
                if (chance(1)) pad_checkpoint(i);
                if (chance(1) && chance(40)) pad_crash(i);
                if (chance(1) && chance(10)) {
                    note("pad" + std::to_string(i) + " fresh world");
                    disconnect(i);
                    fresh_world(i);
                    connect(i);
                }
            }
            if (chance(40)) node_op();
            if (chance(2)) node_checkpoint_now();
            if (chance(1) && chance(30)) node_crash();
            step_all();
            check_live();
        }
    }

    // With every link up and fast, the board settles within kSettleBy ticks and stays settled.
    void quiet() {
        note("quiet");
        lockstep = true;
        for (size_t i = 0; i < pads.size(); ++i) {
            if (pads[i].online_since < 0 || !pads[i].wire || !pads[i].wire->up) connect(i);
            pads[i].wire->rate = SIZE_MAX;
        }
        for (int k = 0; k < kQuietTicks && failure.empty(); ++k) {
            if (k == kSettleBy) check_state("within " + std::to_string(kSettleBy) + " quiet ticks: ");
            if (k % 20 == 10) node_checkpoint_now();
            step_all();
        }
        check_state("");
    }

    std::string describe(World& w, Id id) {
        std::string s = std::to_string(id.v) + " (owner " + std::to_string(w.owner(id)) + ", parent " + std::to_string(w.parent(id).v) + ", kids";
        for (Id k : w.kids(id)) s += " " + std::to_string(k.v) + (node->alive(k) ? "" : "*");
        return s + ")";
    }

    std::string components(World& w, Id id) {
        std::string s = "parent " + std::to_string(w.parent(id).v);
        each_component(w, id, Id{}, [&](TypeId t, const void* v, size_t n) {
            uint64_t h = 1469598103934665603ull;
            for (size_t k = 0; k < n; ++k) h = (h ^ uint64_t(static_cast<const uint8_t*>(v)[k])) * 1099511628211ull;
            s += std::string(" ") + w.store().type(t).name.p + "=" + std::to_string(h % 100000);
        });
        return s;
    }

    // The node's own records and per-viewer values stay on the node.
    bool comparable(Id id) {
        if (node->has<OverrideOf>(id)) return false;
        for (Id a = id; a; a = node->parent(a))
            if (node->has<PendingRequest>(a) || node->has<HeldDecision>(a)) return false;
        return true;
    }

    bool audience_allows(const Audience& au, Id viewer) {
        if (au.mode == AudienceMode::Everyone) return true;
        bool listed = false;
        if (const auto* bytes = node->payloads().fetch(au.viewers))
            for (size_t k = 0; k + 8 <= bytes->size(); k += 8) {
                uint64_t v;
                std::memcpy(&v, bytes->data() + k, 8);
                listed = listed || v == viewer.v;
            }
        return au.mode == AudienceMode::Only ? listed : !listed;
    }

    bool visible_to(Id id, Id viewer) {
        for (Id a = id; a; a = node->parent(a)) {
            if (!comparable(a)) return false;
            if (const Audience* au = node->get<Audience>(a); au && !audience_allows(*au, viewer)) return false;
        }
        return true;
    }

    enum class Seen { Own, Shown, Anchor, Hidden };

    // How a pad should hold each node element: its own whole, a visible one with its override, an ancestor of its own as a placement.
    std::map<uint64_t, Seen> expected_view(uint16_t device, Id viewer) {
        std::map<uint64_t, Seen> out;
        std::set<uint64_t> anchors;
        each_node_element([&](Id id) {
            if (node->owner(id) != device) return;
            for (Id a = node->parent(id); a; a = node->parent(a)) anchors.insert(a.v);
        });
        each_node_element([&](Id id) {
            if (!comparable(id)) return;
            if (node->owner(id) == device) out[id.v] = Seen::Own;
            else if (visible_to(id, viewer)) out[id.v] = Seen::Shown;
            else out[id.v] = anchors.count(id.v) ? Seen::Anchor : Seen::Hidden;
        });
        return out;
    }

    template <class F> void each_node_element(F&& f) {
        for (uint32_t ti = 1; ti < node->store().tables.n; ++ti)
            for (uint32_t r = 0; r < node->store().tables[ti].rows; ++r) f(node->store().tables[ti].ids[r]);
    }

    std::map<std::pair<uint64_t, uint64_t>, Id> node_overrides() {
        std::map<std::pair<uint64_t, uint64_t>, Id> out;
        node->query<const OverrideOf>().each([&](Id o, const OverrideOf& of) { out[{of.target.v, of.viewer.v}] = o; });
        return out;
    }

    // Each followed element ends with its last write, or after a crash at least with the last one its owner had saved.
    void check_writes(const std::string& when) {
        for (auto& [v, list] : written) {
            Id e(v);
            const ss::Note* n = node->alive(e) ? node->get<ss::Note>(e) : nullptr;
            if (!n) {
                if (!may_vanish.count(v)) fail(when + "element " + std::to_string(v) + " lost its value on the node");
                continue;
            }
            auto it = std::find(list.begin(), list.end(), uint32_t(n->size));
            if (it == list.end()) fail(when + "the node holds " + std::to_string(uint32_t(n->size)) + " on " + std::to_string(v) + ", never written; writes " + listed(list));
            else if (size_t(it - list.begin()) < oldest[v])
                fail(when + "the node went back to write " + std::to_string(it - list.begin()) + " of " + std::to_string(list.size()) + " on " + std::to_string(v) +
                     ", older than " + std::to_string(oldest[v]));
        }
    }

    static std::string listed(const std::vector<uint32_t>& values) {
        std::string s;
        for (uint32_t x : values) s += (s.empty() ? "" : ",") + std::to_string(x);
        return s;
    }

    void check_pad(size_t i, const std::string& when) {
        Pad& p = pads[i];
        std::string who = when + "pad" + std::to_string(i);
        Id viewer = server->viewer_of(p.c->device());
        auto overrides = node_overrides();
        Writer scratch;
        for (auto& [v, seen] : expected_view(p.c->device(), viewer)) {
            Id id(v);
            bool here = p.w->alive(id);
            if (seen == Seen::Hidden) {
                if (here) fail(who + " holds " + describe(*node, id) + ", hidden from it");
                continue;
            }
            if (!here) {
                fail(who + " lacks " + describe(*node, id));
                continue;
            }
            if (seen == Seen::Anchor) continue;
            auto ov = overrides.find({v, viewer.v});
            Id over = seen == Seen::Shown && ov != overrides.end() ? ov->second : Id{};
            if (hash_element(*node, id, over, scratch) != hash_element(*p.w, id, Id{}, scratch))
                fail(who + " differs from the node on " + std::to_string(v) + ": node " + components(*node, id) + ", pad " + components(*p.w, id));
        }
        for (uint32_t ti = 1; ti < p.w->store().tables.n; ++ti)
            for (uint32_t r = 0; r < p.w->store().tables[ti].rows; ++r) {
                Id id = p.w->store().tables[ti].ids[r];
                if (!node->alive(id)) fail(who + " holds " + describe(*p.w, id) + ", which the node does not");
            }
        if (bound_on<ss::Outline>(*p.w))
            p.w->query<const ss::Outline>().each([&](Id id, const ss::Outline& o) {
                if (!lost_payloads.count({o.points.lo, o.points.hi}) && !p.w->payloads().fetch(o.points))
                    fail(who + " never got the payload of " + std::to_string(id.v));
            });
        if (p.c->held_changes()) fail(who + " still holds back " + std::to_string(p.c->held_changes()) + " node changes");
        if (p.c->outbox()) fail(who + " still has " + std::to_string(p.c->outbox()) + " writes the node has not saved");
        for (uint64_t req : p.requests)
            if (!p.w->result(req)) fail(who + "'s request " + std::to_string(req) + " was never answered");
    }

    void check_state(const std::string& when) {
        for (uint64_t v : final_deletes) {
            if (node->alive(Id(v))) fail(when + "deleted element " + std::to_string(v) + " is back on the node");
            for (size_t i = 0; i < pads.size(); ++i)
                if (pads[i].w->alive(Id(v))) fail(when + "deleted element " + std::to_string(v) + " is back on pad" + std::to_string(i));
        }
        node->query<const ss::Outline>().each([&](Id id, const ss::Outline& o) {
            if (lost_payloads.count({o.points.lo, o.points.hi}) || node->payloads().fetch(o.points)) return;
            std::string held;
            for (size_t i = 0; i < pads.size(); ++i)
                if (pads[i].w->payloads().fetch(o.points)) held += " pad" + std::to_string(i);
            char hash[24];
            std::snprintf(hash, sizeof(hash), "%llx", (unsigned long long)o.points.lo);
            fail(when + "the node lacks payload " + std::string(hash) + " of " + describe(*node, id) + "; held by" + (held.empty() ? " none" : held));
        });
        if (server->unapplied()) fail(when + "the node has " + std::to_string(server->unapplied()) + " received bytes it never applied");
        check_writes(when);
        for (size_t i = 0; i < pads.size() && failure.empty(); ++i) {
            if (!pads[i].c->joined()) {
                fail(when + "pad" + std::to_string(i) + " did not rejoin");
                break;
            }
            check_pad(i, when);
        }
    }

    bool run(int rounds) {
        for (int r = 0; r < rounds && failure.empty(); ++r) {
            chaos(60 + pick(60));
            quiet();
        }
        return failure.empty();
    }

    std::string report() {
        std::ostringstream o;
        o << "simulation seed " << seed << " failed at tick " << tick << ": " << failure << "\n";
        o << replay(seed);
        size_t keep = size_t(env_or("DV_SIM_LOG", 60)), from = log.size() > keep ? log.size() - keep : 0;
        for (size_t k = from; k < log.size(); ++k) o << "  " << log[k] << "\n";
        return o.str();
    }
};

} // namespace

// DV_SIM_SEEDS, DV_SIM_FIRST and DV_SIM_SECONDS size a run; DV_SIM_OUT gets the replay command of a failing seed.
TEST_CASE("simulation: seeded runs of a board under faults keep every invariant") {
    uint64_t one = env_or("DV_SIM_SEED", 0), first = env_or("DV_SIM_FIRST", 1), count = env_or("DV_SIM_SEEDS", 200);
    uint64_t seconds = env_or("DV_SIM_SECONDS", 0), hang = env_or("DV_SIM_HANG", 60);
    const char* out = std::getenv("DV_SIM_OUT");
    std::string running = out ? std::string(out) + ".running" : "";
    auto start = std::chrono::steady_clock::now();
    uint64_t ran = 0;
    // A seed whose run stops advancing is reported as a hang with its replay command, and the process ends.
    std::atomic<uint64_t> seed{0};
    std::atomic<int> beat{0};
    std::atomic<bool> done{false};
    std::thread watchdog([&] {
        int last = -1;
        uint64_t still = 0;
        while (!done) {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            int now = beat.load();
            still = now == last ? still + 1 : 0;
            last = now;
            if (still < hang * 5) continue;
            std::fprintf(stderr, "simulation seed %llu hung after tick %d\n%s", (unsigned long long)seed.load(), now, replay(seed.load()).c_str());
            std::_Exit(1);
        }
    });
    for (uint64_t s = one ? one : first;; ++s) {
        if (one && s != one) break;
        if (!one && !seconds && s >= first + count) break;
        if (seconds && std::chrono::steady_clock::now() - start > std::chrono::seconds(seconds)) break;
        if (out) std::ofstream(running) << "seed " << s << " crashed or hung\n" << replay(s);
        seed = s;
        Sim sim(s);
        sim.beat = &beat;
        bool ok = sim.run(2);
        ++ran;
        if (!ok) {
            done = true;
            watchdog.join();
            std::string r = sim.report();
            if (out) std::ofstream(out, std::ios::app) << r;
            if (out) std::filesystem::remove(running);
            FAIL(r);
        }
    }
    done = true;
    watchdog.join();
    if (out) std::filesystem::remove(running);
    MESSAGE("simulated seeds: " << ran);
}

TEST_CASE("snapshot: 100k elements over a slow link that keeps dropping still arrive, with changes made meanwhile") {
    Timing t{60, 3, 1000000};
    t.link_backlog = 64 << 10;
    t.frame_budget = 64 << 10;
    t.range_bytes = 16 << 10;
    auto node = World::create(0, size_t(1) << 30);
    Server server(*node, 1, t);
    register_types(*node);
    std::vector<Id> ids;
    for (int i = 0; i < 100000; ++i) {
        ids.push_back(node->create(i % 10 && !ids.empty() ? ids[size_t(i - i % 10)] : Id{}));
        node->set(ids.back(), ss::Note{float(i), 1});
    }
    node->step();
    auto pad = World::create(0, size_t(1) << 30);
    Client client(*pad, 42, t);
    std::shared_ptr<SimWire> wire;
    int connections = 0;
    auto connect = [&] {
        if (wire) wire->cut();
        wire = std::make_shared<SimWire>();
        wire->rate = 8 << 10;
        server.attach(std::make_unique<SimEnd>(wire, true));
        client.connect(std::make_unique<SimEnd>(wire, false));
        ++connections;
    };
    connect();
    std::mt19937 rng(5);
    int ticks = 0;
    for (; ticks < 20000 && !client.joined(); ++ticks) {
        if (ticks % 100 == 99) connect();
        if (ticks % 7 == 0) {
            Id e = ids[rng() % ids.size()];
            if (node->alive(e)) node->set(e, ss::Note{-float(ticks), 2});
        }
        if (ticks % 11 == 0) {
            Id e = ids[rng() % ids.size()];
            if (node->alive(e) && node->kids(e).empty()) node->destroy(e);
        }
        if (ticks % 13 == 0) ids.push_back(node->create());
        wire->tick();
        node->step();
        wire->tick();
        pad->step();
    }
    REQUIRE(client.joined());
    CHECK(connections >= 3);
    for (int i = 0; i < 40; ++i) {
        wire->tick();
        node->step();
        wire->tick();
        pad->step();
    }
    Writer scratch;
    size_t missing = 0, different = 0, extra = 0;
    for (uint32_t ti = 1; ti < node->store().tables.n; ++ti)
        for (uint32_t r = 0; r < node->store().tables[ti].rows; ++r) {
            Id id = node->store().tables[ti].ids[r];
            if (!pad->alive(id)) ++missing;
            else if (hash_element(*node, id, Id{}, scratch) != hash_element(*pad, id, Id{}, scratch)) ++different;
        }
    for (uint32_t ti = 1; ti < pad->store().tables.n; ++ti)
        for (uint32_t r = 0; r < pad->store().tables[ti].rows; ++r) extra += !node->alive(pad->store().tables[ti].ids[r]);
    CHECK(missing == 0);
    CHECK(different == 0);
    CHECK(extra == 0);
}
