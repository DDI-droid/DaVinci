#pragma once
#include <cstdlib>
#include <memory>
#include <string_view>
#include <utility>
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

inline size_t live_entities(const dv::Store& s) {
    size_t n = 0;
    for (size_t t = 1; t < s.tables.n; ++t) n += s.tables[t].rows;
    return n;
}

inline uint64_t id_run(dv::Id id) { return id.v >> dv::kRunBits; }
inline uint32_t slot_run(const dv::Store& s, dv::Id id) { return s.slot_of(id) >> dv::kRunBits; }

// Makes entities whose ids are a run apart, so each has a run to itself.
struct Apart {
    uint64_t made = 0;
    dv::Id operator()(dv::World& w, dv::Id parent = {}) {
        const dv::Id id(77, ++made * dv::kRunSlots);
        w.create_with_id(id, parent);
        return id;
    }
};

// What the arena's heap holds, and what stands in ranges, which used() leaves out: pages by slot, arrays as far as written, id tables.
inline size_t held_bytes(const dv::Store& s) {
    size_t n = s.arena->used();
    auto in_range = [&](bool ranged, size_t count, size_t size) { n += ranged ? count * size : 0; };
    for (const dv::RecPage* p : s.pages.at) n += p ? sizeof(*p) : 0;
    for (size_t i = 0; i < s.tables.n; ++i) {
        const dv::Table& t = s.tables[i];
        in_range(t.ids_reserved, t.tail.high, sizeof(*t.ids));
        in_range(t.slots_reserved, t.tail.high, sizeof(*t.slots));
        for (uint32_t c = 0; c < t.ntypes; ++c) in_range(t.cols[c].reserved, t.tail.high, t.cols[c].elem);
    }
    for (size_t i = 0; i < s.pools.n; ++i) {
        const dv::Pool& p = s.pools[i];
        in_range(p.data_reserved, p.tail.high, p.elem);
        in_range(p.owner_reserved, p.tail.high, sizeof(*p.owner));
        in_range(p.owner_slot_reserved, p.tail.high, sizeof(*p.owner_slot));
        for (const dv::MemberPage* m : p.member.at) n += m ? sizeof(*m) : 0;
    }
    const auto& ids = s.index;
    for (auto [table, size] : {std::pair(ids.tab, ids.cap), std::pair(ids.old, ids.old_cap), std::pair(ids.next, ids.next_cap)})
        in_range(table && s.arena->in_ranges(table), size, sizeof(*table));
    for (size_t i = ids.dropped.head; i < ids.dropped.items.n; ++i)
        if (const auto& d = ids.dropped.items[i]; d.t && s.arena->in_ranges(d.t)) n += d.bytes - d.done;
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
