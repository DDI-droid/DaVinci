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

// The notices of dropped writes a world hears: element and why.
struct Drops {
    std::vector<std::pair<uint64_t, dv::Status>> heard;
    explicit Drops(dv::World& w) {
        w.on<dv::WriteDropped>([this](dv::World&, dv::Id id, const dv::WriteDropped& d) { heard.push_back({id.v, d.status}); });
    }
};
