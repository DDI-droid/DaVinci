#pragma once
#include <optional>
#include <unordered_map>
#include <vector>

#include "davinci/world.hpp"
#include "memory.hpp"

namespace dv::ipad_code {

// Where an entity's value is: a row of its table, or of the component's pool, which counts as table 0.
std::optional<Loc> row_of(const Store& s, Id id, TypeId t);

// The values a turn's code holds, copied into its memory. A column has one copy, filled 64 rows at a time as the code reaches them, so every loop and call sees the same value. When the turn ends, what is different goes back.
class Copies {
public:
    Copies(Store& s, Room& room) : s_(s), room_(room) {}

    // The address of the first of these rows' values, or of the ids of a table's rows.
    uint32_t values(TypeId t, uint32_t table, uint32_t first, uint32_t n, bool written);
    uint32_t ids(uint32_t table, uint32_t first, uint32_t n);
    // The address of a value whose copy the code holds already, about to be written; 0 when it has none.
    uint32_t to_overwrite(TypeId t, Loc at);
    // Writes the values that are different into the store, marks them changed, and starts afresh.
    void put_back(const Memory& memory);

private:
    struct Column {
        TypeId type;
        uint32_t table, address, rows, size;
        std::byte* values;
        // A bit for each 64 rows: copied, and handed out to be written.
        std::vector<uint64_t> copied, written;
    };
    Column& column(TypeId t, uint32_t table);
    void fill(Column& c, uint32_t first, uint32_t n);
    void put_back(const Column& c, std::byte* now, uint32_t first, uint32_t n);

    Store& s_;
    Room& room_;
    std::vector<Column> columns_;
    // By table and type; a table's ids have no type.
    std::unordered_map<uint64_t, size_t> by_place_;
};

} // namespace dv::ipad_code
