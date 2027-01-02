#include <doctest/doctest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <future>
#include <mutex>
#include <new>
#include <random>
#include <stdexcept>
#include <thread>

#include "davinci/copy.hpp"
#include "davinci/framework.hpp"
#include "davinci/payloads.hpp"
#include "davinci/save.hpp"
#include "../core/src/copy_block.hpp"
#include "scratch_dir.hpp"
#include "test_components.hpp"
#include "test_world.hpp"

using namespace dv;

namespace copied {
struct Look {
    float size = 0, hue = 0, light = 0;
};
struct Count {
    uint64_t made = 0;
    uint32_t speed = 0;
};
struct Message {
    uint32_t number = 0;
};
struct Shot {
    Hash128 picture;
};
// Known to a copy's system only, until it hands one in.
struct Score {
    int32_t points = 0;
};
} // namespace copied
DV_FIELDS(copied::Look, size, hue, light)
DV_FIELDS(copied::Count, made, speed)
DV_FIELDS(copied::Message, number)
DV_LOCAL(copied::Message)
DV_FIELDS(copied::Shot, picture)
DV_FIELDS(copied::Score, points)

namespace {

using namespace copied;
using Clock = std::chrono::steady_clock;
using std::chrono::duration;

constexpr auto kPatience = std::chrono::seconds(10);
constexpr size_t kReserve = size_t(4) << 30;
// More changes than the board's list of them holds.
constexpr size_t kMoreThanListed = size_t(300) << 10;
constexpr size_t kLarge = size_t(1) << 20;
// The sanitizers make every read and write several times slower.
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
constexpr bool kSanitized = true;
#else
constexpr bool kSanitized = false;
#endif

double seconds_since(Clock::time_point t) { return duration<double>(Clock::now() - t).count(); }

// Stops a thread where it next takes at least so much memory at once, as a copy does when it reads much from the board: a known point, however fast the machine is.
class StopPoint {
public:
    static constexpr size_t kNone = SIZE_MAX;
    void set(size_t bytes) { bytes_ = bytes; }
    // On the thread itself.
    void takes(size_t bytes) {
        if (bytes < bytes_) return;
        std::unique_lock<std::mutex> g(m_);
        bytes_ = kNone;
        stopped_ = true;
        cv_.notify_all();
        cv_.wait(g, [&] { return !stopped_; });
    }
    bool reached() {
        std::unique_lock<std::mutex> g(m_);
        return cv_.wait_for(g, kPatience, [&] { return stopped_; });
    }
    void go_on(size_t bytes) {
        std::lock_guard<std::mutex> g(m_);
        if (!stopped_) return;
        bytes_ = bytes;
        stopped_ = false;
        cv_.notify_all();
    }

private:
    std::mutex m_;
    std::condition_variable cv_;
    size_t bytes_ = kNone;
    bool stopped_ = false;
};
thread_local StopPoint* t_stop_point = nullptr;

} // namespace

__attribute__((noinline)) void* operator new(size_t n) {
    if (t_stop_point) t_stop_point->takes(n);
    if (void* p = std::malloc(n ? n : 1)) return p;
    throw std::bad_alloc();
}
__attribute__((noinline)) void* operator new(size_t n, const std::nothrow_t&) noexcept { return std::malloc(n ? n : 1); }
__attribute__((noinline)) void operator delete(void* p) noexcept { std::free(p); }
__attribute__((noinline)) void operator delete(void* p, size_t) noexcept { std::free(p); }

namespace {

// A board as a node runs it: whatever writes it does so inside a step.
struct Board {
    explicit Board(size_t reserve = kReserve) : world(test_world(0, reserve)) {}
    std::unique_ptr<World> world;
    World* operator->() { return world.get(); }

    void in_step(World::SystemFn f) {
        world->system("test.write", std::move(f), once());
        world->step();
    }
    // Steps without a pause until done; false when that takes too long.
    bool step_until(const std::function<bool()>& done) {
        for (const auto late = Clock::now() + kPatience; !done(); world->step())
            if (Clock::now() > late) return false;
        return true;
    }
    template <class T> bool step_until_set(Id id, const std::function<bool(const T&)>& right) {
        return step_until([&] {
            const T* v = world->get<T>(id);
            return v && right(*v);
        });
    }
};

// An asynchronous system that does on its copy what the test tells it, one thing at a time.
class OnCopy {
public:
    OnCopy(Board& board, const std::string& name, Author author = {}) {
        board->system(name, [s = shared_](World& w) { s->work(w); }, asynchronous, author);
        REQUIRE(board.step_until([&] { return shared_->started.load(); }));
    }
    ~OnCopy() {
        shared_->stop_point.go_on(StopPoint::kNone);
        std::lock_guard<std::mutex> g(shared_->m);
        shared_->quit = true;
        shared_->cv.notify_all();
    }
    // Runs f on the copy; the board stands still until it's done.
    void operator()(World::SystemFn f) {
        begin(std::move(f));
        std::unique_lock<std::mutex> g(shared_->m);
        REQUIRE(shared_->cv.wait_for(g, kPatience, [&] { return !shared_->next; }));
    }
    void begin(World::SystemFn f, size_t stop_at = StopPoint::kNone) {
        std::lock_guard<std::mutex> g(shared_->m);
        shared_->stop_point.set(stop_at);
        shared_->next = std::move(f);
        shared_->cv.notify_all();
    }
    // Returns once f takes so much memory at once, where it stays until go_on().
    void begin_and_stop(World::SystemFn f, size_t stop_at) {
        begin(std::move(f), stop_at);
        REQUIRE(shared_->stop_point.reached());
    }
    void go_on() { shared_->stop_point.go_on(StopPoint::kNone); }
    void go_on_and_stop(size_t stop_at) {
        shared_->stop_point.go_on(stop_at);
        REQUIRE(shared_->stop_point.reached());
    }
    bool busy() {
        std::lock_guard<std::mutex> g(shared_->m);
        return bool(shared_->next);
    }
    // Pushes and steps until the board has it.
    void push_to(Board& board) {
        (*this)([](World& w) { push(w); });
        board->step();
    }

private:
    struct Shared {
        std::mutex m;
        std::condition_variable cv;
        std::function<void(World&)> next;
        bool quit = false;
        std::atomic<bool> started{false};
        StopPoint stop_point;

        void work(World& w) {
            t_stop_point = &stop_point;
            started = true;
            std::unique_lock<std::mutex> g(m);
            for (;;) {
                cv.wait(g, [&] { return quit || next; });
                if (quit) return;
                const World::SystemFn f = next;
                g.unlock();
                f(w);
                g.lock();
                next = nullptr;
                cv.notify_all();
            }
        }
    };
    std::shared_ptr<Shared> shared_ = std::make_shared<Shared>();
};

// What the authors of asynchronous systems were told.
struct News {
    struct Line {
        uint16_t agent;
        std::string text;
        bool crashed;
    };
    std::vector<Line> lines;
    explicit News(Board& board) {
        on_async_news(*board.world, [this](const std::string& system, Author a, const std::string& what, bool crashed) {
            lines.push_back({a.agent, system + ": " + what, crashed});
        });
    }
    long count(const std::string& part) const {
        return std::count_if(lines.begin(), lines.end(), [&](const Line& l) { return l.text.find(part) != std::string::npos; });
    }
};

// Score as code written later has it, with one more field.
TypeDesc wider_score() {
    TypeDesc d = describe<Score>();
    d.size = 8;
    d.fields.push_back({"bonus", 4, 4, 1, Scalar::I32});
    d.defaults = {};
    return d;
}
struct WiderScore {
    int32_t points, bonus;
};
WiderScore wide(const World& w, Id id) {
    const TypeId t = w.store().find_type("copied::Score");
    const void* v = t != kNoType && w.store().type(t).size == sizeof(WiderScore) ? w.store().get(id, t) : nullptr;
    return v ? *static_cast<const WiderScore*>(v) : WiderScore{-1, -1};
}

std::string text_of(Id id) { return std::to_string(id.device()) + ":" + std::to_string(id.counter()); }

// The first thing that differs between a board and a copy of it; empty when nothing does.
std::string difference(World& board, World& copy) {
    const Store &a = board.store(), &b = copy.store();
    if (a.live_entities() != b.live_entities()) return std::to_string(b.live_entities()) + " entities, not " + std::to_string(a.live_entities());
    for (size_t ti = 1; ti < a.tables.n; ++ti)
        for (uint32_t row = 0; row < a.tables[ti].rows; ++row) {
            const Id id = a.tables[ti].ids[row];
            if (!b.alive(id)) return text_of(id) + " is missing";
            if (a.parent(id) != b.parent(id)) return text_of(id) + " is under " + text_of(b.parent(id)) + ", not " + text_of(a.parent(id));
            for (TypeId t = 0; t < a.type_count(); ++t) {
                const TypeInfo& type = a.type(t);
                const TypeId there = b.find_type(type.name.view(), type.layout_hash);
                const void* x = a.get(id, t);
                const void* y = there == kNoType ? nullptr : b.get(id, there);
                if (!x != !y) return text_of(id) + (x ? " lacks " : " still has ") + type.name.p;
                if (x && !same_value(type, x, y)) return text_of(id) + " has another " + type.name.p;
            }
        }
    return {};
}

// A few changes of every kind the store knows.
struct Churn {
    std::mt19937 rng{7};
    std::vector<Id> live;

