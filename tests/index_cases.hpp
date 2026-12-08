#pragma once
#include <doctest/doctest.h>

#include <memory>

#include "davinci/world.hpp"

// Each body runs on a fresh world and on one with recycled slots and an id table that grew, shrank and may still be moving.
enum class Slots { Fresh, Recycled };

inline std::unique_ptr<dv::World> make_world(uint16_t device, size_t reserve, Slots slots) {
    auto w = dv::World::create(device, reserve);
    if (slots == Slots::Fresh) return w;
    dv::Store& s = w->store();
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
    return w;
}

#define DV_INDEX_CAT2(a, b) a##b
#define DV_INDEX_CAT(a, b) DV_INDEX_CAT2(a, b)
#define INDEX_CASE(name) INDEX_CASE_IMPL(name, DV_INDEX_CAT(index_case_, __LINE__))
#define INDEX_CASE_IMPL(name, fn)                                  \
    static void fn(Slots ix);                                      \
    TEST_CASE(name " [fresh]") { fn(Slots::Fresh); }               \
    TEST_CASE(name " [recycled]") { fn(Slots::Recycled); }         \
    static void fn([[maybe_unused]] Slots ix)
