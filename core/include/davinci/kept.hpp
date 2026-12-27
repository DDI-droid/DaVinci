#pragma once
#include <array>
#include <memory>
#include <utility>
#include <vector>

#include "davinci/store.hpp"

namespace dv {

// Whether two values are the same in every field.
bool same_value(const TypeInfo& type, const void* a, const void* b);

// What agents' code was handed to write in a turn, as it was before, so that only what it left different counts as changed.
class Kept {
public:
    explicit Kept(Store* s) : s_(s) {}
    // Before a row is handed out: copies it, and marks it in case the process dies.
    void row(TypeId t, uint32_t block, uint32_t row);
    // The same for every row of a table, and for an entity's value, in its row or in the type's pool; nothing if it has none.
    void rows(const Table& tb, TypeId t);
    void value(Id id, TypeId t);
    void value(Store::Seat seat, TypeId t);
    // Takes back the marks of what is the same as before, and starts afresh.
    void compare();

private:
    struct Block {
        std::unique_ptr<std::byte[]> was;
        // A bit for each row copied, and for each of those that was marked already.
        std::array<uint64_t, kBlockRows / 64> has{}, marked{};
        bool handed = false;
    };
    Block& open(TypeId t, uint32_t block);
    void keep(Block& b, TypeId t, uint32_t block, uint32_t word, uint64_t rows);

    Store* s_;
    // By type and block; a block keeps its memory for the next turn.
    std::vector<std::vector<Block>> blocks_;
    std::vector<std::pair<TypeId, uint32_t>> handed_;
};

} // namespace dv