    Id any() { return live.empty() ? Id{} : live[rng() % live.size()]; }
    float number() { return float(rng() % 1000); }
    void operator()(World& w) {
        for (int i = 0; i < 10; ++i) one(w);
    }
    void one(World& w) {
        const Id id = any();
        const uint32_t what = live.size() < 20 ? 0 : rng() % 10;
        if (what <= 1) {
            live.push_back(w.create(id));
            w.set(live.back(), t::Pos{number(), number()});
        } else if (what == 2) {
            w.destroy(id);
            std::erase(live, id);
        } else if (what == 3) w.set(id, t::Vel{number(), number()});
        else if (what == 4) w.remove<t::Vel>(id);
        else if (what == 5) w.set(id, t::Selected{uint32_t(rng())});
        else if (what == 6) w.remove<t::Selected>(id);
        else if (what == 7) w.set_parent(id, any());
        else if (what == 8) w.add<t::Frozen>(id);
        else w.set(id, t::Link{any(), {any(), any()}});
    }
};

void spin(double seconds) {
    for (const auto from = Clock::now(); seconds_since(from) < seconds;) {}
}

// A type so large that a copy takes memory for one value or event of it alone.
TypeDesc large(size_t size = kLarge) {
    TypeDesc d;
    d.name = "copied::Large" + std::to_string(size);
    d.size = uint32_t(size);
    d.storage = Storage::Sparse;
    return d;
}

void set_large(World& w, Id id, size_t size) {
    const std::vector<std::byte> value(size, std::byte(1));
    w.set_raw(id, w.component(large(size)), value.data());
}

// Begins a wait and returns once only the board can end it: the copy has read which changes are listed, and stopped at a large event for someone else.
void fall_asleep(Board& board, OnCopy& copy, World::SystemFn sleep) {
    board.in_step([](World& w) {
        const std::vector<std::byte> event(kLarge);
        w.send_raw(w.create(), w.component(large()), event.data(), event.size());
    });
    copy.begin_and_stop(std::move(sleep), kLarge);
    copy.go_on();
}

// An asynchronous system that runs until the test says that it ended, whatever the board asks of it.
class UntilTold final : public AsyncRun {
public:
    UntilTold(const CopyStart& start, const bool& ended) : ended_(ended), block_(make_copy_block(memory_.get(), start)) {}
    CopyBlock& block() override { return block_; }
    bool gone(std::string&) override { return ended_; }
    bool end() override { return false; }

private:
    static constexpr std::align_val_t kAlign{64};
    struct Free {
        void operator()(void* p) const { ::operator delete(p, kAlign); }
    };
    const bool& ended_;
    std::unique_ptr<void, Free> memory_{::operator new(copy_block_bytes(), kAlign)};
    CopyBlock& block_;
};

} // namespace

// Agent `hand` runs f once in the next step.
void by_hand(Board& board, uint16_t hand, World::SystemFn f) {
    board->system("test.hand " + std::to_string(hand), std::move(f), once(), Author{kLocalDevice, hand});
}
std::vector<Edit> edits_on(OnCopy& copy) {
    std::vector<Edit> out;
    copy([&](World& w) {
        pull(w);
        out = take_edits(w);
    });
    return out;
}
const Edit* edit_of(const std::vector<Edit>& edits, uint16_t hand, Id id, TypeId type) {
    const auto at = std::find_if(edits.begin(), edits.end(), [&](const Edit& e) { return e.hand == hand && e.id == id && e.type == type; });
    return at == edits.end() ? nullptr : &*at;
}
template <class T> T value_before(const Edit& e) {
    T value{};
    REQUIRE(e.before.size() == sizeof(T));
    std::memcpy(&value, e.before.data(), sizeof(T));
    return value;
}

TEST_CASE("async: a pull tells what agents changed by their own hand with the value before, and not what their systems change") {
    Board board;
    Id sun, ball, old;
    board.in_step([&](World& w) {
        sun = w.create({}, Look{1, 2, 3});
        ball = w.create({}, Look{4, 5, 6}, Count{7, 8});
        old = w.create({}, Look{9, 9, 9});
    });
    OnCopy copy(board, "companion");
    copy([](World& w) { keep_edits(w); });
    CHECK(edits_on(copy).empty());
    TypeId look = kNoType, count = kNoType;
    copy([&](World& w) { look = w.type<Look>(), count = w.type<Count>(); });

    // A system of agent 3 goes on changing the ball; agent 3's own hand changes the sun twice, agent 4's once, in one pull.
    board->system("turns", [ball](World& w) { w.set(ball, Count{w.get<Count>(ball)->made + 1, 8}); }, HowOften{}, Author{kLocalDevice, 3});
    by_hand(board, 3, [&](World& w) { w.set(sun, Look{10, 2, 3}); });
    board->step();
    by_hand(board, 3, [&](World& w) { w.set(sun, Look{11, 2, 3}); });
    by_hand(board, 4, [&](World& w) { w.set(sun, Look{11, 12, 3}); });
    board->step();
    std::vector<Edit> edits = edits_on(copy);
    CHECK(edits.size() == 2);
    for (const uint16_t hand : {uint16_t(3), uint16_t(4)}) {
        const Edit* const e = edit_of(edits, hand, sun, look);
        REQUIRE(e);
        CHECK(e->had);
        CHECK(e->has);
        CHECK(value_before<Look>(*e).size == 1);
        CHECK(value_before<Look>(*e).hue == 2);
    }

    // Made, gone, and a component more.
    Id moon;
    by_hand(board, 3, [&](World& w) {
        moon = w.create({}, Look{20, 21, 22}, Count{1, 2});
        w.destroy(old);
        w.set(sun, Count{3, 4});
    });
    board->step();
    board->step();
    edits = edits_on(copy);
    const Edit* made = edit_of(edits, 3, moon, kNoType);
    REQUIRE(made);
    CHECK_FALSE(made->had);
    CHECK(made->has);
    CHECK(edit_of(edits, 3, moon, look));
    CHECK(edit_of(edits, 3, moon, count));
    const Edit* gone = edit_of(edits, 3, old, kNoType);
    REQUIRE(gone);
    CHECK(gone->had);
    CHECK_FALSE(gone->has);
    gone = edit_of(edits, 3, old, look);
    REQUIRE(gone);
    CHECK_FALSE(gone->has);
    CHECK(value_before<Look>(*gone).size == 9);
    const Edit* more = edit_of(edits, 3, sun, count);
    REQUIRE(more);
    CHECK_FALSE(more->had);
    CHECK(edits.size() == 6);
    CHECK_FALSE(edit_of(edits, 3, ball, count));
    board->step();
    CHECK(edits_on(copy).empty());
}

TEST_CASE("async: run-once code that takes queries is told from a system beside it that writes the same type") {
    Board board;
    Id a, b;
    board.in_step([&](World& w) {
        a = w.create({}, Look{1, 1, 1}, t::Pos{1, 1});
        b = w.create({}, Look{2, 2, 2}, Count{});
    });
    OnCopy copy(board, "companion");
    copy([](World& w) { keep_edits(w); });
    CHECK(edits_on(copy).empty());
    const Author agent{kLocalDevice, 3};
    board->system("glows", [](Query<Look, const Count> q) { q.each([](Handle, Look& l, const Count&) { l.light += 1; }); }, HowOften{}, agent);
    board->system("grow", [](Query<Look, const t::Pos> q) { q.each([](Handle, Look& l, const t::Pos&) { l.size = 5; }); }, once(), agent);
    board->step();
    const std::vector<Edit> edits = edits_on(copy);
    CHECK(edits.size() == 1);
    CHECK(edits[0].id == a);
    CHECK(value_before<Look>(edits[0]).size == 1);
}

TEST_CASE("async: a system on a copy changes the board while steps run late") {
    Board board;
    Id run;
    board.in_step([&](World& w) {
        run = w.create();
        w.set(run, t::Mass{2});
        for (int i = 0; i < 20000; ++i) w.set(w.create(run), t::Pos{float(i), 0});
    });
    // Each step takes 3 ms and the next begins at once.
    board->system("test.slow", [](World&) { spin(0.003); });
    board->system("train", [run](World& w) {
        while (pull(w)) {
            const auto mass = w.read<t::Mass>(run);
            w.set(run, t::Hit{float(mass ? mass->kg : 0) * 10});
            push(w);
        }
    }, asynchronous);
    CHECK(board.step_until_set<t::Hit>(run, [](const t::Hit& h) { return h.force == 20; }));
    board.in_step([&](World& w) { w.set(run, t::Mass{5}); });
    CHECK(board.step_until_set<t::Hit>(run, [](const t::Hit& h) { return h.force == 50; }));
    CHECK(board->has_system("train"));
}

TEST_CASE("async: a pull after 1, 100 and 10,000 steps equals the board, value by value") {
    Board board;
    Churn churn;
    for (int i = 0; i < 200; ++i) board.in_step(std::ref(churn));
    OnCopy copy(board, "reader");
    copy([&](World& w) {
        REQUIRE(pull(w));
        CHECK(difference(*board.world, w) == "");
    });
    for (const int steps : {1, 1, 1, 100, 10000, 1}) {
        CAPTURE(steps);
        for (int i = 0; i < steps; ++i) board.in_step(std::ref(churn));
        copy([&](World& w) {
            REQUIRE(pull(w));
            CHECK(difference(*board.world, w) == "");
        });
    }
}

TEST_CASE("async: a big copy is made in parts while the board goes on changing") {
    Board board;
    Churn churn;
    board.in_step([&](World& w) {
        for (int i = 0; i < 60000; ++i) {
            churn.live.push_back(w.create(i % 100 ? churn.live[size_t(i / 100 * 100)] : Id{}));
            w.set(churn.live.back(), t::Pos{float(i), 1});
            if (i % 3 == 0) w.set(churn.live.back(), t::Selected{uint32_t(i)});
        }
    });
    OnCopy copy(board, "reader");
    std::atomic<int> pulls{0};
    copy.begin_and_stop([&](World& w) {
        while (pulls < 50 && pull(w)) ++pulls;
    }, kLarge);
    // It has read less than half of them.
    for (int i = 0; i < 20; ++i) board.in_step(std::ref(churn));
    copy.go_on();
    CHECK(board.step_until([&] {
        board.in_step(std::ref(churn));
        return !copy.busy();
    }));
    CHECK(pulls == 50);
    copy([&](World& w) {
        REQUIRE(pull(w));
        CHECK(difference(*board.world, w) == "");
    });
}

