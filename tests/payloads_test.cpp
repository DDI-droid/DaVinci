#include <doctest/doctest.h>

#include <algorithm>
#include <thread>
#include <vector>

#include "davinci/payloads.hpp"
#include "test_world.hpp"

using namespace dv;

namespace {

constexpr size_t kReserve = size_t(1) << 30, kBig = size_t(4) << 20, kSlack = size_t(64) << 10;
constexpr uint64_t kGrace = 600;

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
    CHECK(w->store().arena->used() < before + kSlack);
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
    const Hash128 kept = p.put("kept", 4, kGrace);
    for (uint64_t k = 0; k < kMany; ++k) p.put(&k, sizeof(k), 0);
    CHECK(memory.used() - before > Arena::kHuge);
    CHECK(p.sweep(kGrace, kGrace) == kMany);
    constexpr int kSettled = 10000;
    for (int i = 0; i < kSettled && memory.used() > before + kSlack; ++i) w->step();
    CHECK(memory.used() <= before + kSlack);
    CHECK(memory.check());
    CHECK(p.count() == 1);
    CHECK(p.has(kept));
}
