#pragma once
#include <doctest/doctest.h>

#include "test_world.hpp"

// Each body runs on a fresh world and on one with recycled slots and an id table that grew, shrank and may still be moving.
#define DV_INDEX_CAT2(a, b) a##b
#define DV_INDEX_CAT(a, b) DV_INDEX_CAT2(a, b)
#define INDEX_CASE(name) INDEX_CASE_IMPL(name, DV_INDEX_CAT(index_case_, __LINE__))
#define INDEX_CASE_IMPL(name, fn)                                  \
    static void fn(Slots ix);                                      \
    TEST_CASE(name " [fresh]") { fn(Slots::Fresh); }               \
    TEST_CASE(name " [recycled]") { fn(Slots::Recycled); }         \
    static void fn([[maybe_unused]] Slots ix)