TEST_CASE("async: two copies and the board change different fields of one component, and all three stay") {
    Board board;
    Id ball;
    board.in_step([&](World& w) {
        ball = w.create();
        w.set(ball, Look{1, 1, 1});
    });
    OnCopy a(board, "a"), b(board, "b");
    a([&](World& w) {
        REQUIRE(pull(w));
        w.write<Look>(ball)->size = 2;
    });
    b([&](World& w) {
        REQUIRE(pull(w));
        w.write<Look>(ball)->hue = 3;
    });
    board.in_step([&](World& w) { w.write<Look>(ball)->light = 4; });
    a([](World& w) { push(w); });
    b([](World& w) { push(w); });
    board->step();
    const Look* now = board->get<Look>(ball);
    CHECK(now->size == 2);
    CHECK(now->hue == 3);
    CHECK(now->light == 4);
    a([&](World& w) {
        REQUIRE(pull(w));
        CHECK(difference(*board.world, w) == "");
    });
}

TEST_CASE("async: the last push wins over an older value of the same field, and a pull leaves what isn't pushed yet") {
    Board board;
    Id ball;
    board.in_step([&](World& w) {
        ball = w.create();
        w.set(ball, Look{1, 1, 1});
    });
    OnCopy copy(board, "painter");
    copy([&](World& w) {
        REQUIRE(pull(w));
        w.write<Look>(ball)->hue = 5;
    });
    board.in_step([&](World& w) { w.set(ball, Look{7, 7, 7}); });
    copy([&](World& w) {
        REQUIRE(pull(w));
        CHECK(w.get<Look>(ball)->size == 7);
        CHECK(w.get<Look>(ball)->hue == 5);
    });
    CHECK(board->get<Look>(ball)->hue == 7);
    copy.push_to(board);
    CHECK(board->get<Look>(ball)->size == 7);
    CHECK(board->get<Look>(ball)->hue == 5);
    board.in_step([&](World& w) { w.write<Look>(ball)->hue = 8; });
    copy([&](World& w) {
        REQUIRE(pull(w));
        CHECK(w.get<Look>(ball)->hue == 8);
        push(w);
    });
    board->step();
    CHECK(board->get<Look>(ball)->hue == 8);
}

TEST_CASE("async: a push hands in only what is different, in the author's name") {
    Board board;
    std::vector<Id> balls;
    board.in_step([&](World& w) {
        for (int i = 0; i < 100; ++i) {
            balls.push_back(w.create());
            w.set(balls.back(), t::Pos{float(i), 0});
        }
    });
    std::vector<Change> seen;
    board->system(World::Phase::Publish, "test.changes", [&](World& w) {
        for (const Change& c : w.step_changes())
            if (c.author.agent == 9) seen.push_back(c);
    });
    OnCopy copy(board, "mover", Author{kLocalDevice, 9});
    copy([&](World& w) {
        REQUIRE(pull(w));
        w.query<t::Pos>().each([&](Id id, t::Pos& p) {
            if (id == balls[40]) p.y = 6;
        });
        w.set(balls[41], t::Pos{41, 0});
    });
    copy.push_to(board);
    REQUIRE(seen.size() == 1);
    CHECK(seen[0].id == balls[40]);
    CHECK(seen[0].author == Author{0, 9});
    CHECK(board->get<t::Pos>(balls[40])->y == 6);
}

TEST_CASE("async: an entity made on a copy is at once usable by its id") {
    Board board;
    Id board_root;
    board.in_step([&](World& w) { board_root = w.create(); });
    OnCopy copy(board, "maker"), other(board, "other maker");
    Id box, label, elsewhere;
    copy([&](World& w) {
        REQUIRE(pull(w));
        box = w.create(board_root);
        label = w.create(box);
        w.set(box, Look{1, 2, 3});
        w.set(label, t::Selected{4});
        w.set(label, t::Link{box, {}});
        w.add<t::Frozen>(label);
        CHECK(w.get<Look>(box)->hue == 2);
        CHECK(w.parent(label) == box);
    });
    other([&](World& w) { elsewhere = w.create(); });
    copy.push_to(board);
    other.push_to(board);
    CHECK(box != elsewhere);
    CHECK(label != elsewhere);
    CHECK(box.device() == board->device());
    CHECK(board->parent(box) == board_root);
    CHECK(board->parent(label) == box);
    CHECK(board->get<Look>(box)->light == 3);
    CHECK(board->get<t::Selected>(label)->by == 4);
    CHECK(board->get<t::Link>(label)->target == box);
    CHECK(board->has<t::Frozen>(label));
    CHECK(board->alive(elsewhere));
    Id later;
    board.in_step([&](World& w) { later = w.create(); });
    CHECK(later != box);
    copy([&](World& w) {
        REQUIRE(pull(w));
        CHECK(difference(*board.world, w) == "");
    });
}

TEST_CASE("async: a copy gets another block of ids when one is used up") {
    Board board;
    OnCopy a(board, "a"), b(board, "b");
    std::vector<Id> made;
    auto make = [&](World& w) {
        // Most of a block passes unused.
        w.store().set_next_counter(w.device(), w.store().next_counter(w.device()) + 200000);
        made.push_back(w.create());
        push(w);
    };
    for (int i = 0; i < 6; ++i) {
        a(make);
        b(make);
        board->step();
        a([](World& w) { REQUIRE(pull(w)); });
        b([](World& w) { REQUIRE(pull(w)); });
    }
    std::sort(made.begin(), made.end());
    CHECK(std::unique(made.begin(), made.end()) == made.end());
    for (const Id id : made) CHECK(board->alive(id));
}

TEST_CASE("async: deleting on a copy, and writing on a copy to what the board deleted") {
    Board board;
    Id parent, child, gone;
    board.in_step([&](World& w) {
        parent = w.create();
        child = w.create(parent);
        gone = w.create();
        for (const Id id : {parent, child, gone}) w.set(id, t::Mass{1});
    });
    int orphaned = 0;
    board->on<ParentGone>([&](World&, Id id, const ParentGone& e) { orphaned += id == child && e.parent == parent; });
    OnCopy copy(board, "cleaner");
    copy([&](World& w) {
        REQUIRE(pull(w));
        w.destroy(parent);
        w.set(gone, t::Mass{2});
        w.remove<t::Mass>(child);
    });
    board.in_step([&](World& w) { w.destroy(gone); });
    copy.push_to(board);
    CHECK_FALSE(board->alive(parent));
    CHECK_FALSE(board->alive(gone));
    CHECK(board->alive(child));
    CHECK_FALSE(board->has<t::Mass>(child));
    CHECK(orphaned == 1);
    copy([&](World& w) {
        REQUIRE(pull(w));
        CHECK(difference(*board.world, w) == "");
    });
}

TEST_CASE("async: an event sent on a copy is heard on the board, and one from the board on the copy") {
    Board board;
    Id agent;
    board.in_step([&](World& w) { agent = w.create(); });
    std::vector<uint32_t> board_heard, copy_heard;
    board->on<Message>([&](World&, Id, const Message& m) { board_heard.push_back(m.number); });
    OnCopy copy(board, "talker");
    copy([&](World& w) {
        w.on<Message>([&](World&, Id id, const Message& m) {
            CHECK(id == agent);
            copy_heard.push_back(m.number);
        });
        REQUIRE(pull(w));
        w.send(agent, Message{1});
    });
    copy.push_to(board);
    CHECK(board_heard == std::vector<uint32_t>{1});
    board.in_step([&](World& w) { w.send(agent, Message{2}); });
    CHECK(board_heard == std::vector<uint32_t>{1, 2});
    copy([](World& w) { REQUIRE(pull(w)); });
    CHECK(std::count(copy_heard.begin(), copy_heard.end(), 2u) == 1);
}

TEST_CASE("async: wait returns for a message that came during the work, and not for the system's own push") {
    Board board;
    Id agent;
    board.in_step([&](World& w) {
        agent = w.create();
        w.set(agent, Count{});
    });
    OnCopy copy(board, "agent");
    uint32_t heard = 0;
    copy([&](World& w) {
        w.on<Message>([&](World&, Id, const Message& m) { heard = m.number; });
        REQUIRE(pull(w));
    });
    board.in_step([&](World& w) { w.send(agent, Message{3}); });
    copy([&](World& w) {
        const auto from = Clock::now();
        CHECK(wait(w, agent, 5));
        CHECK(seconds_since(from) < 4);
        CHECK(heard == 3);
    });
    double slept = 0;
    copy.begin([&](World& w) {
        w.set(agent, Count{1, 0});
        push(w);
        const auto from = Clock::now();
        CHECK(wait(w, agent, 0.3));
        slept = seconds_since(from);
    });
    CHECK(board.step_until([&] { return !copy.busy(); }));
    CHECK(slept >= 0.3);
    CHECK(board->get<Count>(agent)->made == 1);
}

TEST_CASE("async: wait sleeps through what happens to others, and wakes for its entity or for anything") {
    Board board;
    Id mine, other;
    board.in_step([&](World& w) {
        mine = w.create();
        other = w.create();
    });
    OnCopy copy(board, "waiter");
    copy([](World& w) { REQUIRE(pull(w)); });
    auto waits = [&](World::SystemFn sleep, const std::function<void(World&)>& meanwhile) {
        const auto from = Clock::now();
        copy.begin(std::move(sleep));
        CHECK(board.step_until([&] {
            board.in_step(meanwhile);
            return !copy.busy();
        }));
        return seconds_since(from);
    };
    auto touch_other = [&](World& w) { w.set(other, Count{w.step_number(), 0}); };
    CHECK(waits([&](World& w) { CHECK(wait(w, mine, 0.3)); }, touch_other) >= 0.3);
    CHECK(waits([&](World& w) { CHECK(wait(w, 5)); }, touch_other) < 4);
    CHECK(waits([&](World& w) { CHECK(wait(w, mine, 5)); }, [&](World& w) { w.set(mine, Count{w.step_number(), 0}); }) < 4);
}

