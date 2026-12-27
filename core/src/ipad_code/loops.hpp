#pragma once
#include <vector>

#include "copies.hpp"

namespace dv::ipad_code {

// A query's loop in compiled code: each next() hands it a run of the entities that match, in the order the main node visits them.
class Loop : public QueryBase {
public:
    Loop(World& w, std::vector<TypeId> types, uint32_t written, const std::vector<TypeId>& without, bool whole_tables);

    // How many there are in the next run; 0 after the last.
    uint32_t next(Copies& copies, Room& room) { return tables_only() ? next_rows(copies) : next_scattered(copies, room); }
    // Where that run is: its ids, whether its values are scattered, and each component's values, or the list of their addresses.
    const std::vector<uint32_t>& found() const { return found_; }

private:
    uint32_t next_rows(Copies& copies);
    uint32_t next_scattered(Copies& copies, Room& room);
    void find_scattered();

    std::vector<TypeId> types_;
    // A bit for each component that the loop may write.
    uint32_t written_;
    bool whole_tables_;
    // Where it is: a table of those that match and a row of it, or an entity of scattered_.
    size_t table_ = 0;
    uint32_t row_ = 0;
    std::vector<Id> scattered_;
    size_t entity_ = 0;
    // The lists of ids and addresses of scattered values.
    uint32_t lists_ = 0;
    std::vector<uint32_t> found_;
};

} // namespace dv::ipad_code
