#pragma once
#include <cstdlib>
#include <memory>
#include <string_view>
#include <vector>

#include "davinci/world.hpp"

// A fresh world, or one with recycled slots and an id table that grew, shrank and may still be moving.
enum class Slots { Fresh, Recycled };

// Slots used and freed again by another device's elements, which also had parents.
inline void recycle(dv::Store& s) {
    constexpr uint16_t kOther = 999;
    std::vector<dv::Id> ids;
    for (uint64_t k = 1; k <= 5000; ++k) {
        ids.push_back(dv::Id(kOther, k));
        s.create_with_id(ids.back(), k % 3 ? ids[size_t(k / 3)] : dv::Id{});
    }
    for (size_t i = 1; i < ids.size(); i += 2) s.destroy(ids[i]);
    for (size_t i = 0; i < ids.size(); i += 2) s.destroy(ids[i]);
    s.drain_log([](const dv::StructOp&) {});
    s.drain_orphans([](const dv::Orphan&) {});
    s.drain_changes([](dv::Id, dv::TypeId, const void*) {});
}

inline size_t live_elements(const dv::Store& s) {
    size_t n = 0;
    for (size_t t = 1; t < s.tables.n; ++t) n += s.tables[t].rows;
    return n;
}

inline uint32_t run_of(const dv::Store& s, dv::Id id) { return s.slot_of(id) >> dv::kRunBits; }
inline uint64_t id_run(dv::Id id) { return id.v >> dv::kRunBits; }

// Makes elements whose ids are a run apart, so each has a run of slots and an entry in the id table to itself.
struct Apart {
    uint64_t made = 0;
    dv::Id operator()(dv::World& w, dv::Id parent = {}) {
        dv::Id id(77, ++made * dv::kRunSlots);
        w.create_with_id(id, parent);
        return id;
    }
};

// What the arena's heap holds, and the pages by slot that used() leaves out because they stand in ranges.
inline size_t held_bytes(const dv::Store& s) {
    size_t n = s.arena->used();
    for (const dv::RecPage* p : s.pages.at) n += p ? sizeof(*p) : 0;
    for (size_t i = 0; i < s.pools.n; ++i)
        for (const dv::MemberPage* m : s.pools[i].member.at) n += m ? sizeof(*m) : 0;
    return n;
}

inline std::unique_ptr<dv::World> make_world(uint16_t device, size_t reserve, Slots slots) {
    auto w = dv::World::create(device, reserve);
    if (slots == Slots::Recycled) recycle(w->store());
    return w;
}

inline Slots test_slots() {
    const char* v = std::getenv("DV_TEST_SLOTS");
    return v && std::string_view(v) == "recycled" ? Slots::Recycled : Slots::Fresh;
}

// Worlds for tests that make their own: recycled when DV_TEST_SLOTS=recycled, so CI runs those suites both ways.
inline std::unique_ptr<dv::World> test_world(uint16_t device, size_t reserve = dv::World::kDefaultReserve) {
    return make_world(device, reserve, test_slots());
}
