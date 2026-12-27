#include <doctest/doctest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <random>
#include <stdexcept>
#include <thread>

#include "davinci/copy.hpp"
#include "davinci/framework.hpp"
#include "davinci/payloads.hpp"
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

double seconds_since(Clock::time_point t) { return duration<double>(Clock::now() - t).count(); }

// A board as a node runs it: whatever writes it does so inside a step.
struct Board {
    std::unique_ptr<World> world = test_world(0, kReserve);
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
    void begin(World::SystemFn f) {
        std::lock_guard<std::mutex> g(shared_->m);
        shared_->next = std::move(f);
        shared_->cv.notify_all();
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
        World::SystemFn next;
        bool quit = false;
        std::atomic<bool> started{false};

        void work(World& w) {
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

} // namespace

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
    copy.begin([&](World& w) {
        while (pulls < 50 && pull(w)) ++pulls;
    });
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
        w.store().set_next_counter(w.device(), w.store().next_counter(w.device()) + 900000);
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
    copy.begin([&](World& w) { CHECK(wait(w, agent)); });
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
    std::vector<std::pair<uint16_t, std::string>> told;
    on_async_crash(*board.world, [&](const std::string& system, Author a, const std::string& why) { told.push_back({a.agent, system + ": " + why}); });
    board->system("faulty", [](World&) { throw std::runtime_error("no such file"); }, asynchronous, Author{kLocalDevice, 6});
    board->system("sound", [other](World& w) {
        while (pull(w)) {
            w.set(other, t::Mass{8});
            push(w);
        }
    }, asynchronous);
    CHECK(board.step_until([&] { return !told.empty() && board->has<t::Mass>(other); }));
    REQUIRE(told.size() == 1);
    CHECK(told[0].first == 6);
    CHECK(told[0].second == "faulty: it threw: no such file");
    for (const World::SystemInfo& s : board->systems()) CHECK(s.crashed == (s.name == "faulty"));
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

    board.in_step([&](World& w) {
        TypeDesc wider = describe<Score>();
        wider.size = 8;
        wider.fields.push_back({"bonus", 4, 4, 1, Scalar::I32});
        wider.defaults = {};
        w.component(wider);
    });
    copy([&](World& w) {
        REQUIRE(pull(w));
        CHECK(difference(*board.world, w) == "");
        const TypeId now = w.store().find_type("copied::Score");
        REQUIRE(w.store().type(now).size == 8);
        CHECK(static_cast<const Score*>(w.store().get(ball, now))->points == 12);
    });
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
