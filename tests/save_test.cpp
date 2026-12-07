#include <doctest/doctest.h>
#include <unistd.h>

#include <filesystem>
#include <random>

#include "davinci/save.hpp"
#include "davinci/sync_client.hpp"
#include "test_components.hpp"

using namespace dv;

namespace {

struct TempDir {
    std::string path;
    TempDir() {
        char tmpl[] = "/tmp/dvsave-XXXXXX";
        path = mkdtemp(tmpl);
    }
    ~TempDir() { std::filesystem::remove_all(path); }
};

struct Shape {
    Hash128 outline;
};

// Every saved component of every element, as bytes, keyed by id and type.
std::map<std::pair<uint64_t, TypeId>, std::vector<std::byte>> contents(World& w) {
    std::map<std::pair<uint64_t, TypeId>, std::vector<std::byte>> out;
    Store& s = w.store();
    for (uint32_t ti = 1; ti < s.tables.n; ++ti)
        for (uint32_t r = 0; r < s.tables[ti].rows; ++r) {
            Id id = s.tables[ti].ids[r];
            out[{id.v, kNoType}] = {std::byte(s.parent(id).v & 0xff), std::byte(s.parent(id).v >> 40)};
            sync::each_component(w, id, Id{}, [&](TypeId t, const void* v, size_t n) {
                if (s.type(t).flags & kTypeNoSave) return;
                auto* b = static_cast<const std::byte*>(v);
                out[{id.v, t}] = std::vector<std::byte>(b, b + n);
            });
        }
    return out;
}

} // namespace

DV_FIELDS(Shape, outline)

TEST_CASE("save: a board round-trips through snapshot and journal exactly") {
    TempDir dir;
    auto w = World::create(0, size_t(1) << 30);
    register_framework(*w);
    Payloads payloads;
    {
        save::Saver saver(*w, dir.path, 77, save::Config{25, 2, 10}, &payloads);
        std::mt19937 rng(9);
        std::vector<Id> ids;
        for (int step = 0; step < 120; ++step) {
            for (int k = 0; k < 20; ++k) {
                int op = int(rng() % 10);
                if (op < 4 || ids.empty()) {
                    Id e = w->create(ids.empty() || rng() % 2 ? Id{} : ids[rng() % ids.size()]);
                    w->set(e, t::Pos{float(rng() % 100), float(step)});
                    if (rng() % 3 == 0) w->set(e, t::Selected{uint32_t(rng())});
                    if (rng() % 4 == 0) w->add<t::Frozen>(e);
                    ids.push_back(e);
                } else if (op < 6) {
                    w->set(ids[rng() % ids.size()], t::Vel{1, float(step)});
                } else if (op < 7) {
                    w->remove<t::Selected>(ids[rng() % ids.size()]);
                } else if (op < 8) {
                    w->set_parent(ids[rng() % ids.size()], ids[rng() % ids.size()]);
                } else if (op < 9) {
                    size_t i = rng() % ids.size();
                    w->destroy(ids[i]);
                    ids.erase(ids.begin() + long(i));
                    ids.erase(std::remove_if(ids.begin(), ids.end(), [&](Id x) { return !w->alive(x); }), ids.end());
                } else {
                    float data[8] = {float(step), float(k)};
                    Hash128 h = payloads.put(data, sizeof(data));
                    w->set(ids[rng() % ids.size()], Shape{h});
                }
            }
            w->step();
        }
        saver.flush();
    }
    save::Loaded l = save::load(dir.path);
    REQUIRE(l.world);
    CHECK(l.board_id == 77);
    CHECK(l.step == w->step_number());
    CHECK(contents(*l.world) == contents(*w));
    Hash128 any;
    w->query<const Shape>().each([&](Id, const Shape& s) { any = s.outline; });
    std::vector<std::byte> bytes;
    CHECK(save::load_payload(dir.path, any, bytes));
    size_t snaps = 0;
    for (auto& e : std::filesystem::directory_iterator(dir.path)) snaps += e.path().filename().string().rfind("snap-", 0) == 0;
    CHECK(snaps == 3);
}

