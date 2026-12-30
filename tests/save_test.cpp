#include <doctest/doctest.h>
#include <fcntl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

#include <csignal>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <random>
#include <thread>

#include "davinci/lib/board.hpp"
#include "davinci/lib/freehand.hpp"
#include "davinci/payloads.hpp"
#include "davinci/save.hpp"
#include "davinci/step_reads.hpp"
#include "slow_files.hpp"
#include "test_components.hpp"
#include "test_world.hpp"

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

std::string newest_journal(const std::string& dir) {
    std::string out;
    for (auto& f : std::filesystem::directory_iterator(dir))
        if (f.path().filename().string().rfind("journal-", 0) == 0 && f.path().string() > out) out = f.path();
    return out;
}

size_t count_files(const std::string& dir, const char* prefix) {
    size_t n = 0;
    for (auto& e : std::filesystem::directory_iterator(dir)) n += e.path().filename().string().rfind(prefix, 0) == 0;
    return n;
}

// Counts how often this thread reads a file, as the check that no step does would see it.
struct Reads {
    explicit Reads(std::string file) {
        path = std::move(file);
        count = 0;
    }
    ~Reads() { on_step_read = outer; }

    static inline std::string path;
    static inline int count = 0;
    InStep in;
    void (*outer)(const char*) = std::exchange(on_step_read, [](const char* what) { count += path == what; });
};

// What a crash in the middle of a write leaves at a journal's end.
void tear(const std::string& journal) {
    std::FILE* f = std::fopen(journal.c_str(), "ab");
    const uint32_t len = 4000;
    std::fwrite(&len, 4, 1, f);
    std::fwrite("partial", 7, 1, f);
    std::fclose(f);
}

// Every saved component of every element, as bytes, keyed by id and type.
std::map<std::pair<uint64_t, TypeId>, std::vector<std::byte>> contents(World& w) {
    std::map<std::pair<uint64_t, TypeId>, std::vector<std::byte>> out;
    Store& s = w.store();
    for (uint32_t ti = 1; ti < s.tables.n; ++ti)
        for (uint32_t r = 0; r < s.tables[ti].rows; ++r) {
            Id id = s.tables[ti].ids[r];
            out[{id.v, kNoType}] = {std::byte(s.parent(id).v & 0xff), std::byte(s.parent(id).v >> 40)};
            sync::each_component(w, id, [&](TypeId t, const void* v, size_t n) {
                if (s.type(t).flags & kTypeNoSave) return;
                auto* b = static_cast<const std::byte*>(v);
                out[{id.v, t}] = std::vector<std::byte>(b, b + n);
            });
        }
    return out;
}

} // namespace

DV_FIELDS(Shape, outline)

TEST_CASE("save: one writer per board folder; a second is refused, says so, and changes nothing") {
    TempDir dir;
    auto a = test_world(0, size_t(1) << 30);
    register_framework(*a);
    auto b = test_world(0, size_t(1) << 30);
    register_framework(*b);
    std::vector<std::string> notes;
    b->on_error = [&](const std::string& m) { notes.push_back(m); };
    Id e = a->create();
    {
        save::Saver first(*a, dir.path, 1);
        a->set(e, t::Pos{1, 2});
        a->step();
        {
            save::Saver second(*b, dir.path, 1);
            CHECK(!second.saving());
            for (int k = 0; k < 3; ++k) {
                b->set(b->create(), t::Pos{3, 4});
                b->step();
            }
        }
        CHECK(std::any_of(notes.begin(), notes.end(), [](const std::string& m) { return m.find("another writer holds this board") != std::string::npos; }));
        CHECK(first.saving());
        a->set(e, t::Pos{5, 6});
        a->step();
    }
    {
        save::Saver again(*a, dir.path, 1);
        CHECK(again.saving());
        a->step();
    }
    save::Loaded l = save::load(dir.path);
    REQUIRE(l.world);
    CHECK(contents(*l.world) == contents(*a));
}

