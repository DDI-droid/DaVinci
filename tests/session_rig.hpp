// Shared by the session tests: a node with simulated iPads over in-memory links, and a device speaking raw frames.
#pragma once
#include <doctest/doctest.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <deque>
#include <filesystem>
#include <functional>
#include <thread>

#include "davinci/payloads.hpp"
#include "davinci/save.hpp"
#include "davinci/session.hpp"
#include "davinci/sync_client.hpp"
#include "davinci/sync_server.hpp"
#include "step_until.hpp"
#include "test_world.hpp"

using namespace dv;
using namespace dv::sync;

namespace ss {
struct Note {
    float size;
    uint32_t color;
};
struct Pic {
    Hash128 image;
};
struct Outline {
    Hash128 points;
};
struct Path {
    uint32_t count;
    float pts[1024];
};
} // namespace ss

DV_FIELDS(ss::Note, size, color)
DV_FIELDS(ss::Pic, image)
DV_FIELDS(ss::Outline, points)
DV_DELIVERY(ss::Outline, ::dv::Delivery::Pushed, points)
DV_FIELDS(ss::Path, count, pts)

namespace dvtest {

struct TempDir {
    std::string path;
    TempDir() {
        char tmpl[] = "/tmp/dvsession-XXXXXX";
        path = mkdtemp(tmpl);
    }
    ~TempDir() { std::filesystem::remove_all(path); }
};

// A link that counts what it receives and can lose what it sends, like a connection dying mid-step.
struct Stats {
    std::atomic<uint64_t> received{0};
    std::atomic<bool> lose_sends{false}; // iPad to node
    std::atomic<bool> lose_node_sends{false};
    std::atomic<bool> duplicate_input_sends{false}; // iPad to node
    std::atomic<bool> duplicate_node_input_sends{false};
};

class TestLink : public sync::Link {
public:
    TestLink(std::unique_ptr<sync::Link> inner, std::shared_ptr<Stats> stats, bool node_end)
        : inner_(std::move(inner)), stats_(std::move(stats)), node_end_(node_end) {}
    bool send(const std::byte* p, size_t n) override {
        bool lose = node_end_ ? stats_->lose_node_sends.load() : stats_->lose_sends.load();
        if (lose) return inner_->up();
        bool duplicate = node_end_ ? stats_->duplicate_node_input_sends.load() : stats_->duplicate_input_sends.load();
        if (!duplicate || !n) return inner_->send(p, n);
        std::vector<std::byte> bytes(p, p + n), out;
        each_raw_frame(bytes, [&](const std::byte* frame, size_t size) {
            out.insert(out.end(), frame, frame + size);
            if (frame_kind(frame) == Msg::InputBatch) out.insert(out.end(), frame, frame + size);
        });
        if (!bytes.empty()) out.insert(out.end(), bytes.begin(), bytes.end());
        return inner_->send(out.data(), out.size());
    }
    void recv(std::vector<std::byte>& into) override {
        size_t before = into.size();
        inner_->recv(into);
        if (!node_end_) stats_->received += into.size() - before;
    }
    void recv_upto(std::vector<std::byte>& into, size_t most) override {
        size_t before = into.size();
        inner_->recv_upto(into, most);
        if (!node_end_) stats_->received += into.size() - before;
    }
    bool up() const override { return inner_->up(); }
    void close() override { inner_->close(); }
    void on_arrival(std::function<void()> f) override { inner_->on_arrival(std::move(f)); }

private:
    std::unique_ptr<sync::Link> inner_;
    std::shared_ptr<Stats> stats_;
    bool node_end_;
};

inline void register_types(World& w) {
    w.component<ss::Note>(Storage::Table);
    w.component<ss::Pic>(Storage::Table);
    w.component<ss::Outline>(Storage::Table);
    w.component<ss::Path>(Storage::Table);
}

struct Device {
    std::unique_ptr<World> world;
    std::unique_ptr<Client> client;
    std::shared_ptr<Stats> stats;
};

struct Rig {
    Timing timing;
    std::unique_ptr<World> node = test_world(0, size_t(1) << 30);
    std::unique_ptr<Server> server;
    std::vector<Device> ipads;

