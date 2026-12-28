// Live sync of many things at once: how often each one's place comes to the iPad, and how new it is.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <thread>
#include <utility>
#include <vector>

#include "sync_rig.hpp"

namespace quic_test {
namespace {

// Things the main node moves at every step, and what the iPad has of each. The hash check never runs, so only what live sync sends counts.
struct Crowd {
    Machine main;
    UdpRelay line;
    Machine x;
    Forest forest;
    Id xe;
    std::vector<Id> things;
    std::vector<int> shown, news;
    int at = 0;

    explicit Crowd(int count, bool over_a_slow_line = false)
        : main(main_with_types(no_hash_check())), line(address_of(*main.stack)),
          x(joining("n4-x", dv::MachineKind::IPad, main, over_a_slow_line ? through(line) : Start{})), forest{main, {&x}}, xe(join(forest, x)) {
        for (int i = 0; i < count; ++i) add(60);
    }
    static Start no_hash_check() {
        Start start;
        start.sync.timing.summary_every = 1000000;
        return start;
    }
    // A quarter of what a thousand things at every step need.
    static Start through(UdpRelay& line) {
        line.limit(1000000, std::chrono::milliseconds(5));
        Start start;
        start.main_address = line.address();
        return start;
    }
    Id add(float hz) {
        const Id id = main.world->create(xe, dv::Placement{});
        dv::live_sync(*main.world, id, hz);
        things.push_back(id);
        shown.push_back(0);
        news.push_back(0);
        return id;
    }
    void arrive() {
        REQUIRE(forest.until([&] {
            return std::all_of(things.begin(), things.end(), [&](Id id) { return x.world->has<dv::LiveSync>(id) && x.world->has<dv::Placement>(id); });
        }));
        forest.run(10);
    }
    void move(Id id, int to) {
        dv::Placement p;
        p.pos = {double(to), 0, 0};
        main.world->set(id, p);
    }
    int place(Id id) { return int(x.world->get<dv::Placement>(id)->pos.x); }
    // Steps at 60 a second, each moving every thing on by one.
    void run(int steps) {
        for (int s = 0; s < steps; ++s) {
            const auto next = std::chrono::steady_clock::now() + std::chrono::microseconds(16667);
            ++at;
            for (Id id : things) move(id, at);
            forest.step();
            for (size_t i = 0; i < things.size(); ++i) {
                const int now = place(things[i]);
                CHECK_MESSAGE(now >= shown[i], "a place went back from " << shown[i] << " to " << now);
                news[i] += now != shown[i];
                shown[i] = now;
            }
            std::this_thread::sleep_until(next);
        }
    }
    int least_news() const { return *std::min_element(news.begin(), news.end()); }
    int oldest() const { return at - *std::min_element(shown.begin(), shown.end()); }
    bool all_at(int to) {
        return std::all_of(things.begin(), things.end(), [&](Id id) { return place(id) == to; });
    }
};

} // namespace

TEST_CASE("sync: a thousand things with live sync all arrive with every step, and one that asks for 10 a second at 10") {
    constexpr int kSteps = 120;
    Crowd crowd(1000);
    const Id seldom = crowd.add(10);
    crowd.arrive();
    crowd.things.pop_back();
    int in_time = 0, seldom_news = 0, seldom_was = 0;
    for (int step = 1; step <= kSteps; ++step) {
        crowd.move(seldom, step);
        crowd.run(1);
        crowd.x.world->step();
        in_time += crowd.all_at(step);
        REQUIRE(wait_until([&] {
            crowd.x.world->step();
            return crowd.all_at(step);
        }, kJoinMs));
        seldom_news += crowd.place(seldom) != std::exchange(seldom_was, crowd.place(seldom));
    }
    std::printf("LIVE a thousand: all arrived in each of %d steps, in %d of them before the next, and the one at 10 a second %d times\n", kSteps, in_time, seldom_news);
    CHECK(seldom_news >= kSteps / 6 - 1);
    CHECK(seldom_news <= kSteps / 6 + 1);
    CHECK(in_time >= kSteps * 9 / 10);
}

TEST_CASE("sync: on a line too slow for all of them, every live thing goes on arriving, and what arrives is new") {
    Crowd crowd(1000, true);
    crowd.arrive();
    crowd.run(60);
    std::fill(crowd.news.begin(), crowd.news.end(), 0);
    int oldest = 0;
    for (int i = 0; i < 180; ++i) {
        crowd.run(1);
        oldest = std::max(oldest, crowd.oldest());
    }
    std::printf("LIVE slow line: in 180 steps the least new places of one is %d, the most %d, and the oldest place shown was %d steps old\n", crowd.least_news(),
                *std::max_element(crowd.news.begin(), crowd.news.end()), oldest);
    CHECK(crowd.least_news() >= 10);
    CHECK(oldest <= 40);
    CHECK(crowd.forest.until([&] { return crowd.all_at(crowd.at); }));
}

TEST_CASE("sync: a live value the link had no room for goes once there is room, not when its next turn comes") {
    Crowd crowd(40);
    const Id seldom = crowd.add(1);
    crowd.arrive();
    crowd.things.pop_back();
    crowd.shown.pop_back();
    crowd.news.pop_back();
    // Its next turn has come, so a new place is due at once.
    crowd.run(61);
    // The iPad takes nothing for a while, until the link holds all it may.
    for (int step = 1; step <= 40; ++step) {
        ++crowd.at;
        for (Id id : crowd.things) crowd.move(id, crowd.at);
        if (step == 40) crowd.move(seldom, crowd.at);
        crowd.main.world->step();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    const int place = crowd.at;
    int waited = 0;
    for (; waited < 100 && crowd.place(seldom) != place; ++waited) crowd.run(1);
    std::printf("LIVE no room: the place came %d steps after the iPad went on\n", waited);
    CHECK(waited <= 20);
}

} // namespace quic_test