TEST_CASE("save: a torn last record from a crash is ignored") {
    TempDir dir;
    auto w = World::create(0, size_t(1) << 30);
    Id e;
    {
        save::Saver saver(*w, dir.path, 1);
        e = w->create();
        w->set(e, t::Pos{1, 1});
        w->step();
        w->set(e, t::Pos{2, 2});
        w->step();
        saver.flush();
    }
    std::string journal;
    for (auto& f : std::filesystem::directory_iterator(dir.path))
        if (f.path().filename().string().rfind("journal-", 0) == 0) journal = f.path();
    std::filesystem::resize_file(journal, std::filesystem::file_size(journal) - 5);
    save::Loaded l = save::load(dir.path);
    REQUIRE(l.world);
    REQUIRE(l.world->alive(e));
    CHECK(l.world->get<t::Pos>(e)->x == 1);
}

TEST_CASE("save: presence and scratch elements are never saved") {
    TempDir dir;
    auto w = World::create(0, size_t(1) << 30);
    register_framework(*w);
    Id pen, scratch, keep;
    {
        save::Saver saver(*w, dir.path, 1);
        pen = w->create();
        w->add<Transient>(pen);
        w->set(pen, t::Pos{5, 5});
        scratch = w->create();
        w->set(scratch, t::Pos{6, 6});
        keep = w->create();
        w->set(keep, t::Pos{7, 7});
        w->step();
        w->add<save::NotSaved>(scratch);
        w->step();
        w->remove<save::NotSaved>(scratch);
        w->set(scratch, t::Pos{8, 8});
        w->step();
        w->add<save::NotSaved>(keep);
        w->step();
    }
    save::Loaded l = save::load(dir.path);
    REQUIRE(l.world);
    CHECK(!l.world->alive(pen));
    CHECK(!l.world->alive(keep));
    REQUIRE(l.world->alive(scratch));
    CHECK(l.world->get<t::Pos>(scratch)->x == 8);
}

TEST_CASE("save: history records who changed what at which step") {
    TempDir dir;
    auto w = World::create(0, size_t(1) << 30);
    save::Saver saver(*w, dir.path, 1);
    Id e = w->create();
    w->set(e, t::Pos{1, 1});
    w->step();
    w->system("agent", [&](World& wd) { wd.set(e, t::Pos{2, 2}); }, Author{0, 5});
    w->step();
    saver.flush();
    bool by_agent = false;
    save::history(dir.path, 0, 100, [&](const save::Record& r) {
        for (auto& s : r.sets) by_agent |= s.id == e && s.author.agent == 5 && r.step == 2;
    });
    CHECK(by_agent);
}

TEST_CASE("save: the node restarts from disk and iPads rejoin the new run") {
    TempDir dir;
    sync::Timing timing{60, 2, 2};
    auto ipad = World::create(0, size_t(1) << 30);
    sync::Client client(*ipad, 5, timing);
    Id ball, mine;
    {
        auto node = World::create(0, size_t(1) << 30);
        sync::Server server(*node, 9, timing);
        save::Saver saver(*node, dir.path, 9, save::Config{}, &server.payloads);
        ball = node->create();
        node->set(ball, t::Pos{3, 3});
        auto [a, b] = sync::loop_pair();
        server.attach(std::move(a));
        client.connect(std::move(b));
        for (int i = 0; i < 8; ++i) {
            node->step();
            ipad->step();
        }
        REQUIRE(client.joined());
        mine = ipad->create();
        ipad->set(mine, t::Pos{4, 4});
        for (int i = 0; i < 8; ++i) {
            node->step();
            ipad->step();
        }
        REQUIRE(node->alive(mine));
        saver.flush();
    }
    client.disconnect();
    ipad->set(mine, t::Pos{9, 9});
    ipad->step();

    save::Loaded l = save::load(dir.path);
    REQUIRE(l.world);
    sync::Server server(*l.world, l.board_id, timing);
    auto [a, b] = sync::loop_pair();
    server.attach(std::move(a));
    client.connect(std::move(b));
    for (int i = 0; i < 12; ++i) {
        l.world->step();
        ipad->step();
    }
    REQUIRE(client.joined());
    CHECK(l.world->alive(ball));
    CHECK(ipad->alive(ball));
    CHECK(l.world->get<t::Pos>(mine)->x == 9);
}
