#pragma once
#include <doctest/doctest.h>

#include "davinci/store.hpp"

// Registers a test body once per record index, so a suite runs on the node's store and on an iPad's.
#define DV_INDEX_CAT2(a, b) a##b
#define DV_INDEX_CAT(a, b) DV_INDEX_CAT2(a, b)
#define INDEX_CASE(name) INDEX_CASE_IMPL(name, DV_INDEX_CAT(index_case_, __LINE__))
#define INDEX_CASE_IMPL(name, fn)                                    \
    static void fn(::dv::RecordIndex ix);                            \
    TEST_CASE(name " [dense]") { fn(::dv::RecordIndex::Dense); }     \
    TEST_CASE(name " [hashed]") { fn(::dv::RecordIndex::Hashed); }   \
    static void fn([[maybe_unused]] ::dv::RecordIndex ix)