TEST_CASE("save: a step that needs its changes durable queues a sync and never waits for the snapshot thread") {
    using namespace std::chrono_literals;
    constexpr auto kPatience = 20s;
    constexpr uint64_t kSnapshotEvery = 5, kNoForcedSync = 1000;
    TempDir dir;
    auto w = test_world(0, size_t(1) << 30);
    register_framework(*w);
    save::Saver saver(*w, dir.path, 7, save::Config{kSnapshotEvery, 2, kNoForcedSync});
    std::string first;
    for (auto& f : std::filesystem::directory_iterator(dir.path))
        if (f.path().filename().string().rfind("snap-", 0) == 0) first = f.path();
    REQUIRE(!first.empty());
    // The next snapshot reads this file first, so the snapshot thread waits on it until it is opened for writing.
    std::filesystem::remove(first);
    REQUIRE(mkfifo(first.c_str(), 0644) == 0);
    for (uint64_t k = 0; k < kSnapshotEvery; ++k) {
        w->set(w->create(), t::Pos{float(k), 0});
        w->step();
    }
    w->set(w->create(), t::Pos{1, 1});
    w->need_durable();
    uint64_t want = w->store().step + 1;
    std::atomic<bool> stepped{false};
    std::thread stepping([&] {
        w->step();
        stepped = true;
    });
    auto deadline = std::chrono::steady_clock::now() + kPatience;
    while (!stepped && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(10ms);
    CHECK(stepped);
    while (stepped && w->durable_step() < want && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(10ms);
    CHECK(w->durable_step() >= want);
    int fifo = ::open(first.c_str(), O_WRONLY);
    REQUIRE(fifo >= 0);
    ::close(fifo);
    stepping.join();
}

TEST_CASE("save: a board round-trips through snapshot and journal exactly") {
    TempDir dir;
    auto w = test_world(0, size_t(1) << 30);
    register_framework(*w);
    Payloads& payloads = w->payloads();
    {
        save::Saver saver(*w, dir.path, 77, save::Config{25, 2, 10});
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
    CHECK(save::payload_reader(dir.path)(any, bytes));
    size_t snaps = 0;
    for (auto& e : std::filesystem::directory_iterator(dir.path)) snaps += e.path().filename().string().rfind("snap-", 0) == 0;
    CHECK(snaps == 3);
}

TEST_CASE("save: a board loads into the world a given factory builds, such as one on a shared arena") {
    TempDir dir;
    auto w = test_world(0, size_t(1) << 30);
    register_framework(*w);
    {
        save::Saver saver(*w, dir.path, 78);
        for (int step = 0; step < 5; ++step) {
            w->set(w->create(), t::Pos{float(step), 1});
            w->step();
        }
    }
    World* made = nullptr;
    int calls = 0;
    save::Loaded l = save::load(dir.path, [&] {
        ++calls;
        std::unique_ptr<World> fresh = World::create(0, size_t(1) << 30);
        made = fresh.get();
        return fresh;
    });
    REQUIRE(l.world);
    CHECK(calls == 1);
    CHECK(l.world.get() == made);
    CHECK(l.step == w->step_number());
    CHECK(contents(*l.world) == contents(*w));
}

TEST_CASE("save: ids and device numbers are never handed out twice, even after a restart") {
    TempDir dir;
    auto w = test_world(0, size_t(1) << 30);
    Id gone;
    {
        save::Saver saver(*w, dir.path, 5, save::Config{3, 2, 1});
        for (int i = 0; i < 10; ++i) w->create();
        gone = w->create();
        w->step();
        w->destroy(gone);
        w->store().next_device = 12;
        for (int i = 0; i < 6; ++i) w->step();
        saver.flush();
    }
    save::Loaded l = save::load(dir.path);
    REQUIRE(l.world);
    CHECK(!l.world->alive(gone));
    CHECK(l.world->create().counter() > gone.counter());
    CHECK(l.world->store().next_device == 12);
}

TEST_CASE("save: payloads that no kept snapshot or journal refers to are deleted") {
    TempDir dir;
    auto w = test_world(0, size_t(1) << 30);
    Hash128 old_h, new_h;
    save::Config cfg{5, 1, 1};
    cfg.packs.pack_bytes = 1;
    {
        save::Saver saver(*w, dir.path, 6, cfg);
        Id e = w->create();
        float a[4] = {1, 2, 3, 4}, b[4] = {5, 6, 7, 8};
        old_h = w->payloads().put(a, sizeof(a));
        w->set(e, Shape{old_h});
        w->step();
        new_h = w->payloads().put(b, sizeof(b));
        w->set(e, Shape{new_h});
        for (int i = 0; i < 30; ++i) w->step();
        saver.flush();
    }
    std::vector<std::byte> bytes;
    CHECK(!save::payload_reader(dir.path)(old_h, bytes));
    CHECK(save::payload_reader(dir.path)(new_h, bytes));
}

TEST_CASE("save: a torn last record from a crash is ignored") {
    TempDir dir;
    auto w = test_world(0, size_t(1) << 30);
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

TEST_CASE("save: each journal record carries its checksum, so one with a flipped byte in its values is never loaded") {
    // The last record ends with Pos{3, 0}; this byte is in its x.
    constexpr uintmax_t kIntoLastX = 8 - 3;
    TempDir dir;
    auto w = test_world(0, size_t(1) << 30);
    Id e = w->create();
    {
        save::Saver saver(*w, dir.path, 1);
        for (int i = 0; i < 4; ++i) {
            w->set(e, t::Pos{float(i), 0});
            w->step();
        }
        saver.flush();
    }
    std::string journal = newest_journal(dir.path);
    {
        std::FILE* f = std::fopen(journal.c_str(), "r+b");
        std::fseek(f, long(std::filesystem::file_size(journal) - kIntoLastX), SEEK_SET);
        int was = std::fgetc(f);
        std::fseek(f, long(std::filesystem::file_size(journal) - kIntoLastX), SEEK_SET);
        std::fputc(was ^ 0x40, f);
        std::fclose(f);
    }
    save::Loaded l = save::load(dir.path);
    REQUIRE(l.world);
    CHECK(l.step == 3);
    CHECK(l.world->get<t::Pos>(e)->x == 2);
}

TEST_CASE("save: presence and scratch elements are never saved") {
    TempDir dir;
    auto w = test_world(0, size_t(1) << 30);
    register_framework(*w);
    Id pen, scratch, keep;
    {
        save::Saver saver(*w, dir.path, 1);
        pen = w->create();
        w->add<save::NotSaved>(pen);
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
    auto w = test_world(0, size_t(1) << 30);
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

TEST_CASE("save: a snapshot is taken once the journal reaches its set size, however few steps it holds") {
    // Never this many steps, so only a journal's size starts a snapshot.
    constexpr uint64_t kNeverBySteps = 1000000, kJournalBytes = 4096;
    constexpr int kSteps = 200;
    TempDir dir;
    auto w = test_world(0, size_t(1) << 30);
    Id e = w->create();
    save::Config cfg{kNeverBySteps, 3, 1};
    cfg.snapshot_bytes = kJournalBytes;
    {
        save::Saver saver(*w, dir.path, 1, cfg);
        for (int i = 0; i < kSteps; ++i) {
            w->set(e, t::Pos{float(i), 0});
            w->step();
        }
        saver.flush();
    }
    CHECK(count_files(dir.path, "snap-") > 1);
    for (auto& f : std::filesystem::directory_iterator(dir.path))
        if (f.path().filename().string().rfind("journal-", 0) == 0) CHECK(f.file_size() < 2 * kJournalBytes);
    save::Loaded l = save::load(dir.path);
    REQUIRE(l.world);
    CHECK(l.world->get<t::Pos>(e)->x == kSteps - 1);
}

TEST_CASE("save: the first record after a snapshot writes no id counter the snapshot already holds") {
    constexpr uint16_t kDevices = 64;
    constexpr uint64_t kNext = 100;
    TempDir dir;
    auto w = test_world(0, size_t(1) << 30);
    for (uint16_t d = 1; d < kDevices; ++d) w->store().set_next_counter(d, kNext);
    {
        save::Saver saver(*w, dir.path, 1);
        w->create();
        w->step();
        saver.flush();
    }
    std::vector<std::pair<uint16_t, uint64_t>> written;
    save::history(dir.path, 0, UINT64_MAX, [&](const save::Record& r) { written.insert(written.end(), r.counters.begin(), r.counters.end()); });
    REQUIRE(written.size() == 1);
    CHECK(written[0].first == 0);
    save::Loaded l = save::load(dir.path);
    REQUIRE(l.world);
    CHECK(l.world->store().next_counter(kDevices - 1) == kNext);
}

namespace {

// What loading a copy of the folder taken now gives, as after a crash: nothing more is written to the copy.
float x_after_crash(const std::string& dir, Id e) {
    TempDir copy;
    std::filesystem::copy(dir, copy.path, std::filesystem::copy_options::recursive | std::filesystem::copy_options::overwrite_existing);
    save::Loaded l = save::load(copy.path);
    REQUIRE(l.world);
    return l.world->get<t::Pos>(e)->x;
}

save::Config pos_saved_every(uint64_t steps) {
    save::Config cfg;
    cfg.save_every["t::Pos"] = steps;
    return cfg;
}

} // namespace

TEST_CASE("save: a rated value the node keeps changing is saved once an interval; a clean stop saves its last, a crash loses under an interval") {
    constexpr uint64_t kEvery = 10;
    constexpr int kSteps = 25;
    TempDir dir;
    auto w = test_world(0, size_t(1) << 30);
    Id e = w->create();
    w->set(e, t::Pos{-1, 0});
    w->step();
    float crashed;
    {
        save::Saver saver(*w, dir.path, 1, pos_saved_every(kEvery));
        for (int i = 0; i < kSteps; ++i) {
            w->set(e, t::Pos{float(i), 0});
            w->step();
        }
        saver.flush();
        crashed = x_after_crash(dir.path, e);
    }
    CHECK(crashed < kSteps - 1);
    CHECK(crashed > float(kSteps - 1 - int(kEvery)));
    size_t writes = 0;
    save::history(dir.path, 0, UINT64_MAX, [&](const save::Record& r) {
        writes += size_t(std::count_if(r.sets.begin(), r.sets.end(), [&](const save::Record::SetEntry& s) { return s.id.v == e.v; }));
    });
    CHECK(writes <= kSteps / kEvery + 1);
    save::Loaded l = save::load(dir.path);
    REQUIRE(l.world);
    CHECK(l.world->get<t::Pos>(e)->x == kSteps - 1);
}

TEST_CASE("save: a rated value is held while it changes and saved in the step after it settles") {
    constexpr uint64_t kNeverByInterval = 1000000;
    TempDir dir;
    auto w = test_world(0, size_t(1) << 30);
    Id e = w->create();
    w->set(e, t::Pos{-1, 0});
    w->step();
    save::Saver saver(*w, dir.path, 1, pos_saved_every(kNeverByInterval));
    for (int i = 0; i < 3; ++i) {
        w->set(e, t::Pos{float(i), 0});
        w->step();
    }
    saver.flush();
    CHECK(x_after_crash(dir.path, e) == -1);
    w->step();
    saver.flush();
    CHECK(x_after_crash(dir.path, e) == 2);
}

TEST_CASE("save: the save rate never holds a value an element gets first, nor an iPad's change, which it waits to see on disk") {
    constexpr uint64_t kNeverByInterval = 1000000;
    constexpr uint16_t kPad = 7;
    TempDir dir;
    auto w = test_world(0, size_t(1) << 30);
    save::Saver saver(*w, dir.path, 1, pos_saved_every(kNeverByInterval));
    Id e = w->create();
    w->set(e, t::Pos{1, 0});
    w->step();
    saver.flush();
    CHECK(x_after_crash(dir.path, e) == 1);
    Author node = w->author();
    w->set_author(Author{kPad, 0});
    w->set(e, t::Pos{2, 0});
    w->step();
    w->set_author(node);
    saver.flush();
    CHECK(x_after_crash(dir.path, e) == 2);
}

TEST_CASE("save: a history query reads the journals that hold its steps and returns exactly those steps") {
    constexpr uint64_t kSnapshotEvery = 5, kFrom = 12, kTo = 17;
    constexpr int kSteps = 30;
    TempDir dir;
    auto w = test_world(0, size_t(1) << 30);
    Id e = w->create();
    {
        save::Saver saver(*w, dir.path, 1, save::Config{kSnapshotEvery, 10, 1});
        for (int i = 0; i < kSteps; ++i) {
            w->set(e, t::Pos{float(i), 0});
            w->step();
        }
        saver.flush();
    }
    REQUIRE(count_files(dir.path, "journal-") > 3);
    std::vector<uint64_t> steps;
    save::history(dir.path, kFrom, kTo, [&](const save::Record& r) { steps.push_back(r.step); });
    REQUIRE(steps.size() == kTo - kFrom + 1);
    for (size_t k = 0; k < steps.size(); ++k) CHECK(steps[k] == kFrom + k);
}

TEST_CASE("save: a history query seeks inside a closed journal through its step index, never reading the records before") {
    // One journal of many records; the first record is damaged, which only a query reading from the start meets.
    constexpr uint64_t kNeverBySteps = 1000000, kFrom = 150, kTo = 160;
    constexpr int kSteps = 200;
    constexpr uintmax_t kIntoFirstRecord = 24 + 8 + 2;
    TempDir dir;
    auto w = test_world(0, size_t(1) << 30);
    Id e = w->create();
    {
        save::Saver saver(*w, dir.path, 1, save::Config{kNeverBySteps, 3, 1});
        for (int i = 0; i < kSteps; ++i) {
            w->set(e, t::Pos{float(i), 0});
            w->step();
        }
    }
    std::string journal = newest_journal(dir.path);
    REQUIRE(count_files(dir.path, "journal-") == 1);
    {
        std::FILE* f = std::fopen(journal.c_str(), "r+b");
        std::fseek(f, long(kIntoFirstRecord), SEEK_SET);
        int was = std::fgetc(f);
        std::fseek(f, long(kIntoFirstRecord), SEEK_SET);
        std::fputc(was ^ 0x01, f);
        std::fclose(f);
    }
    std::vector<uint64_t> steps;
    save::history(dir.path, kFrom, kTo, [&](const save::Record& r) { steps.push_back(r.step); });
    REQUIRE(steps.size() == kTo - kFrom + 1);
    CHECK(steps.front() == kFrom);
    size_t early = 0;
    save::history(dir.path, 1, 10, [&](const save::Record&) { ++early; });
    CHECK(early == 0);
}

TEST_CASE("save: a journal torn by a crash right after a rotation is cut back on restart; later history and snapshots continue") {
    TempDir dir;
    auto w = test_world(0, size_t(1) << 30);
    Id e = w->create();
    {
        save::Saver saver(*w, dir.path, 4, save::Config{5, 3, 1});
        for (int i = 0; i < 10; ++i) {
            w->set(e, t::Pos{float(i), 0});
            w->step();
        }
        saver.flush();
    }
    tear(newest_journal(dir.path));
    save::Loaded l = save::load(dir.path);
    REQUIRE(l.world);
    uint64_t resumed = l.step;
    size_t snaps_before = count_files(dir.path, "snap-");
    {
        save::Saver saver(*l.world, dir.path, 4, save::Config{5, 3, 1});
        for (int i = 0; i < 12; ++i) {
            l.world->set(e, t::Pos{float(100 + i), 0});
            l.world->step();
        }
        saver.flush();
    }
    save::Loaded again = save::load(dir.path);
    REQUIRE(again.world);
    CHECK(again.step == resumed + 12);
    CHECK(again.world->get<t::Pos>(e)->x == 111);
    CHECK(count_files(dir.path, "snap-") > snaps_before - 1);
    size_t records = 0;
    save::history(dir.path, resumed + 1, resumed + 12, [&](const save::Record&) { ++records; });
    CHECK(records == 12);
}

TEST_CASE("save: a board that opens reads and checks its journal once, and still notices an end that is torn before or after that") {
    TempDir dir;
    auto w = test_world(0, size_t(1) << 30);
    const Id e = w->create();
    const auto save_steps = [&](World& in, int steps, save::Journals read) {
        save::Saver saver(in, dir.path, 1, {}, std::move(read));
        for (int i = 0; i < steps; ++i) {
            in.set(e, t::Pos{float(in.step_number()), 0});
            in.step();
        }
    };
    save_steps(*w, 10, {});
    const std::string journal = newest_journal(dir.path);
    const auto whole = std::filesystem::file_size(journal);
    bool before = false, after = false;
    SUBCASE("a whole one") {}
    SUBCASE("torn before it is loaded") { before = true; }
    SUBCASE("torn once it is loaded") { after = true; }
    if (before) tear(journal);

    save::Loaded l = [&] {
        const Reads reads(journal);
        save::Loaded loaded = save::load(dir.path);
        CHECK(Reads::count == 1);
        return loaded;
    }();
    REQUIRE(l.world);
    CHECK(l.step == w->step_number());
    if (after) tear(journal);
    {
        const Reads reads(journal);
        save_steps(*l.world, 0, std::move(l.journals));
        CHECK(Reads::count == (after ? 1 : 0));
    }
    CHECK(std::filesystem::file_size(journal) == whole);
    CHECK(count_files(dir.path, "snap-") == 1);

    save_steps(*l.world, 5, {});
    save::Loaded again = save::load(dir.path);
    REQUIRE(again.world);
    CHECK(again.step == l.step + 5);
    CHECK(again.warning.empty());
    CHECK(again.world->get<t::Pos>(e)->x == l.world->get<t::Pos>(e)->x);
}

TEST_CASE("save: collection reads what each snapshot and closed journal names from its list; without one, a kept journal that cannot be read in full stops it") {
    TempDir dir;
    auto w = test_world(0, size_t(1) << 30);
    const char text[] = "nobody refers to this";
    Hash128 orphan = content_hash(text, sizeof(text));
    save::Config cfg{5, 3, 1};
    cfg.packs.pack_bytes = 1;
    save::Saver saver(*w, dir.path, 8, cfg);
    Id e = w->create();
    for (int i = 0; i < 12; ++i) {
        w->set(e, t::Pos{float(i), 1});
        w->step();
    }
    saver.flush();
    std::string oldest = "journal-00000000000000000000.dvj";
    REQUIRE(std::filesystem::exists(dir.path + "/" + oldest));
    CHECK(std::filesystem::exists(dir.path + "/refs/" + oldest));
    CHECK(std::filesystem::exists(dir.path + "/refs/snap-00000000000000000005.dvs"));
    {
        std::FILE* f = std::fopen((dir.path + "/" + oldest).c_str(), "r+b");
        uint32_t junk = 0;
        std::fwrite(&junk, 4, 1, f);
        std::fclose(f);
    }
    bool listed = true;
    SUBCASE("with its list") {}
    SUBCASE("without its list") {
        std::filesystem::remove(dir.path + "/refs/" + oldest);
        listed = false;
    }
    auto packs = save::Packs::open(dir.path);
    REQUIRE(packs->append(orphan, std::as_bytes(std::span(text))));
    REQUIRE(packs->sync());
    for (int i = 0; i < 6; ++i) {
        w->set(e, t::Pos{float(20 + i), 1});
        w->step();
    }
    saver.flush();
    CHECK(count_files(dir.path, "snap-") == 4);
    CHECK(packs->has(orphan) != listed);
}

TEST_CASE("ink: a stroke being drawn when its device stopped is finished from its saved samples on load") {
    TempDir dir;
    auto w = test_world(0, size_t(1) << 30);
    board::Library lib(*w);
    Id root = lib.open();
    std::vector<ink::Sample> pts;
    for (int i = 0; i < 300; ++i) pts.push_back({float(i) * 2, 40 + 20 * std::sin(float(i) * 0.1f), 0.5f, float(i) * 4.17f});
    Id s;
    Hash128 drawn;
    {
        save::Saver saver(*w, dir.path, 3);
        s = ink::begin(*w, ink::Brush{}, ink::Pen{}, Placement{}, root);
        for (size_t i = 0; i < pts.size(); i += 10) {
            ink::add(*w, s, std::span<const ink::Sample>(pts).subspan(i, 10));
            w->step();
        }
        drawn = w->get<ink::Stroke>(s)->outline;
        saver.flush();
    }
    save::Loaded l = save::load(dir.path);
    REQUIRE(l.world);
    l.world->payloads().backing = save::payload_reader(dir.path);
    REQUIRE(l.world->alive(s));
    CHECK(!l.world->has<ink::Input>(s));
    CHECK(!l.world->has<ink::Unsettled>(s));
    CHECK(l.world->get<ink::Stroke>(s)->outline == drawn);
    board::Library again(*l.world);
    again.open();
    CHECK(l.world->has<ink::Unfinished>(s));
    load_all(*l.world);
    const ink::Stroke* st = l.world->get<ink::Stroke>(s);
    REQUIRE(st);
    CHECK(st->complete == 1);
    size_t saved = pts.size() / packed::kBlock * packed::kBlock;
    CHECK(l.world->get<ink::Stroke>(s)->nsamples == saved);
    Id expect = ink::create(*l.world, std::span<const ink::Sample>(pts.data(), saved), ink::Brush{});
    std::vector<Vec2> got = ink::outline(*l.world, s), want = ink::outline(*l.world, expect);
    REQUIRE(got.size() == want.size());
    CHECK(std::memcmp(got.data(), want.data(), got.size() * sizeof(Vec2)) == 0);
}

namespace {

std::string saved_file(const std::string& dir, const char* kind, uint64_t step) {
    char name[64];
    std::snprintf(name, sizeof(name), "/%s-%020llu.%s", kind, (unsigned long long)step, kind[0] == 's' ? "dvs" : "dvj");
    return dir + name;
}

} // namespace

TEST_CASE("save: a gap in the saved history loads the board up to it, says so, and saving goes on from there") {
    TempDir dir;
    save::Config cfg;
    cfg.snapshot_every = 5;
    cfg.keep_snapshots = 10;
    {
        auto w = test_world(0, size_t(1) << 30);
        register_framework(*w);
        w->component<t::Pos>(Storage::Table);
        save::Saver saver(*w, dir.path, 1, cfg);
        Id e = w->create();
        for (int i = 0; i < 23; ++i) {
            w->set(e, t::Pos{float(i), 0});
            w->step();
        }
        saver.flush();
    }
    for (uint64_t step : {10, 15, 20}) std::filesystem::remove(saved_file(dir.path, "snap", step));
    std::filesystem::remove(saved_file(dir.path, "journal", 5));
    save::Loaded l = save::load(dir.path, size_t(1) << 30);
    REQUIRE(l.world);
    CHECK(l.step == 5);
    CHECK(!l.warning.empty());
    {
        save::Saver saver(*l.world, dir.path, 1, cfg);
        for (int i = 0; i < 3; ++i) l.world->step();
        saver.flush();
    }
    save::Loaded again = save::load(dir.path, size_t(1) << 30);
    REQUIRE(again.world);
    CHECK(again.step == 8);
    CHECK(again.warning.empty());
}

TEST_CASE("save: a snapshot that cannot be written whole stops saving, says so, and leaves no temporary file behind") {
    // Room for the lock file, not for a snapshot.
    constexpr rlim_t kRoom = 16;
    TempDir dir;
    auto w = test_world(0, size_t(1) << 30);
    register_framework(*w);
    w->component<t::Pos>(Storage::Table);
    w->set(w->create(), t::Pos{1, 2});
    std::vector<std::string> errors;
    w->on_error = [&](const std::string& m) { errors.push_back(m); };
    std::signal(SIGXFSZ, SIG_IGN);
    rlimit old{};
    getrlimit(RLIMIT_FSIZE, &old);
    rlimit cap = old;
    cap.rlim_cur = kRoom;
    setrlimit(RLIMIT_FSIZE, &cap);
    {
        save::Saver saver(*w, dir.path, 1);
        CHECK(!saver.saving());
        // The saver's reports reach the world on its next step.
        w->step();
    }
    setrlimit(RLIMIT_FSIZE, &old);
    size_t temps = 0;
    for (auto& f : std::filesystem::recursive_directory_iterator(dir.path)) temps += f.path().extension() == ".tmp";
    CHECK(temps == 0);
    CHECK(std::any_of(errors.begin(), errors.end(), [](const std::string& m) { return m.find("cannot write a snapshot") != std::string::npos; }));
}

TEST_CASE("save: a disk error stops saving and is reported; no record is ever written after a failed one") {
    TempDir dir;
    auto w = test_world(0, size_t(1) << 30);
    register_framework(*w);
    w->component<t::Pos>(Storage::Table);
    std::vector<std::string> errors;
    w->on_error = [&](const std::string& m) { errors.push_back(m); };
    Id e = w->create();
    {
        save::Saver saver(*w, dir.path, 1);
        for (int i = 0; i < 4; ++i) {
            w->set(e, t::Pos{float(i), 0});
            w->step();
        }
        saver.flush();
        std::string journal = newest_journal(dir.path);
        auto size = std::filesystem::file_size(journal);
        std::signal(SIGXFSZ, SIG_IGN);
        rlimit old{};
        getrlimit(RLIMIT_FSIZE, &old);
        rlimit cap = old;
        cap.rlim_cur = rlim_t(size);
        setrlimit(RLIMIT_FSIZE, &cap);
        for (int i = 4; i < 8; ++i) {
            w->set(e, t::Pos{float(i), 0});
            w->step();
        }
        saver.flush();
        setrlimit(RLIMIT_FSIZE, &old);
        w->step();
        CHECK(!saver.saving());
        CHECK(std::filesystem::file_size(journal) == size);
    }
    CHECK(errors.size() == 1);
    save::Loaded l = save::load(dir.path, size_t(1) << 30);
    REQUIRE(l.world);
    CHECK(l.step == 4);
    CHECK(l.warning.empty());
    CHECK(l.world->get<t::Pos>(e)->x == 3);
}
