#include <doctest/doctest.h>

#include <algorithm>
#include <cstring>
#include <thread>
#include <vector>

#include "davinci/payloads.hpp"
#include "test_world.hpp"

using namespace dv;

namespace payloads_test {
struct Said {
    Hash128 words;
};
} // namespace payloads_test
DV_FIELDS(payloads_test::Said, words)

namespace {

constexpr size_t kReserve = size_t(1) << 30, kBig = size_t(4) << 20, kSlack = size_t(64) << 10;
constexpr uint64_t kGrace = 600;

// Steps the board until its memory is back to `size`, and returns how many steps that took.
int steps_until_back(World& w, size_t size) {
    constexpr int kMost = 10000;
    int steps = 0;
    for (; steps < kMost && w.store().arena->used() > size; ++steps) w.step();
    CHECK(w.store().arena->used() <= size);
    return steps;
}

} // namespace

TEST_CASE("payloads: a board keeps the bytes of each once, in its own memory, and has that memory back once they are freed") {
    auto w = test_world(0, kReserve);
    Payloads& p = w->payloads();
    const std::vector<std::byte> bytes(kBig, std::byte{5});
    const size_t before = w->store().arena->used();
    const Hash128 h = p.put(bytes.data(), bytes.size(), 0);
    CHECK(p.put(bytes.data(), bytes.size(), 0) == h);
    const size_t held = w->store().arena->used() - before;
    CHECK(held >= kBig);
    CHECK(held < 2 * kBig);
    CHECK(p.sweep(kGrace, kGrace) == 1);
    CHECK_FALSE(p.has(h));
    steps_until_back(*w, before + kSlack);
}

TEST_CASE("payloads: those that fall due together are freed a little each step, so clearing a page makes no step long") {
    auto w = test_world(0, kReserve);
    Payloads& p = w->payloads();
    constexpr size_t kMostAStep = size_t(4) << 20, kMostPayloads = 1024;
    size_t n = 0, count = 0;
    SUBCASE("pictures") { n = size_t(256) << 10, count = 200; }
    SUBCASE("outlines of strokes") { n = 2048, count = 10000; }
    std::vector<std::byte> bytes(n, std::byte{8});
    const size_t before = w->store().arena->used();
    for (size_t i = 0; i < count; ++i) {
        std::memcpy(bytes.data(), &i, sizeof(i));
        p.put(bytes.data(), n, 0);
    }
    size_t here = count, used = w->store().arena->used();
    p.sweep(kGrace, kGrace);
    for (int i = 0; i < 1000 && here; ++i) {
        REQUIRE(here - p.count() <= kMostPayloads);
        REQUIRE(used - std::min(used, w->store().arena->used()) <= kMostAStep);
        here = p.count();
        used = w->store().arena->used();
        w->step();
    }
    CHECK(here == 0);
    steps_until_back(*w, before + kSlack);
}

TEST_CASE("payloads: a large one goes back in slices, a step for each") {
    auto w = test_world(0, kReserve);
    Payloads& p = w->payloads();
    const std::vector<std::byte> film(size_t(40) << 20, std::byte{9});
    const size_t before = w->store().arena->used();
    const Hash128 h = p.put(film.data(), film.size(), 0);
    p.sweep(kGrace, kGrace);
    CHECK_FALSE(p.has(h));
    CHECK(steps_until_back(*w, before + kSlack) >= 10);
}

TEST_CASE("payloads: one put again while others wait to be freed stays") {
    auto w = test_world(0, kReserve);
    Payloads& p = w->payloads();
    std::vector<std::byte> bytes(size_t(1) << 20);
    std::vector<Hash128> h;
    for (uint8_t i = 0; i < 40; ++i) {
        bytes[0] = std::byte{i};
        h.push_back(p.put(bytes.data(), bytes.size(), 0));
    }
    p.sweep(kGrace, kGrace);
    p.put(bytes.data(), bytes.size(), kGrace);
    for (int i = 0; i < 100; ++i) w->step();
    CHECK(p.has(h.back()));
    CHECK(p.count() == 1);
    p.sweep(2 * kGrace, kGrace);
    CHECK_FALSE(p.has(h.back()));
}

TEST_CASE("payloads: a board whose payloads come faster than a step frees them catches up, and its memory stays within a bound") {
    constexpr uint64_t kSteps = 480, kSweepEvery = 60, kAStep = 4;
    constexpr size_t kMost = size_t(600) << 20;
    auto w = test_world(0, size_t(1) << 32);
    Payloads& p = w->payloads();
    std::vector<std::byte> bytes(size_t(1) << 20);
    size_t most = 0;
    for (uint64_t step = 0; step < kSteps; ++step) {
        for (uint64_t k = 0; k < kAStep; ++k) {
            const uint64_t number = step * kAStep + k;
            std::memcpy(bytes.data(), &number, sizeof(number));
            p.put(bytes.data(), bytes.size(), step);
        }
        if (step % kSweepEvery == 0) p.sweep(step, 0);
        w->step();
        if (step >= kSteps / 2) most = std::max(most, w->store().arena->used());
    }
    CHECK(most < kMost);
}

TEST_CASE("payloads: one an event names stays as long as one put in the step the event was raised in") {
    auto w = test_world(0, kReserve);
    Payloads& p = w->payloads();
    const Hash128 words = p.put("words", 5, w->step_number());
    for (int i = 0; i < 10; ++i) w->step();
    const uint64_t raised = w->step_number();
    w->emit(w->create(), payloads_test::Said{words});
    p.sweep(raised + kGrace - 1, kGrace);
    CHECK(p.has(words));
    p.sweep(raised + kGrace, kGrace);
    CHECK_FALSE(p.has(words));
}

TEST_CASE("payloads: bytes another thread still reads outlive the board's hold on them, and go when that thread lets go") {
    auto w = test_world(0, kReserve);
    Payloads& p = w->payloads();
    const std::vector<std::byte> bytes(kBig, std::byte{6});
    const size_t before = w->store().arena->used();
    const Hash128 h = p.put(bytes.data(), bytes.size(), 0);
    auto reader = p.share(h);
    CHECK(p.sweep(kGrace, kGrace) == 1);
    CHECK_FALSE(p.has(h));
    CHECK(w->store().arena->used() - before >= kBig);
    bool whole = false;
    std::thread([held = std::move(reader), &bytes, &whole] { whole = std::equal(held->begin(), held->end(), bytes.begin(), bytes.end()); }).join();
    CHECK(whole);
    CHECK(w->store().arena->used() < before + kSlack);
}

TEST_CASE("payloads: once most of very many are freed, the table that found them shrinks, and the board has that memory back too") {
    auto w = test_world(0, kReserve);
    Payloads& p = w->payloads();
    const Arena& memory = *w->store().arena;
    const size_t before = memory.used();
    constexpr uint64_t kMany = 60000;
    for (uint64_t k = 0; k < kMany; ++k) p.put(&k, sizeof(k), 0);
    const Hash128 kept = p.put("kept", 4, kGrace);
    CHECK(memory.used() - before > Arena::kHuge);
    p.sweep(kGrace, kGrace);
    steps_until_back(*w, before + kSlack);
    CHECK(memory.check());
    CHECK(p.count() == 1);
    CHECK(p.has(kept));
}
