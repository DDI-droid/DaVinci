#pragma once
#include <array>
#include <memory>
#include <utility>
#include <vector>

#include "davinci/store.hpp"

namespace dv {

// Of the values among 64 in a row, those a field of which differs from the copy; the others get the copy's bytes back.
uint64_t really_changed(const TypeInfo& type, const std::byte* was, std::byte* now, uint64_t among);
// Whether two values are the same in every field.
bool same_value(const TypeInfo& type, const void* a, const void* b);
// Copies the rows of one word of marks between two arrays that start at its first row.
void copy_rows(std::byte* to, const std::byte* from, uint32_t size, uint64_t rows);
constexpr uint64_t first_rows(uint32_t n) { return n < 64 ? (uint64_t(1) << n) - 1 : ~uint64_t(0); }

// The values agents' code was handed to write, as they were before, so that only those it left different count as changed.
class Kept {
public:
    explicit Kept(Store* s) : s_(s) {}
    // Before the first n rows of a block, or one row, are handed out; true when nothing of the block was kept yet.
    bool rows(TypeId t, uint32_t block, uint32_t n);
    void row(TypeId t, uint32_t block, uint32_t row);
    // Marks the rows of a block that differ now, and lets the copies go.
    void settle(TypeId t, uint32_t block);
    void settle_all();

private:
    struct Block {
        std::unique_ptr<std::byte[]> was;
        std::array<uint64_t, kBlockRows / 64> has{};
    };
    struct OfType {
        std::vector<Block> blocks;
        std::vector<std::unique_ptr<std::byte[]>> spare;
    };
    Block& open(TypeId t, uint32_t block, bool& first);
    void keep(Block& b, TypeId t, uint32_t block, uint32_t word, uint64_t rows);

    Store* s_;
    std::vector<OfType> types_;
    std::vector<std::pair<TypeId, uint32_t>> handed_;
};

// Whether a write is marked as it is handed out: always in the process that owns the store, and where collecting compares.
DV_INLINE constexpr bool marks_visited(const Kept* kept) { return kWay == Way::AtCollect || !kept; }

} // namespace dv
