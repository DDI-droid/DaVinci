#include "davinci/kept.hpp"

#include <bit>
#include <cstring>

namespace dv {

namespace {

constexpr uint64_t first_rows(uint32_t n) { return n < 64 ? (uint64_t(1) << n) - 1 : ~uint64_t(0); }

// Copies the rows of one word of marks between two arrays that start at its first row.
void copy_rows(std::byte* to, const std::byte* from, uint32_t size, uint64_t rows) {
    const uint32_t n = uint32_t(std::bit_width(rows));
    if (rows == first_rows(n)) {
        std::memcpy(to, from, size_t(n) * size);
        return;
    }
    for (; rows; rows &= rows - 1) {
        const size_t at = size_t(std::countr_zero(rows)) * size;
        std::memcpy(to + at, from + at, size);
    }
}

// Of the rows of one word of marks, those with a field that differs; bytes of no field get their old content back.
uint64_t really_changed(const TypeInfo& type, const std::byte* was, std::byte* now, uint64_t rows) {
    const uint32_t n = uint32_t(std::bit_width(rows));
    if (rows == first_rows(n) && !std::memcmp(was, now, size_t(n) * type.size)) return 0;
    uint64_t changed = rows;
    for (; rows; rows &= rows - 1) {
        const size_t at = size_t(std::countr_zero(rows)) * type.size;
        for (const Gap& g : type.gaps) std::memcpy(now + at + g.offset, was + at + g.offset, g.size);
        if (!std::memcmp(was + at, now + at, type.size)) changed &= ~(rows & -rows);
    }
    return changed;
}

} // namespace

bool same_value(const TypeInfo& type, const void* a, const void* b) {
    const auto* x = static_cast<const std::byte*>(a);
    const auto* y = static_cast<const std::byte*>(b);
    uint32_t at = 0;
    for (const Gap& g : type.gaps) {
        if (std::memcmp(x + at, y + at, g.offset - at)) return false;
        at = g.offset + g.size;
    }
    return !std::memcmp(x + at, y + at, type.size - at);
}

Kept::Block& Kept::open(TypeId t, uint32_t block) {
    if (t >= blocks_.size()) blocks_.resize(size_t(t) + 1);
    std::vector<Block>& of_type = blocks_[t];
    if (block >= of_type.size()) of_type.resize(size_t(block) + 1);
    Block& b = of_type[block];
    if (b.handed) return b;
    if (!b.was) b.was = std::make_unique_for_overwrite<std::byte[]>(size_t(kBlockRows) * s_->type(t).size);
    b.handed = true;
    handed_.push_back({t, block});
    s_->mark_block(block, t);
    return b;
}

void Kept::keep(Block& b, TypeId t, uint32_t block, uint32_t word, uint64_t rows) {
    rows &= ~b.has[word];
    if (!rows) return;
    const uint32_t size = s_->type(t).size;
    const size_t at = size_t(word) * 64 * size;
    const TypeBlock now = s_->values_in(t, block);
    copy_rows(b.was.get() + at, now.values + at, size, rows);
    b.has[word] |= rows;
    b.marked[word] |= rows & now.dirty[word];
    now.dirty[word] |= rows;
}

void Kept::row(TypeId t, uint32_t block, uint32_t row) { keep(open(t, block), t, block, row / 64, uint64_t(1) << (row % 64)); }

void Kept::rows(const Table& tb, TypeId t) {
    each_block(tb, tb.rows, [&](uint32_t, uint32_t place, uint32_t n) {
        const uint32_t block = place >> kBlockShift;
        Block& b = open(t, block);
        for (uint32_t row = 0; row < n; row += 64) keep(b, t, block, row / 64, first_rows(n - row));
    });
}

void Kept::value(Id id, TypeId t) { value(s_->seat_of(id), t); }

void Kept::value(Store::Seat seat, TypeId t) {
    const TypeMeta& m = s_->meta[t];
    if (m.pool < 0) {
        if (s_->placed(*seat.place, t, m.size)) row(t, *seat.place >> kBlockShift, *seat.place & kRowMask);
        return;
    }
    const int32_t at = s_->pool_index_at(s_->pools[size_t(m.pool)], seat.slot);
    if (at >= 0) row(t, uint32_t(at) >> kRowBits, uint32_t(at) & kRowMask);
}

void Kept::compare() {
    for (const auto& [t, block] : handed_) {
        Block& b = blocks_[t][block];
        const TypeInfo& type = s_->type(t);
        const TypeBlock now = s_->values_in(t, block);
        for (uint32_t word = 0; word < b.has.size(); ++word) {
            if (!b.has[word]) continue;
            const size_t at = size_t(word) * 64 * type.size;
            now.dirty[word] &= ~b.has[word] | b.marked[word] | really_changed(type, b.was.get() + at, now.values + at, b.has[word]);
        }
        b.has = {};
        b.marked = {};
        b.handed = false;
    }
    handed_.clear();
}

const std::byte* Told::news(const TypeInfo& type, Id id, uint32_t slot, const void* value) {
    if (same(type, id, slot, value)) return nullptr;
    const size_t at = slot >> kRunBits, in_run = slot & kRunMask;
    if (at >= runs_.size()) runs_.resize(at + 1);
    std::unique_ptr<Run>& run = runs_[at];
    if (!run) run = std::make_unique<Run>(Run{{}, std::make_unique_for_overwrite<std::byte[]>(size_t(kRunSlots) * type.size)});
    run->ids[in_run] = id;
    std::byte* told = run->values.get() + in_run * type.size;
    std::memcpy(told, value, type.size);
    return told;
}

bool Told::same(const TypeInfo& type, Id id, uint32_t slot, const void* value) const {
    const size_t at = slot >> kRunBits, in_run = slot & kRunMask;
    if (at >= runs_.size() || !runs_[at] || runs_[at]->ids[in_run] != id) return false;
    return same_value(type, runs_[at]->values.get() + in_run * type.size, value);
}

void Told::forget(uint32_t slot, uint64_t op) {
    const size_t at = slot >> kRunBits;
    if (op >= from_ && at < runs_.size() && runs_[at]) runs_[at]->ids[slot & kRunMask] = {};
}

} // namespace dv
