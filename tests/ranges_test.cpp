#include <doctest/doctest.h>

#include <algorithm>
#include <cstdint>
#include <iterator>
#include <map>
#include <random>
#include <utility>
#include <vector>

#include "../core/src/render/ranges.hpp"

using dv::render::Ranges;

namespace {

struct ReferenceRanges {
    std::map<uint32_t, uint32_t> free;
    uint32_t end = 0;

    uint32_t take(uint32_t n) {
        auto best = free.end();
        for (auto it = free.begin(); it != free.end(); ++it)
            if (it->second >= n && (best == free.end() || it->second < best->second)) best = it;
        if (best != free.end()) {
            uint32_t at = best->first, left = best->second - n;
            free.erase(best);
            if (left) free.emplace(at + n, left);
            return at;
        }
        uint32_t at = end;
        end += n;
        return at;
    }

    void give(uint32_t at, uint32_t n) {
        if (n == 0) return;
        auto next = free.lower_bound(at);
        if (next != free.end() && next->first == at + n) {
            n += next->second;
            next = free.erase(next);
        }
        if (next != free.begin()) {
            auto prev = std::prev(next);
            if (prev->first + prev->second == at) {
                at = prev->first;
                n += prev->second;
                free.erase(prev);
            }
        }
        if (at + n == end) {
            end = at;
            return;
        }
        free.emplace(at, n);
    }
};

} // namespace

TEST_CASE("ranges: take chooses the smallest free range that fits") {
    Ranges ranges;
    uint32_t large = ranges.take(20);
    ranges.take(1);
    uint32_t small = ranges.take(5);
    ranges.take(1);
    uint32_t medium = ranges.take(10);
    ranges.take(1);

    ranges.give(large, 20);
    ranges.give(small, 5);
    ranges.give(medium, 10);

    CHECK(ranges.take(4) == small);
    CHECK(ranges.take(8) == medium);
}

TEST_CASE("ranges: random allocation and release matches a best-fit reference") {
    Ranges ranges;
    ReferenceRanges reference;
    std::mt19937 random(0x50A6);
    std::vector<std::pair<uint32_t, uint32_t>> active;
    std::vector<uint8_t> occupied;
    bool valid = true;

    auto release = [&](size_t index) {
        auto [at, size] = active[index];
        if (uint64_t(at) + size > occupied.size()) valid = false;
        else
            for (uint32_t i = 0; i < size; ++i) {
                if (!occupied[at + i]) valid = false;
                occupied[at + i] = 0;
            }
        ranges.give(at, size);
        reference.give(at, size);
        active[index] = active.back();
        active.pop_back();
    };

    for (uint32_t step = 0; step < 10000; ++step) {
        bool free_one = !active.empty() && random() % 100 < 45;
        if (free_one) {
            release(random() % active.size());
        } else {
            uint32_t size = 1 + random() % 64;
            uint32_t at = ranges.take(size);
            uint32_t expected = reference.take(size);
            if (at != expected || uint64_t(at) + size > ranges.end()) valid = false;
            if (occupied.size() < ranges.end()) occupied.resize(ranges.end(), 0);
            if (uint64_t(at) + size > occupied.size()) valid = false;
            else
                for (uint32_t i = 0; i < size; ++i) {
                    if (occupied[at + i]) valid = false;
                    occupied[at + i] = 1;
                }
            active.emplace_back(at, size);
        }
        if (ranges.end() != reference.end) valid = false;
    }

    while (!active.empty()) release(active.size() - 1);
    CHECK(valid);
    CHECK(ranges.end() == 0);
    CHECK(reference.end == 0);
    CHECK(reference.free.empty());
    CHECK(std::none_of(occupied.begin(), occupied.end(), [](uint8_t used) { return used != 0; }));
    CHECK(ranges.take(1) == 0);
    CHECK(reference.take(1) == 0);
    ranges.give(0, 1);
    reference.give(0, 1);
    CHECK(ranges.end() == 0);
}