TEST_CASE("async: a system that waits wakes for a step that changed more than is listed") {
    Board board;
    Id target;
    board.in_step([&](World& w) { target = w.create(); });
    OnCopy copy(board, "waiter");
    copy([](World& w) { REQUIRE(pull(w)); });
    fall_asleep(board, copy, [target](World& w) { wait(w, target); });
    board->step();
    CHECK(copy.busy());
    board.in_step([&](World& w) {
        w.set(target, t::Pos{1, 1});
        for (size_t i = 0; i < kMoreThanListed; ++i) w.create();
    });
    REQUIRE(board.step_until([&] { return !copy.busy(); }));
    copy([&](World& w) {
        REQUIRE(pull(w));
        CHECK(difference(*board.world, w) == "");
    });
}

TEST_CASE("async: a system that waits for its entity hears a message for it, however much changed before that") {
    Board board;
    Id agent;
    std::vector<Id> busy(4096);
    board.in_step([&](World& w) {
        agent = w.create();
        for (Id& id : busy) id = w.create();
    });
    OnCopy copy(board, "agent");
    uint32_t heard = 0;
    copy([&](World& w) {
        w.on<Message>([&](World&, Id, const Message& m) { heard = m.number; });
        REQUIRE(pull(w));
    });
    fall_asleep(board, copy, [&](World& w) { CHECK(wait(w, agent)); });
    // More than the list of changes holds.
    for (int i = 0; i < 100; ++i) {
        board.in_step([&](World& w) {
            for (const Id id : busy) w.set(id, Count{w.step_number(), 0});
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    CHECK(copy.busy());
    board.in_step([&](World& w) { w.send(agent, Message{5}); });
    CHECK(board.step_until([&] { return !copy.busy(); }));
    CHECK(heard == 5);
}

TEST_CASE("async: no event is heard before what it is about is on the copy") {
    Board board;
    std::vector<Id> things(kSanitized ? 3000 : 30000);
    board.in_step([&](World& w) {
        // Its type comes first, and so do the changes of the entities made later, which a pull that ends early leaves for last.
        w.set(w.create(), Count{});
        for (Id& id : things) {
            id = w.create();
            w.set(id, t::Pos{});
        }
    });
    OnCopy copy(board, "listener");
    std::vector<uint32_t> heard;
    int early = 0;
    copy([&](World& w) {
        w.on<Message>([&](World& on, Id id, const Message& m) {
            early += !on.alive(id) || !on.has<Count>(id);
            heard.push_back(m.number);
        });
        REQUIRE(pull(w));
    });
    uint32_t sent = 0;
    board->system("test.late", [&](World& w) {
        const auto from = Clock::now();
        for (const Id id : things) w.write<t::Pos>(id)->x += 1;
        const Id made = w.create();
        w.set(made, Count{++sent, 0});
        w.send(made, Message{sent});
        spin(0.005 - seconds_since(from));
    });
    // Each time once there is something to pull.
    copy.begin([](World& w) {
        for (int i = 0; i < 100; ++i) wait(w);
    });
    while (copy.busy()) board->step();
    CHECK(sent >= 100);
    board->remove_system("test.late");
    copy([](World& w) { REQUIRE(pull(w)); });
    CHECK(early == 0);
    CHECK(heard.size() == sent);
    CHECK(std::is_sorted(heard.begin(), heard.end()));
}

TEST_CASE("async: a pull ends with what was listed as it began, and an event whose entity came later waits for the next pull") {
    // The first grows to twice its size for the values after it.
    constexpr size_t kLarger = 4 * kLarge;
    Board board;
    Id first, second, made;
    board.in_step([&](World& w) {
        // Its type comes first, so its changes are listed before those of the large ones.
        w.set(w.create(), Count{});
        first = w.create();
        second = w.create();
    });
    OnCopy copy(board, "listener");
    std::vector<uint32_t> heard;
    int early = 0;
    copy([&](World& w) {
        w.on<Message>([&](World& on, Id id, const Message& m) {
            early += !on.has<Count>(id);
            heard.push_back(m.number);
        });
        REQUIRE(pull(w));
    });
    const auto make = [&](World& w, uint32_t number) {
        made = w.create();
        w.set(made, Count{number, 0});
        w.send(made, Message{number});
    };
    board.in_step([&](World& w) {
        make(w, 1);
        set_large(w, first, kLarge);
    });
    copy.begin_and_stop([](World& w) { REQUIRE(pull(w)); }, kLarge);
    // What comes now is read last, and the last of it first: a step begins before the pull has come to the new entity.
    board.in_step([&](World& w) {
        make(w, 2);
        set_large(w, second, kLarger);
    });
    copy.go_on_and_stop(kLarger);
    board->step();
    copy.go_on();
    REQUIRE(board.step_until([&] { return !copy.busy(); }));
    CHECK(heard == std::vector<uint32_t>{1});
    copy([&](World& w) {
        CHECK_FALSE(w.alive(made));
        REQUIRE(pull(w));
        CHECK(difference(*board.world, w) == "");
    });
    CHECK(heard == std::vector<uint32_t>{1, 2});
    CHECK(early == 0);
}

TEST_CASE("async: an event of two megabytes reaches the copy whole") {
    Board board;
    TypeDesc d;
    d.name = "copied::Large";
    d.size = 2u << 20;
    std::vector<std::byte> sent(d.size);
    for (size_t i = 0; i < sent.size(); ++i) sent[i] = std::byte(i * 31 >> 8);
    Id target;
    board.in_step([&](World& w) { target = w.create(); });
    OnCopy copy(board, "listener");
    std::vector<std::byte> heard;
    copy([&](World& w) {
        w.observe(World::Hears::Event, w.component(d), "test.large", [&](World&, Id, const void* bytes) {
            const auto* p = static_cast<const std::byte*>(bytes);
            heard.assign(p, p + sent.size());
        }, {});
        REQUIRE(pull(w));
    });
    board.in_step([&](World& w) { REQUIRE(w.send_raw(target, w.component(d), sent.data(), sent.size())); });
    copy([](World& w) { REQUIRE(pull(w)); });
    CHECK(heard == sent);
}

TEST_CASE("async: every event is heard in order, however much moved while the system worked") {
    Board board;
    Id agent;
    std::vector<Id> things(1000);
    board.in_step([&](World& w) {
        agent = w.create();
        for (Id& id : things) id = w.create();
    });
    OnCopy copy(board, "agent");
    std::vector<uint32_t> heard;
    copy([&](World& w) {
        w.on<Message>([&](World&, Id, const Message& m) { heard.push_back(m.number); });
        REQUIRE(pull(w));
    });
    board->system("test.moves", [&](World& w) {
        for (const Id id : things) w.set(id, t::Pos{float(w.step_number()), 0});
    });
    constexpr int kMinute = 60 * 60;
    for (int i = 0; i < kMinute; ++i) {
        if (i % (kMinute / 3) == 0) board->send(agent, Message{uint32_t(i / (kMinute / 3) + 1)});
        board->step();
    }
    copy([](World& w) { REQUIRE(pull(w)); });
    CHECK(heard == std::vector<uint32_t>{1, 2, 3});
}

TEST_CASE("async: a system that missed events, as more came than are kept, has its author told") {
    Board board;
    News news(board);
    TypeDesc d;
    d.name = "copied::Large";
    d.size = 2u << 20;
    const std::vector<std::byte> bytes(d.size);
    Id target;
    board.in_step([&](World& w) { target = w.create(); });
    OnCopy copy(board, "listener", Author{kLocalDevice, 6});
    int heard = 0;
    copy([&](World& w) {
        w.observe(World::Hears::Event, w.component(d), "test.large", [&](World&, Id, const void*) { ++heard; }, {});
        REQUIRE(pull(w));
    });
    OnCopy deaf(board, "one that listens to none");
    deaf([](World& w) { REQUIRE(pull(w)); });
    const auto send = [&](World& w) { w.send_raw(target, w.component(d), bytes.data(), bytes.size()); };
    for (int i = 0; i < 20; ++i) board.in_step(send);
    copy([](World& w) { REQUIRE(pull(w)); });
    deaf([](World& w) { REQUIRE(pull(w)); });
    board->step();
    board->step();
    CHECK(news.count("it missed events") == 1);
    REQUIRE(news.count("listener: it missed events") == 1);
    CHECK(news.lines[0].agent == 6);
    CHECK_FALSE(news.lines[0].crashed);
    heard = 0;
    board.in_step(send);
    copy([](World& w) { REQUIRE(pull(w)); });
    CHECK(heard == 1);
}

TEST_CASE("async: a board can go while one of its systems is in the middle of a large push") {
    auto board = std::make_unique<Board>();
    (*board)->system("painter", [](World& w) {
        pull(w);
        w.payloads().put("first", 5);
        const std::vector<std::byte> much(size_t(40) << 20);
        w.payloads().put(much.data(), much.size());
        push(w);
    }, asynchronous);
    // The rest of the push is more than there is room for, so it waits for steps.
    REQUIRE(board->step_until([&] { return (*board)->payloads().has(content_hash("first", 5)); }));
    board->world->step();
    auto gone = std::make_shared<std::promise<void>>();
    std::thread([board = std::move(board), gone]() mutable {
        board.reset();
        gone->set_value();
    }).detach();
    CHECK(gone->get_future().wait_for(std::chrono::seconds(2)) == std::future_status::ready);
}

TEST_CASE("async: a payload of 30 megabytes makes no step longer than an ordinary one and a millisecond") {
    using Ms = duration<double, std::milli>;
    double least = 1e9;
    // A shared machine is taken away for milliseconds at a time; a step that does the work itself is long in every round.
    for (int round = 0; least >= 1 && round < (kSanitized ? 5 : 50); ++round) {
        Board board;
        board->payloads();
        OnCopy copy(board, "painter");
        Hash128 h;
        copy([&](World& w) {
            REQUIRE(pull(w));
            const std::vector<std::byte> picture(size_t(30) << 20, std::byte(round + 1));
            h = w.payloads().put(picture.data(), picture.size());
        });
        const auto step = [&] {
            const auto from = Clock::now();
            board->step();
            return Ms(Clock::now() - from).count();
        };
        std::vector<double> ordinary;
        for (int i = 0; i < 101; ++i) ordinary.push_back(step());
        std::sort(ordinary.begin(), ordinary.end());
        copy.begin([](World& w) { push(w); });
        double longest = 0;
        for (const auto late = Clock::now() + kPatience; !board->payloads().has(h) && Clock::now() < late;) longest = std::max(longest, step());
        REQUIRE(board->payloads().has(h));
        CHECK(board->payloads().get(h)->size() == size_t(30) << 20);
        least = std::min(least, longest - ordinary[ordinary.size() / 2]);
    }
    MESSAGE("the longest step took ", least, " ms more than an ordinary one");
    if (!kSanitized) CHECK(least < 1);
}

TEST_CASE("async: a payload that the board has no memory for ends its system, and its author is told") {
    Board board(size_t(64) << 20);
    News news(board);
    board->system("painter", [](World& w) {
        pull(w);
        const std::vector<std::byte> much(size_t(80) << 20);
        w.payloads().put(much.data(), much.size());
        push(w);
        while (wait(w)) {}
    }, asynchronous, Author{kLocalDevice, 6});
    REQUIRE(board.step_until([&] { return !news.lines.empty(); }));
    CHECK(news.count("painter: there is no memory for its payload") == 1);
    CHECK(news.lines[0].agent == 6);
    CHECK(news.lines[0].crashed);
}

TEST_CASE("async: what the board drops of a push is on the copy as it is on the board, once the push is through") {
    for (const bool other_goes : {false, true}) {
        CAPTURE(other_goes);
        Board board;
        Id e, y;
        board.in_step([&](World& w) {
            e = w.create(w.create());
            y = w.create();
        });
        OnCopy copy(board, "mover");
        copy([](World& w) { REQUIRE(pull(w)); });
        board.in_step([&](World& w) { w.destroy(other_goes ? y : e); });
        copy([&](World& w) {
            w.set_parent(e, y);
            push(w);
            REQUIRE(pull(w));
        });
        board->step();
        copy([&](World& w) {
            REQUIRE(pull(w));
            CHECK(difference(*board.world, w) == "");
        });
    }
}

TEST_CASE("async: a newer layout that a system brings leaves alone what others changed") {
    Board board;
    Id moved, scored;
    board.in_step([&](World& w) {
        moved = w.create();
        scored = w.create();
        w.set(moved, Score{1});
        w.set(scored, Score{2});
    });
    OnCopy copy(board, "typer");
    copy([](World& w) { REQUIRE(pull(w)); });
    board.in_step([&](World& w) {
        w.set(moved, Score{5});
        w.set(scored, Score{6});
    });
    copy([&](World& w) {
        const TypeId now = w.component(wider_score());
        const WiderScore bonus{2, 7};
        w.set_raw(scored, now, &bonus);
        push(w);
    });
    board->step();
    CHECK(wide(*board.world, moved).points == 5);
    CHECK(wide(*board.world, scored).points == 6);
    CHECK(wide(*board.world, scored).bonus == 7);
    copy([&](World& w) {
        REQUIRE(pull(w));
        CHECK(difference(*board.world, w) == "");
    });
}

TEST_CASE("async: a value that isn't handed in yet is handed in with the new layout that the board got meanwhile") {
    Board board;
    Id ball;
    board.in_step([&](World& w) {
        ball = w.create();
        w.set(ball, Score{12});
    });
    OnCopy copy(board, "scorer");
    copy([&](World& w) {
        REQUIRE(pull(w));
        w.set(ball, Score{13});
    });
    board.in_step([](World& w) { w.component(wider_score()); });
    copy([](World& w) {
        REQUIRE(pull(w));
        push(w);
    });
    board->step();
    CHECK(wide(*board.world, ball).points == 13);
    copy([&](World& w) {
        REQUIRE(pull(w));
        CHECK(difference(*board.world, w) == "");
    });
}

TEST_CASE("async: a value in an old layout stays off the board, and its author is told once") {
    Board board;
    News news(board);
    Id ball;
    board.in_step([&](World& w) {
        ball = w.create();
        w.set(ball, Score{12});
    });
    OnCopy copy(board, "scorer", Author{kLocalDevice, 4});
    copy([&](World& w) {
        REQUIRE(pull(w));
        w.set(ball, Score{13});
    });
    copy.push_to(board);
    const TypeId old = board->store().find_type("copied::Score");
    board.in_step([](World& w) { w.component(wider_score()); });
    for (const int points : {20, 21}) {
        copy([&](World& w) {
            REQUIRE(pull(w));
            w.set(ball, Score{points});
        });
        copy.push_to(board);
        CHECK(board->store().get(ball, old) == nullptr);
        CHECK(wide(*board.world, ball).points == 13);
    }
    CHECK(news.count("scorer: its copied::Score has an older layout than the board's") == 1);
    REQUIRE(news.lines.size() == 1);
    CHECK(news.lines[0].agent == 4);
    CHECK_FALSE(news.lines[0].crashed);
    copy([&](World& w) {
        REQUIRE(pull(w));
        CHECK(difference(*board.world, w) == "");
    });
}

TEST_CASE("async: a copy with much on it equals the board after more changes than are listed") {
    Board board;
    Churn churn;
    board.in_step([&](World& w) {
        for (int i = 0; i < 3000; ++i) {
            churn.live.push_back(w.create(i % 10 ? churn.live[size_t(i / 10 * 10)] : Id{}));
            w.set(churn.live.back(), t::Pos{float(i), 1});
            if (i % 3 == 0) w.set(churn.live.back(), t::Selected{uint32_t(i)});
        }
    });
    size_t listed = 0;
    board->system(World::Phase::Publish, "test.counts", [&](World& w) { listed += w.step_changes().size() + w.step_ops().size(); });
    OnCopy copy(board, "reader");
    copy([](World& w) { REQUIRE(pull(w)); });
    for (int round = 0; round < 2; ++round) {
        CAPTURE(round);
        listed = 0;
        while (listed < kMoreThanListed)
            board.in_step([&](World& w) {
                churn(w);
                w.query<t::Pos>().each([](Id, t::Pos& p) { p.x += 1; });
            });
        copy([&](World& w) {
            REQUIRE(pull(w));
            CHECK(difference(*board.world, w) == "");
        });
    }
}

TEST_CASE("async: a pull of a big board ends, also when every step runs late") {
    constexpr int kMostSteps = 1000;
    struct Each {
        size_t changed, made;
    };
    // Reading what a step of the last one listed takes about as long as a pause.
    for (const Each each : {Each{0, 0}, Each{kSanitized ? 1000 : 10000, 0}, Each{0, kSanitized ? 1000 : 30000}, Each{kSanitized ? 30000 : 100000, 0}}) {
        const size_t changed = each.changed, made = each.made;
        CAPTURE(changed);
        CAPTURE(made);
        Board board;
        std::vector<Id> things(100000);
        board.in_step([&](World& w) {
            for (Id& id : things) {
                id = w.create();
                w.set(id, t::Pos{1, 1});
            }
        });
        OnCopy copy(board, "reader");
        copy([](World& w) { REQUIRE(pull(w)); });
        for (size_t listed = 0; listed < kMoreThanListed; listed += things.size())
            board.in_step([](World& w) { w.query<t::Pos>().each([](Id, t::Pos& p) { p.x += 1; }); });
        board->system("test.late", [&, at = size_t(0)](World& w) mutable {
            const auto from = Clock::now();
            for (size_t i = 0; i < changed; ++i) w.write<t::Pos>(things[at++ % things.size()])->y += 1;
            const Id group = made ? w.create() : Id{};
            for (size_t i = 0; i < made; ++i) w.create(group);
            while (seconds_since(from) < 0.02) {}
        });
        bool pulled = false;
        copy.begin([&](World& w) { pulled = pull(w); });
        int steps = 0;
        for (; copy.busy() && steps < kMostSteps; ++steps) board->step();
        MESSAGE("pulled in ", steps, " steps of 20 ms, each changing ", changed, " values and making ", made, " entities");
        REQUIRE_FALSE(copy.busy());
        CHECK(pulled);
        board->remove_system("test.late");
        board->step();
        copy([&](World& w) {
            REQUIRE(pull(w));
            CHECK(difference(*board.world, w) == "");
        });
    }
}

TEST_CASE("async: a pull has everything, also when the list of changes goes round while it copies everything") {
    Board board;
    std::vector<Id> things(20000);
    board.in_step([&](World& w) {
        for (Id& id : things) {
            id = w.create();
            w.set(id, t::Pos{});
        }
    });
    size_t listed = 0;
    board->system(World::Phase::Publish, "test.counts", [&](World& w) { listed += w.step_changes().size() + w.step_ops().size(); });
    OnCopy copy(board, "reader");
    // It has read less than half of them, whose values are old soon.
    copy.begin_and_stop([](World& w) { REQUIRE(pull(w)); }, kLarge);
    for (listed = 0; listed < kMoreThanListed;)
        board.in_step([&](World& w) {
            for (const Id id : things) {
                w.write<t::Pos>(id)->x += 1;
                w.set(id, t::Vel{});
                w.remove<t::Vel>(id);
            }
        });
    copy.go_on();
    REQUIRE(board.step_until([&] { return !copy.busy(); }));
    copy([&](World& w) { CHECK(difference(*board.world, w) == ""); });
}

TEST_CASE("async: one that moves among the tables while everything is read again has its new values") {
    Board board;
    // They are at the front of the last table, which is read last.
    std::vector<Id> movers(1000), others(20000);
    const auto make = [&](std::vector<Id>& ids) {
        board.in_step([&](World& w) {
            for (Id& id : ids) {
                id = w.create();
                w.set(id, t::Pos{});
                w.set(id, t::Vel{});
            }
        });
    };
    make(movers);
    OnCopy copy(board, "reader");
    copy([](World& w) { REQUIRE(pull(w)); });
    make(others);
    for (size_t listed = 0; listed < kMoreThanListed; listed += others.size())
        board.in_step([](World& w) { w.query<t::Pos>().each([](Id, t::Pos& p) { p.x += 1; }); });
    // It has seen who is in less than half of the table, and none of the movers.
    copy.begin_and_stop([](World& w) { pull(w); }, others.size() * sizeof(Id) / 2);
    board.in_step([&](World& w) {
        for (const Id id : movers) w.remove<t::Vel>(id);
    });
    copy.go_on();
    REQUIRE(board.step_until([&] { return !copy.busy(); }));
    copy([&](World& w) {
        REQUIRE(pull(w));
        CHECK(difference(*board.world, w) == "");
    });
}

TEST_CASE("async: one that is removed and added again under its name never runs twice at once") {
    Board board;
    bool ended[2] = {};
    int began = 0;
    const auto start = [&](const CopyStart& copy) { return std::make_unique<UntilTold>(copy, ended[began++]); };
    async_system(*board.world, "sleeper", start);
    board->step();
    REQUIRE(began == 1);
    board->remove_system("sleeper");
    async_system(*board.world, "sleeper", start);
    for (int i = 0; i < 100; ++i) board->step();
    CHECK(began == 1);
    ended[0] = true;
    board->step();
    board->step();
    CHECK(began == 2);
}

TEST_CASE("async: what the old code handed in keeps the old author when another one replaces it") {
    Board board;
    Id ball;
    board.in_step([&](World& w) { ball = w.create(); });
    std::vector<uint16_t> authors;
    board->system(World::Phase::Publish, "test.changes", [&](World& w) {
        for (const LoggedOp& o : w.step_ops())
            if (o.op.op == Op::Add) authors.push_back(o.author.agent);
    });
    OnCopy copy(board, "mover", Author{kLocalDevice, 4});
    copy([&](World& w) {
        REQUIRE(pull(w));
        w.set(ball, t::Mass{3});
        push(w);
    });
    board->replace_system("mover", [](World& w) { while (wait(w)) {} }, Author{kLocalDevice, 5});
    board->step();
    CHECK(authors == std::vector<uint16_t>{4});
}

TEST_CASE("async: only an agent's one hands in systems and observers of components and removes the board's, any other's author is told, and an event's observer is the copy's own") {
    Board board;
    News news(board);
    OnCopy copy(board, "builder", Author{kLocalDevice, 6});
    copy([](World& w) {
        REQUIRE(pull(w));
        w.on<Message>("its own", [](World&, Id, const Message&) {});
        w.remove_observer("its own");
    });
    copy.push_to(board);
    CHECK(news.lines.empty());
    copy([](World& w) { w.remove_observer("the board's"); });
    copy.push_to(board);
    CHECK(news.count("builder: only agents' asynchronous systems can hand in systems and observers") == 1);
    copy([](World& w) {
        w.system("on the copy", [](World&) {});
        w.on_set<t::Pos>([](World&, Id, const t::Pos&) {});
        w.on_add<t::Pos>([](World&, Id) {});
    });
    copy.push_to(board);
    CHECK(news.lines.size() == 1);
}

TEST_CASE("async: ids that many systems got just before a power cut are never handed out again") {
    const ScratchDir dir;
    const std::string saved = dir.path + "/board", after_cut = dir.path + "/after";
    uint64_t highest = 0;
    std::mutex m;
    int made = 0;
    {
        Board board;
        save::Saver saver(*board.world, saved, 5);
        board.in_step([](World& w) { w.create(); });
        saver.flush();
        std::filesystem::copy(saved, after_cut, std::filesystem::copy_options::recursive);
        for (int i = 0; i < 10; ++i)
            board->system("maker " + std::to_string(i), [&](World& w) {
                pull(w);
                const Id id = w.create();
                std::lock_guard<std::mutex> g(m);
                highest = std::max(highest, id.counter());
                ++made;
            }, asynchronous);
        REQUIRE(board.step_until([&] {
            std::lock_guard<std::mutex> g(m);
            return made == 10;
        }));
    }
    save::Loaded l = save::load(after_cut);
    REQUIRE(l.world);
    save::Saver saver(*l.world, after_cut, 5);
    CHECK(l.world->create().counter() > highest);
}

TEST_CASE("async: what a system pushes in a loop never goes back, and what others change meanwhile still comes") {
    Board board;
    Id run;
    board.in_step([&](World& w) {
        run = w.create();
        w.set(run, Count{0, 1});
    });
    std::atomic<uint64_t> rounds{0}, went_back{0};
    std::atomic<uint32_t> speed{0};
    board->system("train", [&, run](World& w) {
        while (pull(w)) {
            const Count now = w.read<Count>(run).value_or(Count{});
            went_back += now.made != rounds;
            speed = now.speed;
            w.write<Count>(run)->made = ++rounds;
            push(w);
        }
    }, asynchronous);
    CHECK(board.step_until([&] { return rounds > 200; }));
    board.in_step([&](World& w) { w.write<Count>(run)->speed = 5; });
    CHECK(board.step_until([&] { return speed == 5; }));
    board->remove_system("train");
    CHECK(board.step_until([&] { return board->get<Count>(run)->made == rounds; }));
    CHECK(went_back == 0);
    CHECK(board->get<Count>(run)->speed == 5);
}

TEST_CASE("async: removed or switched off while it waits, it ends; on again, it starts from the top") {
    Board board;
    std::atomic<int> began{0}, ended{0};
    board->system("sleeper", [&](World& w) {
        pull(w);
        ++began;
        while (wait(w, Id(0, 12345))) {}
        ++ended;
    }, asynchronous);
    CHECK(board.step_until([&] { return began == 1; }));
    board->enable_system("sleeper", false);
    CHECK(board.step_until([&] { return ended == 1; }));
    CHECK(board->has_system("sleeper"));
    board->enable_system("sleeper", true);
    CHECK(board.step_until([&] { return began == 2; }));
    board->remove_system("sleeper");
    CHECK(board.step_until([&] { return ended == 2; }));
    CHECK_FALSE(board->has_system("sleeper"));
}

TEST_CASE("async: of a push during which its system is switched off and on again the board writes nothing") {
    constexpr size_t kLarger = 4 * kLarge;
    Board board;
    Id first, second;
    board.in_step([&](World& w) {
        first = w.create();
        second = w.create();
    });
    const auto has = [&](Id id, size_t size) { return board->store().get(id, board->component(large(size))) != nullptr; };
    OnCopy copy(board, "fills");
    copy([&](World& w) {
        REQUIRE(pull(w));
        set_large(w, first, kLarge);
        set_large(w, second, kLarger);
    });
    // It has handed in the first and stops at the second.
    copy.begin_and_stop([](World& w) { push(w); }, kLarger);
    board->enable_system("fills", false);
    board->step();
    board->enable_system("fills", true);
    copy.go_on();
    REQUIRE(board.step_until([&] { return !copy.busy(); }));
    board->step();
    CHECK_FALSE(has(first, kLarge));
    CHECK_FALSE(has(second, kLarger));
}

TEST_CASE("async: when its function returns the rest is pushed, and the system is gone") {
    Board board;
    Id made;
    board->system("once through", [&](World& w) {
        made = w.create();
        w.set(made, t::Mass{3});
    }, asynchronous);
    CHECK(board->has_system("once through"));
    CHECK(board.step_until([&] { return !board->has_system("once through"); }));
    REQUIRE(board->alive(made));
    CHECK(board->get<t::Mass>(made)->kg == 3);
}

TEST_CASE("async: the list of systems shows its last pull and push, and dv.running comes last in Systems") {
    Board board;
    auto info = [&](const std::string& name) {
        for (const World::SystemInfo& s : board->systems())
            if (s.name == name) return s;
        return World::SystemInfo{};
    };
    OnCopy copy(board, "worker", Author{kLocalDevice, 4});
    board->system("test.own", [](World&) {});
    board->agent_system("test.agent", [](World&) {});
    std::vector<std::string> names;
    for (const World::SystemInfo& s : board->systems())
        if (s.phase == World::Phase::Systems) names.push_back(s.name);
    REQUIRE_FALSE(names.empty());
    CHECK(names.back() == "dv.running");
    CHECK(info("worker").asynchronous);
    CHECK_FALSE(info("test.own").asynchronous);
    CHECK(info("worker").last_pull == 0);
    copy([](World& w) { REQUIRE(pull(w)); });
    const uint64_t pulled = board->step_number();
    CHECK(info("worker").last_pull == pulled);
    board->step();
    board->step();
    copy([](World& w) { push(w); });
    CHECK(info("worker").last_pull == pulled);
    CHECK(info("worker").last_push == pulled + 2);
    CHECK(info("worker").author == Author{kLocalDevice, 4});
}

TEST_CASE("async: new code for one that runs starts once the old one ended, and changes nothing else") {
    Board board;
    std::atomic<int> before{0}, after{0};
    std::atomic<bool> ended{false};
    board->system("train", [&](World& w) {
        ++before;
        while (wait(w)) {}
        ended = true;
    }, asynchronous);
    REQUIRE(board.step_until([&] { return before == 1; }));
    board->replace_system("train", [&](World& w) {
        CHECK(ended);
        ++after;
        while (wait(w)) {}
    });
    CHECK(board.step_until([&] { return after == 1; }));
    CHECK(before == 1);
    const std::vector<World::SystemInfo> systems = board->systems();
    CHECK(std::count_if(systems.begin(), systems.end(), [](const World::SystemInfo& s) { return s.name == "train" && s.asynchronous; }) == 1);
}

namespace {

using Names = std::vector<std::string>;
constexpr Author kAgent{kLocalDevice, 7};

Names library_of(const World& w, bool running) {
    Names out;
    for (const World::LibraryInfo& s : w.library())
        if (s.runs == running) out.push_back(s.name);
    return out;
}

World::SystemInfo info_of(const World& w, const std::string& name) {
    for (const World::SystemInfo& s : w.systems())
        if (s.name == name) return s;
    return {};
}

// The code of an asynchronous system that only waits, and how often it began and ended.
struct Sleeper {
    std::atomic<int> began{0}, ended{0};
    World::SystemFn code() {
        return [this](World& w) {
            ++began;
            while (wait(w)) {}
            ++ended;
        };
    }
};

} // namespace

TEST_CASE("async: an agent's system comes before dv.running wherever its place says, also one added later or while dv.running is stopped") {
    Sleeper sleeper;
    Board board;
    World& w = *board.world;
    const auto add = [&](const std::string& name, const World::Place& place) { w.agent_system(name, [](World&) {}, HowOften{}, kAgent, place); };
    add("before any", {});
    w.system("sleeper", sleeper.code(), asynchronous);
    add("no place", {});
    add("after it", {World::Phase::Systems, World::kRunning, false});
    add("before it", {World::Phase::Systems, World::kRunning, true});
    w.stop_system(World::kRunning);
    add("while it is stopped", {});
    add("after the stopped one", {World::Phase::Systems, World::kRunning, false});
    w.system("DaVinci's later one", [](World&) {});
    CHECK(w.system(World::kRunning));
    add("last", {});
    Names order;
    for (const World::SystemInfo& s : w.systems()) order.push_back(s.name);
    CHECK(order == Names{"sleeper", "DaVinci's later one", "before any", "no place", "after it", "before it", "while it is stopped", "after the stopped one", "last", "dv.running"});
}

TEST_CASE("async: dv.running stays in DaVinci's library while it is stopped, and started again it writes what was handed in meanwhile") {
    Board board;
    World& w = *board.world;
    Id ball;
    board.in_step([&](World& in_step) { ball = in_step.create(); });
    OnCopy copy(board, "mover");
    CHECK(library_of(w, true) == Names{"mover", "dv.running"});
    w.stop_system(World::kRunning);
    CHECK_FALSE(w.has_system(World::kRunning));
    CHECK(library_of(w, false) == Names{"dv.running"});
    copy([&](World& c) {
        REQUIRE(pull(c));
        c.set(ball, t::Mass{3});
        push(c);
    });
    for (int i = 0; i < 3; ++i) w.step();
    CHECK_FALSE(w.has<t::Mass>(ball));
    CHECK(w.system(World::kRunning));
    w.step();
    CHECK(w.has<t::Mass>(ball));
}

TEST_CASE("async: one of DaVinci's that is stopped ends and stays in the library; started, it begins from the top") {
    Sleeper sleeper;
    Board board;
    World& w = *board.world;
    w.system("train", sleeper.code(), asynchronous);
    REQUIRE(board.step_until([&] { return sleeper.began == 1; }));
    w.stop_system("train");
    CHECK(board.step_until([&] { return sleeper.ended == 1; }));
    for (int i = 0; i < 3; ++i) w.step();
    CHECK(sleeper.began == 1);
    CHECK_FALSE(w.has_system("train"));
    CHECK(info_of(w, "train").name.empty());
    CHECK(library_of(w, false) == Names{"train"});

    REQUIRE(w.system("train"));
    CHECK(info_of(w, "train").asynchronous);
    CHECK(library_of(w, false).empty());
    CHECK(board.step_until([&] { return sleeper.began == 2; }));
    // Stopped and started between two steps.
    w.stop_system("train");
    CHECK(w.system("train"));
    CHECK(board.step_until([&] { return sleeper.began == 3; }));
    CHECK(sleeper.ended == 2);

    w.remove_system("train");
    CHECK(board.step_until([&] { return sleeper.ended == 3; }));
    CHECK_FALSE(w.system("train"));
    CHECK(library_of(w, true) == Names{"dv.running"});
}

TEST_CASE("async: one of DaVinci's that an agent replaced is in the library stopped, the agent's is asynchronous too, and DaVinci's starts again") {
    Sleeper ours, agents;
    Board board;
    World& w = *board.world;
    w.system("train", ours.code(), asynchronous);
    REQUIRE(board.step_until([&] { return ours.began == 1; }));
    SUBCASE("while it runs") {}
    SUBCASE("while it is stopped") { w.stop_system("train"); }
    REQUIRE(w.replace_system("train", agents.code(), kAgent));
    CHECK(info_of(w, "train").asynchronous);
    CHECK(info_of(w, "train").author == kAgent);
    CHECK(library_of(w, false) == Names{"train"});
    CHECK(board.step_until([&] { return agents.began == 1; }));
    CHECK(ours.ended == 1);

    w.stop_system("train");
    CHECK(board.step_until([&] { return agents.ended == 1; }));
    CHECK_FALSE(w.has_system("train"));
    REQUIRE(w.system("train"));
    CHECK(info_of(w, "train").author == Author{});
    CHECK(board.step_until([&] { return ours.began == 2; }));
    CHECK(agents.began == 1);
}

TEST_CASE("async: one that an agent starts its own way is not in the library, and one of DaVinci's whose place it takes stays there stopped") {
    Sleeper sleeper;
    Board board;
    World& w = *board.world;
    const auto not_yet = [](const CopyStart&) { return std::unique_ptr<AsyncRun>(); };
    async_system(w, "indexer", not_yet, kAgent);
    CHECK(library_of(w, true) == Names{"dv.running"});
    w.system("train", sleeper.code(), asynchronous);
    REQUIRE(board.step_until([&] { return sleeper.began == 1; }));
    async_system(w, "train", not_yet, kAgent);
    CHECK(board.step_until([&] { return sleeper.ended == 1; }));
    CHECK(info_of(w, "train").author == kAgent);
    CHECK(library_of(w, false) == Names{"train"});
}

TEST_CASE("async: one of DaVinci's whose name was stopped, or is an agent's, goes into the library stopped, and one that returned is out of it") {
    Sleeper sleeper;
    Board board;
    World& w = *board.world;
    w.stop_system("train");
    w.system("train", sleeper.code(), asynchronous);
    REQUIRE(library_of(w, false) == Names{"train"});
    w.agent_system("mine", [](World&) {}, kAgent);
    w.system("mine", sleeper.code(), asynchronous);
    CHECK(library_of(w, false) == Names{"train", "mine"});
    CHECK(info_of(w, "mine").author == kAgent);
    for (int i = 0; i < 3; ++i) w.step();
    CHECK(sleeper.began == 0);
    CHECK(w.system("train"));
    CHECK(board.step_until([&] { return sleeper.began == 1; }));

    w.system("returns", [](World&) {}, asynchronous);
    CHECK(w.in_library("returns"));
    CHECK(board.step_until([&] { return !w.has_system("returns"); }));
    CHECK_FALSE(w.in_library("returns"));
}

TEST_CASE("async: one that can't start yet is asked again in every step") {
    Board board;
    int asked = 0;
    async_system(*board.world, "later", [&](const CopyStart&) {
        ++asked;
        return std::unique_ptr<AsyncRun>();
    });
    for (int i = 0; i < 3; ++i) board->step();
    CHECK(asked == 3);
    CHECK(board->has_system("later"));
    board->remove_system("later");
    board->step();
    CHECK(asked == 3);
}

TEST_CASE("async: one that throws ends alone, and its author is told") {
    Board board;
    Id other;
    board.in_step([&](World& w) { other = w.create(); });
    News news(board);
    board->system("faulty", [](World&) { throw std::runtime_error("no such file"); }, asynchronous, Author{kLocalDevice, 6});
    board->system("sound", [other](World& w) {
        while (pull(w)) {
            w.set(other, t::Mass{8});
            push(w);
        }
    }, asynchronous);
    CHECK(board.step_until([&] { return !news.lines.empty() && board->has<t::Mass>(other); }));
    REQUIRE(news.lines.size() == 1);
    CHECK(news.lines[0].agent == 6);
    CHECK(news.lines[0].text == "faulty: it threw: no such file");
    CHECK(news.lines[0].crashed);
    for (const World::SystemInfo& s : board->systems()) CHECK(s.crashed == (s.name == "faulty"));
}

TEST_CASE("async: one that makes more entities between two pushes than it has ids for ends alone, and its author is told") {
    Board board;
    News news(board);
    board->system("maker", [](World& w) {
        pull(w);
        for (int i = 0; i < 300000; ++i) w.create();
    }, asynchronous);
    REQUIRE(board.step_until([&] { return !news.lines.empty(); }));
    CHECK(news.count("it made more entities between two pushes than it has ids for") == 1);
    CHECK(news.lines[0].crashed);
    CHECK(board->store().live_entities() == 0);
}

TEST_CASE("async: one that sends an event larger than a push can be ends alone, and its author is told") {
    Board board;
    News news(board);
    Id target;
    board.in_step([&](World& w) { target = w.create(); });
    board->system("sender", [target](World& w) {
        TypeDesc d;
        d.name = "copied::Huge";
        d.size = 17u << 20;
        pull(w);
        const std::vector<std::byte> bytes(d.size);
        w.send_raw(target, w.component(d), bytes.data(), bytes.size());
    }, asynchronous);
    REQUIRE(board.step_until([&] { return !news.lines.empty(); }));
    CHECK(news.count("is more than a push can hand in") == 1);
    CHECK(news.lines[0].crashed);
}

TEST_CASE("async: a type the copy makes reaches the board, and a new layout made on the board reaches the copy") {
    Board board;
    Id ball;
    board.in_step([&](World& w) { ball = w.create(); });
    OnCopy copy(board, "typer");
    copy([&](World& w) {
        REQUIRE(pull(w));
        w.set(ball, Score{12});
    });
    copy.push_to(board);
    const TypeId score = board->store().find_type("copied::Score");
    REQUIRE(score != kNoType);
    CHECK(static_cast<const Score*>(board->store().get(ball, score))->points == 12);

    board.in_step([](World& w) { w.component(wider_score()); });
    copy([&](World& w) {
        REQUIRE(pull(w));
        CHECK(difference(*board.world, w) == "");
        const TypeId now = w.store().find_type("copied::Score");
        REQUIRE(w.store().type(now).size == 8);
        CHECK(static_cast<const Score*>(w.store().get(ball, now))->points == 12);
    });
}

TEST_CASE("async: payloads of every size put on a copy are on the board before what refers to them") {
    Board board;
    board->payloads();
    std::vector<Id> frames(6);
    board.in_step([&](World& w) {
        for (Id& id : frames) id = w.create();
    });
    size_t missing = 0;
    board->system(World::Phase::Publish, "test.missing", [&](World& w) {
        for (const Id id : frames)
            if (const Shot* s = w.get<Shot>(id)) missing += !w.payloads().has(s->picture);
    });
    const size_t sizes[] = {100, size_t(3) << 20, 0, size_t(64) << 10, size_t(300) << 10, 200};
    OnCopy copy(board, "painter");
    copy([&](World& w) {
        REQUIRE(pull(w));
        for (size_t i = 0; i < frames.size(); ++i) {
            const std::vector<std::byte> picture(sizes[i], std::byte(i + 1));
            w.set(frames[i], Shot{w.payloads().put(picture.data(), picture.size())});
        }
        push(w);
    });
    REQUIRE(board.step_until([&] { return board->has<Shot>(frames.back()); }));
    CHECK(missing == 0);
    for (size_t i = 0; i < frames.size(); ++i) {
        const PayloadBytes* bytes = board->payloads().get(board->get<Shot>(frames[i])->picture);
        REQUIRE(bytes);
        CHECK(*bytes == std::vector<std::byte>(sizes[i], std::byte(i + 1)));
    }
}

TEST_CASE("async: a payload put on a copy is on the board with the push") {
    Board board;
    board->payloads();
    Id frame;
    board.in_step([&](World& w) { frame = w.create(); });
    OnCopy copy(board, "painter");
    copy([&](World& w) {
        REQUIRE(pull(w));
        w.set(frame, Shot{w.payloads().put("pixels", 6)});
    });
    copy.push_to(board);
    REQUIRE(board->has<Shot>(frame));
    const auto* bytes = board->payloads().get(board->get<Shot>(frame)->picture);
    REQUIRE(bytes);
    CHECK(bytes->size() == 6);
}

TEST_CASE("async: two large pushes share what a step has room for, and hold up a small one by a step each") {
    Board board;
    Id reply;
    std::vector<Id> things(40000);
    board.in_step([&](World& w) {
        reply = w.create();
        for (Id& id : things) {
            id = w.create();
            w.set(id, t::Pos{});
        }
    });
    size_t most = 0;
    board->system(World::Phase::Publish, "test.counts", [&](World& w) { most = std::max(most, w.step_changes().size()); });
    std::deque<OnCopy> asleep;
    for (int i = 0; i < 20; ++i) asleep.emplace_back(board, "asleep " + std::to_string(i));
    OnCopy one(board, "one"), two(board, "two"), small(board, "small");
    const auto change = [&](OnCopy& copy, float t::Pos::*field) {
        copy([field](World& w) {
            REQUIRE(pull(w));
            w.query<t::Pos>().each([field](Id, t::Pos& p) { p.*field = 1; });
            push(w);
        });
    };
    change(one, &t::Pos::x);
    change(two, &t::Pos::y);
    small([&](World& w) {
        REQUIRE(pull(w));
        w.set(reply, Count{1, 0});
        push(w);
    });
    most = 0;
    int steps = 0;
    for (; !board->has<Count>(reply) && steps < 100; ++steps) board->step();
    CHECK(steps <= 3);
    const auto arrived = [&](float t::Pos::*field) { return std::count_if(things.begin(), things.end(), [&](Id id) { return board->get<t::Pos>(id)->*field == 1; }); };
    CHECK(board.step_until([&] { return arrived(&t::Pos::x) == long(things.size()) && arrived(&t::Pos::y) == long(things.size()); }));
    CHECK(most < 10000);
}

TEST_CASE("async: a system on a copy reads the board's payloads, while steps run late too") {
    Board board;
    const std::vector<std::byte> picture(size_t(3) << 20, std::byte(7)), kept(200, std::byte(8));
    Id frame;
    board.in_step([&](World& w) {
        frame = w.create();
        w.set(frame, Shot{w.payloads().put(picture.data(), picture.size(), w.step_number())});
    });
    // In no memory, as after a restart.
    const Hash128 on_disk = content_hash(kept.data(), kept.size()), nowhere = content_hash("none", 4);
    board->payloads().backing = [&](Hash128 h, std::vector<std::byte>& out) {
        out = kept;
        return h == on_disk;
    };
    board->system("test.late", [](World&) { spin(0.02); });
    OnCopy copy(board, "reader");
    copy.begin([&](World& w) {
        REQUIRE(pull(w));
        const PayloadBytes* seen = w.payloads().fetch(w.get<Shot>(frame)->picture);
        REQUIRE(seen);
        CHECK(*seen == picture);
        CHECK_FALSE(w.payloads().fetch(nowhere));
        const PayloadBytes* asked = nullptr;
        while (!(asked = w.payloads().fetch(on_disk)) && wait(w, 0.01)) {}
        REQUIRE(asked);
        CHECK(*asked == kept);
        CHECK_FALSE(w.payloads().fetch(nowhere));
    });
    REQUIRE(board.step_until([&] { return !copy.busy(); }));
}

TEST_CASE("async: a payload read while the board lets go of it is there as a whole, or not at all") {
    Board board;
    Id frame;
    board.in_step([&](World& w) { frame = w.create(); });
    board->system("test.film", [&](World& w) {
        const std::vector<std::byte> picture(size_t(1) << 20, std::byte(w.step_number()));
        w.set(frame, Shot{w.payloads().put(picture.data(), picture.size(), w.step_number())});
        w.payloads().sweep(w.step_number(), 1);
    });
    OnCopy copy(board, "viewer");
    int seen = 0, wrong = 0;
    const auto look = [&](World& w) {
        REQUIRE(pull(w));
        const Shot* s = w.get<Shot>(frame);
        const PayloadBytes* b = s ? w.payloads().fetch(s->picture) : nullptr;
        seen += b != nullptr;
        wrong += b && content_hash(b->data(), b->size()) != s->picture;
    };
    board->step();
    copy(look);
    CHECK(seen == 1);
    // It stops between finding the next one and reading it, until other bytes stand in its place.
    board->step();
    const Hash128 next = board->get<Shot>(frame)->picture;
    const std::byte* const place = board->payloads().get(next)->data();
    copy.begin_and_stop(look, kLarge);
    REQUIRE(board.step_until([&] { return content_hash(place, kLarge) != next; }));
    copy.go_on();
    REQUIRE(board.step_until([&] { return !copy.busy(); }));
    CHECK(seen == 1);
    copy.begin([&](World& w) {
        for (int i = 0; i < 200; ++i) look(w);
    });
    REQUIRE(board.step_until([&] { return !copy.busy(); }));
    CHECK(wrong == 0);
}

TEST_CASE("async: payloads a copy put or read are gone from it once the board has them") {
    Board board;
    board->payloads();
    Id frame;
    board.in_step([&](World& w) { frame = w.create(); });
    OnCopy copy(board, "painter");
    const auto here = [](World& w) { return w.payloads().bytes(); };
    copy([&](World& w) {
        REQUIRE(pull(w));
        const std::vector<std::byte> picture(size_t(3) << 20, std::byte(1));
        w.set(frame, Shot{w.payloads().put(picture.data(), picture.size())});
        REQUIRE(pull(w));
        CHECK(here(w) == size_t(3) << 20);
    });
    copy.begin([](World& w) { push(w); });
    REQUIRE(board.step_until([&] { return !copy.busy() && board->has<Shot>(frame); }));
    copy([&](World& w) {
        REQUIRE(pull(w));
        CHECK(here(w) == 0);
        REQUIRE(w.payloads().fetch(w.get<Shot>(frame)->picture));
        CHECK(here(w) == size_t(3) << 20);
        REQUIRE(pull(w));
        CHECK(here(w) == 0);
    });
}

TEST_CASE("async: a large push is spread over steps, and all of it arrives") {
    Board board;
    constexpr int kValues = 40000;
    std::vector<Id> balls;
    board.in_step([&](World& w) {
        for (int i = 0; i < kValues; ++i) {
            balls.push_back(w.create());
            w.set(balls.back(), t::Pos{0, 0});
        }
    });
    OnCopy copy(board, "mover");
    copy([&](World& w) {
        REQUIRE(pull(w));
        w.query<t::Pos>().each([](Id, t::Pos& p) { p.x = 1; });
        push(w);
    });
    auto arrived = [&] {
        int n = 0;
        for (const Id id : balls) n += board->get<t::Pos>(id)->x == 1;
        return n;
    };
    board->step();
    const int first = arrived();
    CHECK(first > 0);
    CHECK(first < kValues);
    CHECK(board.step_until([&] { return arrived() == kValues; }));
}
