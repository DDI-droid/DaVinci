#pragma once
#include <cstring>
#include <stdexcept>
#include <vector>

#include "davinci/world.hpp"

namespace dv::python {

// A query over components known by their numbers, and one loop over what matches; structural changes wait until it goes.
class Loop : public QueryBase {
public:
    // `written` has a bit for each component that the loop may write.
    Loop(World& w, std::vector<TypeId> types, uint32_t written, const std::vector<TypeId>& without)
        : QueryBase(&w, stored(w, types, false), stored(w, types, true)), store_(w.store()), types_(std::move(types)), written_(written) {
        table_excl_ = stored(w, without, false);
        sparse_excl_ = stored(w, without, true);
        refresh();
        begin_loop();
    }
    ~Loop() {
        write_back();
        mark_table();
        end_loop();
    }
    Loop(const Loop&) = delete;
    Loop& operator=(const Loop&) = delete;

    // The next table that has rows, with the start of each component's column, null for a tag's; none after the last.
    const Table* next_table(void** columns) {
        if (!tables_only()) throw std::runtime_error("each_chunk is for components that are stored in tables; each takes them all");
        mark_table();
        while (table_ < matched_.size() && !store_.tables[matched_[table_]].rows) ++table_;
        if (table_ == matched_.size()) return nullptr;
        const uint32_t number = matched_[table_++];
        now_ = &store_.tables[number];
        for (size_t k = 0; k < types_.size(); ++k)
            columns[k] = now_->cols[store_.col_index[size_t(number) * store_.stride + types_[k]]].data;
        return now_;
    }

    // The next entity, with its values put where `values` says; what the loop changes there goes back before the one after it. None after the last.
    Id next_entity(void* const* values) {
        if (!at_) entities_ = matching();
        write_back();
        if (at_ == entities_.size()) return {};
        entity_ = entities_[at_++];
        values_.assign(values, values + types_.size());
        given_.clear();
        for (size_t k = 0; k < types_.size(); ++k) {
            const auto* value = static_cast<const std::byte*>(store_.get(entity_, types_[k]));
            given_.insert(given_.end(), value, value + size(k));
            if (size(k)) std::memcpy(values_[k], value, size(k));
        }
        return entity_;
    }

private:
    static std::vector<TypeId> stored(const World& w, const std::vector<TypeId>& types, bool sparse) {
        std::vector<TypeId> out;
        for (const TypeId t : types)
            if ((w.store().meta[t].pool >= 0) == sparse) out.push_back(t);
        return out;
    }
    uint32_t size(size_t k) const { return store_.meta[types_[k]].size; }
    bool writes(size_t k) const { return (written_ >> k & 1) && size(k); }

    // Every value of a column that was handed out counts as written; a push compares them.
    void mark_table() {
        for (size_t k = 0; now_ && k < types_.size(); ++k)
            if (writes(k)) store_.mark_rows(*now_, types_[k], now_->rows);
        now_ = nullptr;
    }
    void write_back() {
        const std::byte* given = given_.data();
        for (size_t k = 0; entity_ && k < types_.size(); given += size(k++)) {
            if (!writes(k) || !std::memcmp(values_[k], given, size(k))) continue;
            std::memcpy(store_.get(entity_, types_[k]), values_[k], size(k));
            store_.mark(entity_, types_[k]);
        }
        entity_ = {};
    }

    Store& store_;
    std::vector<TypeId> types_;
    uint32_t written_;
    // The table whose columns are out now, and the next one.
    const Table* now_ = nullptr;
    size_t table_ = 0;
    // The entities, the next one, and the one whose values are out now: where they are, and as they were given.
    std::vector<Id> entities_;
    size_t at_ = 0;
    Id entity_;
    std::vector<void*> values_;
    std::vector<std::byte> given_;
};

} // namespace dv::python
