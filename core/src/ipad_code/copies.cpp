#include "copies.hpp"

#include <cstring>

namespace dv::ipad_code {

namespace {

constexpr size_t kPage = 64 << 10;
constexpr uint32_t kFill = 64;
// Where a component that holds nothing is; nobody reads it.
constexpr uint32_t kNothing = 16;

constexpr uint64_t place_key(uint32_t table, TypeId t) { return uint64_t(table) << 32 | t; }

// The fields only, so the bytes between them stay as they were.
void copy_value(const TypeInfo& type, std::byte* to, const std::byte* from) {
    uint32_t at = 0;
    for (const Gap& g : type.gaps) {
        std::memcpy(to + at, from + at, g.offset - at);
        at = g.offset + g.size;
    }
    std::memcpy(to + at, from + at, type.size - at);
}

} // namespace

uint32_t Room::take(size_t bytes) {
    bytes = align_up(bytes, 16);
    if (used_ + bytes > size_) {
        const size_t pages = (std::max(bytes, 2 * size_) + kPage - 1) / kPage;
        const uint32_t start = dv_wasm_grow(caller_, uint32_t(pages));
        if (!start) throw Stop{"it needs more memory than code on an iPad gets"};
        start_ = start;
        size_ = pages * kPage;
        used_ = 0;
    }
    const uint32_t address = start_ + uint32_t(used_);
    used_ += bytes;
    return address;
}

std::optional<Loc> row_of(const Store& s, Id id, TypeId t) {
    const Store::Seat seat = s.seat_of(id);
    if (!*seat.place) return std::nullopt;
    const int32_t pool = s.meta[t].pool;
    if (pool < 0) {
        const Loc at = s.loc_of(*seat.place);
        return s.table_has(at.table, t) ? std::optional(at) : std::nullopt;
    }
    const int32_t index = s.pool_index_at(s.pools[size_t(pool)], seat.slot);
    return index < 0 ? std::nullopt : std::optional(Loc{0, uint32_t(index)});
}

Copies::Column& Copies::column(TypeId t, uint32_t table) {
    const auto [at, added] = by_place_.try_emplace(place_key(table, t), columns_.size());
    if (!added) return columns_[at->second];
    Column c{t, table, 0, 0, 0, nullptr, {}, {}};
    if (t == kNoType) {
        const Table& tb = s_.tables[table];
        c.rows = tb.rows;
        c.size = sizeof(Id);
        c.values = reinterpret_cast<std::byte*>(tb.ids);
    } else {
        c.size = s_.meta[t].size;
        if (table) {
            const Table& tb = s_.tables[table];
            c.rows = tb.rows;
            c.values = tb.cols[s_.col_index[size_t(table) * s_.stride + t]].data;
        } else {
            const Pool& pool = s_.pools[size_t(s_.meta[t].pool)];
            c.rows = pool.count;
            c.values = pool.data;
        }
    }
    c.address = room_.take(size_t(c.rows) * c.size);
    c.copied.resize(bit_words(bit_words(c.rows)));
    c.written.resize(c.copied.size());
    return columns_.emplace_back(std::move(c));
}

void Copies::fill(Column& c, uint32_t first, uint32_t n) {
    for (uint32_t part = first / kFill; part * kFill < first + n; ++part) {
        if (get_bit(c.copied.data(), part)) continue;
        set_bit(c.copied.data(), part);
        const size_t from = size_t(part) * kFill * c.size, bytes = size_t(std::min(kFill, c.rows - part * kFill)) * c.size;
        std::memcpy(room_.memory().at<std::byte>(c.address + uint32_t(from), bytes), c.values + from, bytes);
    }
}

uint32_t Copies::values(TypeId t, uint32_t table, uint32_t first, uint32_t n, bool written) {
    if (t != kNoType && !s_.meta[t].size) return kNothing;
    Column& c = column(t, table);
    fill(c, first, n);
    if (written)
        for (uint32_t part = first / kFill; part * kFill < first + n; ++part) set_bit(c.written.data(), part);
    return c.address + first * c.size;
}

uint32_t Copies::ids(uint32_t table, uint32_t first, uint32_t n) { return values(kNoType, table, first, n, false); }

uint32_t Copies::to_overwrite(TypeId t, Loc at) {
    const auto found = by_place_.find(place_key(at.table, t));
    if (found == by_place_.end()) return 0;
    Column& c = columns_[found->second];
    if (!get_bit(c.copied.data(), at.row / kFill)) return 0;
    set_bit(c.written.data(), at.row / kFill);
    return c.address + at.row * c.size;
}

void Copies::put_back(const Memory& memory) {
    for (const Column& c : columns_) {
        for (uint32_t first = 0; first < c.rows; first += kFill) {
            if (!get_bit(c.written.data(), first / kFill)) continue;
            const uint32_t n = std::min(kFill, c.rows - first);
            put_back(c, memory.at<std::byte>(c.address + first * c.size, size_t(n) * c.size), first, n);
        }
    }
    columns_.clear();
    by_place_.clear();
}

void Copies::put_back(const Column& c, std::byte* now, uint32_t first, uint32_t n) {
    std::byte* was = c.values + size_t(first) * c.size;
    if (!std::memcmp(was, now, size_t(n) * c.size)) return;
    const TypeInfo& type = s_.type(c.type);
    uint64_t changed = 0;
    for (uint32_t i = 0; i < n; ++i, was += c.size, now += c.size) {
        if (same_value(type, was, now)) continue;
        copy_value(type, was, now);
        set_bit(&changed, i);
    }
    if (!changed) return;
    const uint32_t block = c.table ? s_.tables[c.table].blocks[first >> kRowBits] : first >> kRowBits;
    s_.values_in(c.type, block).dirty[(first & kRowMask) / 64] |= changed;
    s_.mark_block(block, c.type);
}

} // namespace dv::ipad_code