    explicit Rig(int n, Timing t = {60, 2, 2}) : timing(t) {
        server = std::make_unique<Server>(*node, 42, timing);
        register_types(*node);
        for (int i = 0; i < n; ++i) add();
        run(6);
    }
    void add(std::string storage = {}) {
        Device d;
        d.world = test_world(0, size_t(1) << 30);
        d.client = std::make_unique<Client>(*d.world, 3000 + uint64_t(ipads.size()), timing, storage);
        ipads.push_back(std::move(d));
        connect(int(ipads.size()) - 1);
    }
    void connect(int i) {
        auto [a, b] = loop_pair();
        auto& d = ipads[size_t(i)];
        d.stats = std::make_shared<Stats>();
        server->attach(std::make_unique<TestLink>(std::move(a), d.stats, true));
        d.client->connect(std::make_unique<TestLink>(std::move(b), d.stats, false));
    }
    void run(int rounds) {
        for (int r = 0; r < rounds; ++r) {
            node->step();
            for (auto& d : ipads) d.world->step();
        }
    }
    World& ip(int i) { return *ipads[size_t(i)].world; }
    Client& cl(int i) { return *ipads[size_t(i)].client; }
    Stats& stats(int i) { return *ipads[size_t(i)].stats; }
    Id viewer(int i) { return server->viewer_of(cl(i).device()); }
};

// A device speaking raw frames, for what a real client never sends on purpose.
struct RawDevice {
    std::unique_ptr<sync::Link> link;
    uint16_t device = 0;
    uint64_t epoch = 0;

    RawDevice(Server& server, World& node, uint64_t key) : RawDevice(server, node, key, loop_pair()) {}
    // node_end goes to the server; the device speaks through the other end.
    RawDevice(Server& server, World& node, uint64_t key, std::pair<std::unique_ptr<sync::Link>, std::unique_ptr<sync::Link>> ends) {
        server.attach(std::move(ends.first));
        link = std::move(ends.second);
        FrameWriter f;
        f.begin(Msg::Hello);
        f.w.u16(kProtocol);
        f.w.u64(key);
        f.w.u64(0);
        f.w.u64(0);
        f.w.u64(0);
        f.w.u32(0);
        f.w.u32(0);
        f.w.u64(0);
        f.w.u64(0);
        f.w.u64(0);
        f.w.u64(0);
        f.w.u64(0);
        f.w.u64(0);
        f.end();
        link->send(f.w.buf().data(), f.w.size());
        std::vector<std::byte> in;
        for (int i = 0; i < 2000 && !device; ++i) {
            node.step();
            link->recv(in);
            each_frame(in, [&](Msg kind, Reader& r) {
                if (kind != Msg::Welcome) return;
                device = r.u16();
                r.u64();
                r.u64();
                r.u64();
                r.id();
                r.u64();
                epoch = r.u64();
            });
            if (!device) std::this_thread::sleep_for(std::chrono::microseconds(200));
        }
    }
    void send(FrameWriter& f) { link->send(f.w.buf().data(), f.w.size()); }
};

inline void begin_batch(FrameWriter& f, uint64_t epoch, uint64_t seq) {
    f.begin(Msg::WriteBegin);
    f.w.u64(epoch);
    f.w.u64(seq);
    f.w.u64(seq);
    f.w.u64(0);
    f.end();
}

inline void end_batch(FrameWriter& f) {
    f.begin(Msg::WriteEnd);
    f.end();
}

inline void create(FrameWriter& f, Id id) {
    f.begin(Msg::Create);
    f.w.id(id);
    f.w.id(Id{});
    f.w.u32(0);
    f.end();
}

inline void set_note(FrameWriter& f, Id id, TypeId t, float size) {
    ss::Note n{size, 1};
    f.begin(Msg::Set);
    f.w.id(id);
    f.w.u32(t);
    f.w.u32(0);
    pack_value(f.w, &n, sizeof(n), 8);
    f.end();
}

inline void live_note(FrameWriter& f, uint64_t epoch, uint64_t tag, Id id, TypeId t, float size) {
    ss::Note n{size, 1};
    f.begin(Msg::Live);
    f.w.u64(epoch);
    f.w.u64(tag);
    f.w.id(id);
    f.w.u32(0);
    f.w.u32(1);
    f.w.u32(t);
    pack_value(f.w, &n, sizeof(n), 8);
    f.end();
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

// Byte counts are taken without the hash backstop's summaries in between.
inline const Timing kQuiet{60, 2, 100000};

} // namespace dvtest

using namespace dvtest;
