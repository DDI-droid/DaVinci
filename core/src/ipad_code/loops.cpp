#include "loops.hpp"

#include <algorithm>
#include <span>

namespace dv::ipad_code {

namespace {

// How many entities a loop is given at once.
constexpr uint32_t kRows = 1024, kScattered = 64;

std::vector<TypeId> stored(const World& w, const std::vector<TypeId>& types, bool sparse) {
    std::vector<TypeId> out;
    for (const TypeId t : types)
        if ((w.store().meta[t].pool >= 0) == sparse) out.push_back(t);
    return out;
}

} // namespace

Loop::Loop(World& w, std::vector<TypeId> types, uint32_t written, const std::vector<TypeId>& without, bool whole_tables)
    : QueryBase(&w, stored(w, types, false), stored(w, types, true)), types_(std::move(types)), written_(written), whole_tables_(whole_tables) {
    table_excl_ = stored(w, without, false);
    sparse_excl_ = stored(w, without, true);
    refresh();
    if (tables_only()) return;
    if (whole_tables) throw Stop{"each_chunk: every component must be stored in tables"};
    find_scattered();
}

// Only sparse components: the owners of the smallest pool. Otherwise the rows of the tables that match.
void Loop::find_scattered() {
    const Store& s = w_->store();
    const auto pool = [&](TypeId t) -> const Pool& { return s.pools[size_t(s.meta[t].pool)]; };
    const auto visit = [&](Id id) {
        const auto has = [&](TypeId t) { return s.pool_index(pool(t), id) >= 0; };
        if (std::ranges::all_of(sparse_req_, has) && std::ranges::none_of(sparse_excl_, has)) scattered_.push_back(id);
    };
    if (table_req_.empty() && !sparse_req_.empty()) {
        const Pool& smallest = pool(*std::ranges::min_element(sparse_req_, {}, [&](TypeId t) { return pool(t).count; }));
        for (uint32_t i = 0; i < smallest.count; ++i)
            if (matches(s.loc_of(s.place_of(smallest.owner[i])).table)) visit(smallest.owner[i]);
        return;
    }
    for (const uint32_t table : matched_)
        for (uint32_t row = 0; row < s.tables[table].rows; ++row) visit(s.tables[table].ids[row]);
}

uint32_t Loop::next_rows(Copies& copies) {
    const Store& s = w_->store();
    while (table_ < matched_.size() && row_ == s.tables[matched_[table_]].rows) {
        ++table_;
        row_ = 0;
    }
    if (table_ == matched_.size()) return 0;
    const uint32_t table = matched_[table_], left = s.tables[table].rows - row_, n = whole_tables_ ? left : std::min(left, kRows);
    found_ = {copies.ids(table, row_, n), false};
    for (size_t k = 0; k < types_.size(); ++k) found_.push_back(copies.values(types_[k], table, row_, n, written_ >> k & 1));
    row_ += n;
    return n;
}

uint32_t Loop::next_scattered(Copies& copies, Room& room) {
    const uint32_t n = uint32_t(std::min(scattered_.size() - entity_, size_t(kScattered)));
    if (!n) return 0;
    const std::span<const Id> ids(scattered_.data() + entity_, n);
    entity_ += n;
    if (!lists_) lists_ = room.take(kScattered * (sizeof(Id) + types_.size() * sizeof(uint32_t)));
    found_ = {lists_, true};
    std::vector<uint32_t> addresses;
    for (size_t k = 0; k < types_.size(); ++k) {
        found_.push_back(lists_ + kScattered * uint32_t(sizeof(Id) + k * sizeof(uint32_t)));
        for (const Id id : ids) {
            const Loc at = *row_of(w_->store(), id, types_[k]);
            addresses.push_back(copies.values(types_[k], at.table, at.row, 1, written_ >> k & 1));
        }
    }
    const Memory memory = room.memory();
    std::ranges::copy(ids, memory.at<Id>(lists_, n));
    for (size_t k = 0; k < types_.size(); ++k) std::copy_n(addresses.data() + k * n, n, memory.at<uint32_t>(found_[k + 2], n));
    return n;
}

} // namespace dv::ipad_code
