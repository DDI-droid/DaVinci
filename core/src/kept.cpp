#include "davinci/kept.hpp"

#include <cstring>

namespace dv {

namespace {

template <class Word> uint64_t differing_words(const std::byte* was, const std::byte* now, uint32_t n) {
    uint64_t rows = 0;
    for (uint32_t i = 0; i < n; ++i) {
        Word a, b;
        std::memcpy(&a, was + i * sizeof(Word), sizeof(Word));
        std::memcpy(&b, now + i * sizeof(Word), sizeof(Word));
        rows |= uint64_t(a != b) << i;
    }
    return rows;
}

bool differs(const std::byte* was, const std::byte* now, uint32_t size, uint32_t first, uint32_t n) {
    const size_t at = size_t(first) * size;
    return std::memcmp(was + at, now + at, size_t(n) * size) != 0;
}

// Values that stayed the same are passed over 64, then 8 at a time.
uint64_t differing(const std::byte* was, const std::byte* now, uint32_t size, uint32_t n) {
    if (!differs(was, now, size, 0, n)) return 0;
    if (size == 4) return differing_words<uint32_t>(was, now, n);
    if (size == 8) return differing_words<uint64_t>(was, now, n);
    uint64_t rows = 0;
    for (uint32_t first = 0; first < n; first += 8) {
        const uint32_t some = std::min(n - first, 8u);
        if (!differs(was, now, size, first, some)) continue;
        for (uint32_t i = first; i < first + some; ++i) rows |= uint64_t(differs(was, now, size, i, 1)) << i;
    }
    return rows;
}

} // namespace

uint64_t really_changed(const TypeInfo& type, const std::byte* was, std::byte* now, uint64_t among) {
    const uint32_t n = 64 - uint32_t(std::countl_zero(among));
    uint64_t rows = 0;
    if (among == first_rows(n)) {
        rows = differing(was, now, type.size, n);
    } else {
        for (uint64_t left = among; left; left &= left - 1) {
            const uint32_t i = uint32_t(std::countr_zero(left));
            rows |= uint64_t(differs(was, now, type.size, i, 1)) << i;
        }
    }
    if (!type.gaps.n) return rows;
    for (uint64_t left = rows; left; left &= left - 1) {
        const uint32_t i = uint32_t(std::countr_zero(left));
        const size_t at = size_t(i) * type.size;
        for (const Gap& g : type.gaps) std::memcpy(now + at + g.offset, was + at + g.offset, g.size);
        if (!differs(was, now, type.size, i, 1)) rows &= ~(uint64_t(1) << i);
    }
    return rows;
}

bool same_value(const TypeInfo& type, const void* a, const void* b) {
    const auto* x = static_cast<const std::byte*>(a);
    const auto* y = static_cast<const std::byte*>(b);
    uint32_t at = 0;
    for (const Gap& g : type.gaps) {
        if (std::memcmp(x + at, y + at, g.offset - at) != 0) return false;
        at = g.offset + g.size;
    }
    return std::memcmp(x + at, y + at, type.size - at) == 0;
}

void copy_rows(std::byte* to, const std::byte* from, uint32_t size, uint64_t rows) {
    const uint32_t n = 64 - uint32_t(std::countl_zero(rows));
    if (rows == first_rows(n)) {
        std::memcpy(to, from, size_t(n) * size);
        return;
    }
    for (; rows; rows &= rows - 1) {
        const size_t at = size_t(std::countr_zero(rows)) * size;
        std::memcpy(to + at, from + at, size);
    }
}

Kept::Block& Kept::open(TypeId t, uint32_t block, bool& first) {
    if (t >= types_.size()) types_.resize(size_t(t) + 1);
    OfType& of = types_[t];
    if (block >= of.blocks.size()) of.blocks.resize(size_t(block) + 1);
    Block& b = of.blocks[block];
    first = !b.was;
    if (!first) return b;
    if (of.spare.empty()) {
        b.was = std::make_unique_for_overwrite<std::byte[]>(size_t(kBlockRows) * s_->type(t).size);
    } else {
        b.was = std::move(of.spare.back());
        of.spare.pop_back();
    }
    handed_.push_back({t, block});
    return b;
}

void Kept::keep(Block& b, TypeId t, uint32_t block, uint32_t word, uint64_t rows) {
    const uint64_t missing = rows & ~b.has[word];
    if (!missing) return;
    const uint32_t size = s_->type(t).size;
    const size_t at = size_t(word) * 64 * size;
    copy_rows(b.was.get() + at, s_->values_in(t, block).values + at, size, missing);
    b.has[word] |= missing;
}

bool Kept::rows(TypeId t, uint32_t block, uint32_t n) {
    if constexpr (kWay == Way::AtCollect) {
        for (uint32_t first = 0; first < n; first += 64) s_->see(t, block, first / 64, first_rows(n - first));
        return false;
    }
    bool first_time = false;
    Block& b = open(t, block, first_time);
    for (uint32_t first = 0; first < n; first += 64) keep(b, t, block, first / 64, first_rows(n - first));
    return first_time;
}

void Kept::row(TypeId t, uint32_t block, uint32_t row) {
    const uint64_t bit = uint64_t(1) << (row & 63);
    if constexpr (kWay == Way::AtCollect) return s_->see(t, block, row / 64, bit);
    bool first_time = false;
    keep(open(t, block, first_time), t, block, row / 64, bit);
}

void Kept::settle(TypeId t, uint32_t block) {
    OfType& of = types_[t];
    Block& b = of.blocks[block];
    if (!b.was) return;
    const TypeInfo& type = s_->type(t);
    const TypeBlock now = s_->values_in(t, block);
    uint64_t any = 0;
    for (uint32_t word = 0; word < b.has.size(); ++word) {
        if (!b.has[word]) continue;
        const size_t at = size_t(word) * 64 * type.size;
        const uint64_t changed = really_changed(type, b.was.get() + at, now.values + at, b.has[word]);
        now.dirty[word] |= changed;
        any |= changed;
    }
    if (any) s_->mark_block(block, t);
    b.has = {};
    of.spare.push_back(std::move(b.was));
}

void Kept::settle_all() {
    for (const auto& [t, block] : handed_) settle(t, block);
    handed_.clear();
}

} // namespace dv
