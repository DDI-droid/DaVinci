// Seeded simulation of a board under faults; DV_SIM_SEED replays one seed, DV_TRACE=id logs where an element is held.
#include <atomic>
#include <chrono>
#include <cstdlib>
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

// A link whose bytes take ticks to cross, at a rate the simulation sets, and that the simulation can cut.
struct SimWire {
    struct Dir {
        std::deque<std::byte> flight;
        std::vector<std::byte> arrived;
        std::function<void()> notify;
    };
    Dir to_node, to_pad;
    bool up = true;
    size_t rate = SIZE_MAX;
    void tick() {
        for (Dir* d : {&to_node, &to_pad}) {
            size_t n = std::min(rate, d->flight.size());
            if (!n) continue;
            d->arrived.insert(d->arrived.end(), d->flight.begin(), d->flight.begin() + long(n));
            d->flight.erase(d->flight.begin(), d->flight.begin() + long(n));
            if (d->notify) d->notify();
        }
    }
    void cut() {
        up = false;
        for (Dir* d : {&to_node, &to_pad}) {
            d->flight.clear();
            d->arrived.clear();
        }
    }
};

class SimEnd : public sync::Link {
public:
    SimEnd(std::shared_ptr<SimWire> w, bool node_end) : w_(std::move(w)), node_end_(node_end) {}
    bool send(const std::byte* p, size_t n) override {
        if (!w_->up) return false;
        out().flight.insert(out().flight.end(), p, p + n);
        return true;
    }
    void recv(std::vector<std::byte>& into) override {
        auto& a = in().arrived;
        into.insert(into.end(), a.begin(), a.end());
        a.clear();
    }
    bool up() const override { return w_->up; }
    void close() override { w_->cut(); }
    void on_arrival(std::function<void()> f) override { in().notify = std::move(f); }
    size_t unsent() const override { return node_end_ ? w_->to_pad.flight.size() : w_->to_node.flight.size(); }

private:
    SimWire::Dir& out() const { return node_end_ ? w_->to_pad : w_->to_node; }
    SimWire::Dir& in() const { return node_end_ ? w_->to_node : w_->to_pad; }
    std::shared_ptr<SimWire> w_;
    bool node_end_;
};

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

    explicit Sim(uint64_t s) : seed(s), rng(s) {
        t.state_ticks = 3;
        t.summary_every = 4;
        t.frame_budget = 16 << 10;
        t.link_backlog = 64 << 10;
        t.bulk_budget = 32 << 10;
        t.chunk_bytes = 8 << 10;
        t.range_bytes = 4 << 10;
        t.pull_wait = 6;
        t.catch_up_steps = 120 + rng() % 400;
        start_node(nullptr);
        int n = 2 + int(rng() % 2);
        for (int i = 0; i < n; ++i) add_pad();
    }

    int pick(int n) { return n ? int(rng() % uint64_t(n)) : 0; }
    bool chance(int percent) { return int(rng() % 100) < percent; }
    void note(const std::string& s) { log.push_back(std::to_string(tick) + ": " + s); }

    void start_node(std::unique_ptr<World> loaded) {
        node = loaded ? std::move(loaded) : World::create(0, size_t(1) << 30);
        node->payloads().backing = [d = dir.path + "/node"](Hash128 h, std::vector<std::byte>& out) { return save::load_payload(d, h, out); };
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
        p.w->payloads().backing = [d = p.world_dir](Hash128 h, std::vector<std::byte>& out) { return save::load_payload(d, h, out); };
        p.c = std::make_unique<Client>(*p.w, p.key, t, p.storage);
        p.c->request_policy = [this, i](World&, const RequestView& v) { return decide(pads[i].decided, "pad" + std::to_string(i), v); };
        p.requests.clear();
        p.decided.clear();
        p.pen = Id{};
        p.online_since = -1;
    }

    void fresh_world(size_t i) {
        Pad& p = pads[i];
        if (p.w) lose_payloads(*p.w, int(i), "");
        p.c.reset();
        p.saver.reset();
        std::filesystem::remove_all(p.storage);
        std::filesystem::remove_all(p.world_dir);
        p.has_checkpoint = false;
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

    std::vector<Id> elements(World& w, bool with_note) {
        std::vector<Id> out;
        w.query<const ss::Note>().each([&](Id id, const ss::Note&) { out.push_back(id); });
        if (!with_note) w.query<const ss::Outline>().each([&](Id id, const ss::Outline&) { out.push_back(id); });
        return out;
    }

    void pad_op(size_t i) {
        Pad& p = pads[i];
        World& w = *p.w;
        if (!bound_on<ss::Note>(w)) return;
        std::vector<Id> all = elements(w, true);
        int op = pick(100);
        if (op < 25) {
            Id parent = !all.empty() && chance(30) ? all[size_t(pick(int(all.size())))] : Id{};
            if (parent && pens.count(parent.v)) parent = Id{};
            Id e = w.create(parent);
            w.set(e, ss::Note{float(pick(1000)), 0});
            if (chance(15) && bound_on<save::NotSaved>(w)) w.add<save::NotSaved>(e);
            note("pad" + std::to_string(i) + " create " + std::to_string(e.v));
        } else if (op < 50 && !all.empty()) {
            Id e = all[size_t(pick(int(all.size())))];
            if (pens.count(e.v)) return;
            if (w.owns(e)) {
                w.set(e, ss::Note{float(pick(1000)), 0});
            } else if (ownership_on) {
                uint32_t v = next_value++;
                uint64_t req = w.set(e, ss::Note{float(v), v});
                if (req) p.requests.insert(req);
                request_from[v] = p.c->device();
                note("pad" + std::to_string(i) + " request " + std::to_string(req) + " on " + std::to_string(e.v) + " value " + std::to_string(v));
            }
        } else if (op < 62 && !all.empty()) {
            Id e = all[size_t(pick(int(all.size())))];
            if (pens.count(e.v) || !w.owns(e) || !w.kids(e).empty()) return;
            w.destroy(e);
            note("pad" + std::to_string(i) + " delete " + std::to_string(e.v));
        } else if (op < 68 && !all.empty()) {
            Id e = all[size_t(pick(int(all.size())))];
            if (pens.count(e.v) || !ownership_on) return;
            if (w.owns(e) && pads.size() > 1) {
                uint16_t to = pads[size_t(pick(int(pads.size())))].c->device();
                if (to && to != w.device()) w.move_to(e, to);
                note("pad" + std::to_string(i) + " move " + std::to_string(e.v));
            } else if (!w.owns(e)) {
                w.take(e);
                note("pad" + std::to_string(i) + " take " + std::to_string(e.v));
            }
        } else if (op < 71 && bound_on<ss::Outline>(w)) {
            std::vector<uint32_t> data(size_t(16 << 10) + size_t(pick(64 << 10)));
            for (size_t k = 0; k < data.size(); ++k) data[k] = uint32_t(rng());
            Hash128 h = w.payloads().put(data.data(), data.size() * 4, w.step_number());
            Id e = w.create();
            w.set(e, ss::Outline{h});
            note("pad" + std::to_string(i) + " payload " + std::to_string(e.v));
        }
    }

    void node_op() {
        std::vector<Id> all = elements(*node, true);
        int op = pick(100);
        if (op < 30) {
            Id e = node->create();
            node->set(e, ss::Note{float(pick(1000)), 0});
            note("node create " + std::to_string(e.v));
        } else if (op < 55 && !all.empty()) {
            Id e = all[size_t(pick(int(all.size())))];
            if (pens.count(e.v)) return;
            if (node->owns(e)) node->set(e, ss::Note{float(pick(1000)), 0});
        } else if (op < 65 && !all.empty()) {
            Id e = all[size_t(pick(int(all.size())))];
            if (pens.count(e.v) || !node->owns(e) || !node->kids(e).empty()) return;
            node->destroy(e);
            note("node delete " + std::to_string(e.v));
        } else if (op < 70 && !all.empty()) {
            Id e = all[size_t(pick(int(all.size())))];
            if (pens.count(e.v) || !ownership_on) return;
            if (!node->owns(e)) {
                node->take(e);
                note("node take " + std::to_string(e.v));
            } else if (!pads.empty()) {
                node->move_to(e, pads[size_t(pick(int(pads.size())))].c->device());
                note("node move " + std::to_string(e.v));
            }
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
        final_deletes.insert(recent_deletes.begin(), recent_deletes.end());
        recent_deletes.clear();
    }

    void node_crash() {
        if (!node_checkpoint) return;
        note("node crash");
        lose_payloads(*node, -1, dir.path + "/node_ckpt");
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
        keep_node_disk();
        node_decided.clear();
        for (size_t i = 0; i < pads.size(); ++i) pads[i].online_since = -1;
    }

    void pad_checkpoint(size_t i) {
        Pad& p = pads[i];
        if (!p.c->joined()) return;
        if (!p.saver) {
            save::Config cfg;
            cfg.sync_every = 1u << 30;
            cfg.snapshot_every = 1u << 30;
            p.saver = std::make_unique<save::Saver>(*p.w, p.world_dir, 1, cfg);
        }
        p.saver->flush();
        p.c->flush_storage();
        std::filesystem::remove_all(p.checkpoint);
        std::filesystem::create_directories(p.checkpoint);
        std::filesystem::copy(p.world_dir, p.checkpoint + "/w", std::filesystem::copy_options::recursive);
        if (std::filesystem::exists(p.storage)) std::filesystem::copy(p.storage, p.checkpoint + "/c", std::filesystem::copy_options::recursive);
        p.has_checkpoint = true;
        note("pad" + std::to_string(i) + " checkpoint");
    }

    // Payloads held only by a world that crashes or is wiped are gone with it, unless what it keeps holds them.
    void lose_payloads(World& w, int pad, const std::string& kept) {
        std::vector<std::byte> bytes;
        auto on_disk = [&](const std::string& d, Hash128 h) { return !d.empty() && save::load_payload(d, h, bytes); };
        w.query<const ss::Outline>().each([&](Id, const ss::Outline& o) {
            Hash128 h = o.points;
            bool safe = on_disk(kept, h) || (pad >= 0 && (node->payloads().get(h) || on_disk(dir.path + "/node", h)));
            for (size_t k = 0; k < pads.size() && !safe; ++k)
                safe = int(k) != pad && (pads[k].w->payloads().get(h) || on_disk(pads[k].world_dir, h));
            if (!safe) lost_payloads.insert({h.lo, h.hi});
        });
    }

    void pad_crash(size_t i) {
        Pad& p = pads[i];
        if (!p.has_checkpoint) return;
        note("pad" + std::to_string(i) + " crash");
        lose_payloads(*p.w, int(i), p.checkpoint + "/w");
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
        save::Config cfg;
        cfg.sync_every = 1u << 30;
        cfg.snapshot_every = 1u << 30;
        p.saver = std::make_unique<save::Saver>(*p.w, p.world_dir, 1, cfg);
        replace_dir(p.world_dir, p.checkpoint + "/w");
        note("pad" + std::to_string(i) + " restarts with ids from " + std::to_string(p.w->store().next_counter(p.w->store().device)));
    }

    void keep_pen(size_t i) {
        Pad& p = pads[i];
        if (!joined(i) || !bound_on<ss::Note>(*p.w) || !bound_on<LiveSync>(*p.w)) return;
        if (!p.pen || !p.w->alive(p.pen) || !p.w->owns(p.pen)) {
            p.pen = p.w->create();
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

    // DV_TRACE=id logs, on every change, where the element and its payloads are held.
    std::string watched;
    void watch() {
        static const uint64_t id = env_or("DV_TRACE", 0);
        if (!id) return;
        auto where = [&](World& w) {
            if (!w.alive(Id(id))) return std::string("-");
            std::string s = "owner " + std::to_string(w.owner(Id(id)));
            if (const ss::Outline* o = w.get<ss::Outline>(Id(id))) s += w.payloads().get(o->points) ? " +payload" : " -payload";
            return s;
        };
        std::string now = "node[" + where(*node) + "]";
        for (size_t i = 0; i < pads.size(); ++i) now += " pad" + std::to_string(i) + "[" + where(*pads[i].w) + "]";
        if (now != watched) note("watch " + now);
        watched = now;
    }

    void step_all() {
        for (auto& p : pads)
            if (p.wire) p.wire->tick();
        node->step();
        if (node->durable_step() != node_durable) keep_node_disk();
        for (auto& p : pads) {
            if (p.wire) p.wire->tick();
            p.w->step();
            p.c->flush_storage();
        }
        watch();
        ++tick;
        if (beat) beat->store(tick);
    }

    // While a pad's link is up and fast enough, its live pen reaches the node within a few ticks, payloads or not.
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

    void quiet() {
        note("quiet");
        for (size_t i = 0; i < pads.size(); ++i) {
            if (pads[i].online_since < 0 || !pads[i].wire || !pads[i].wire->up) connect(i);
            pads[i].wire->rate = SIZE_MAX;
        }
        for (int k = 0; k < 160 && failure.empty(); ++k) {
            if (k % 20 == 10) node_checkpoint_now();
            step_all();
        }
        check_state();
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

    // The node's own records stay on the node.
    bool comparable(Id id) {
        for (Id a = id; a; a = node->parent(a))
            if (node->has<PendingRequest>(a) || node->has<HeldDecision>(a)) return false;
        return true;
    }

    void check_state() {
        Writer scratch;
        for (uint64_t v : final_deletes) {
            if (node->alive(Id(v))) fail("deleted element " + std::to_string(v) + " is back on the node");
            for (size_t i = 0; i < pads.size(); ++i)
                if (pads[i].w->alive(Id(v))) fail("deleted element " + std::to_string(v) + " is back on pad" + std::to_string(i));
        }
        node->query<const ss::Outline>().each([&](Id id, const ss::Outline& o) {
            if (lost_payloads.count({o.points.lo, o.points.hi}) || node->payloads().fetch(o.points)) return;
            std::string held;
            for (size_t i = 0; i < pads.size(); ++i)
                if (pads[i].w->payloads().fetch(o.points)) held += " pad" + std::to_string(i);
            char hash[24];
            std::snprintf(hash, sizeof(hash), "%llx", (unsigned long long)o.points.lo);
            fail("the node lacks payload " + std::string(hash) + " of " + describe(*node, id) + "; held by" + (held.empty() ? " none" : held));
        });
        for (size_t i = 0; i < pads.size() && failure.empty(); ++i) {
            Pad& p = pads[i];
            if (!p.c->joined()) {
                fail("pad" + std::to_string(i) + " did not rejoin");
                break;
            }
            for (uint32_t ti = 1; ti < node->store().tables.n; ++ti)
                for (uint32_t r = 0; r < node->store().tables[ti].rows; ++r) {
                    Id id = node->store().tables[ti].ids[r];
                    if (!comparable(id)) continue;
                    if (!p.w->alive(id)) {
                        fail("pad" + std::to_string(i) + " lacks " + describe(*node, id));
                        continue;
                    }
                    if (hash_element(*node, id, Id{}, scratch) != hash_element(*p.w, id, Id{}, scratch))
                        fail("pad" + std::to_string(i) + " differs from the node on " + std::to_string(id.v) + ": node " + components(*node, id) + ", pad " + components(*p.w, id));
                }
            for (uint32_t ti = 1; ti < p.w->store().tables.n; ++ti)
                for (uint32_t r = 0; r < p.w->store().tables[ti].rows; ++r) {
                    Id id = p.w->store().tables[ti].ids[r];
                    if (!node->alive(id)) fail("pad" + std::to_string(i) + " holds " + describe(*p.w, id) + ", which the node does not");
                }
            for (uint64_t req : p.requests)
                if (!p.w->result(req)) fail("pad" + std::to_string(i) + "'s request " + std::to_string(req) + " was never answered");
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
