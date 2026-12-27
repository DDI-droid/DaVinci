#include "board_reader.hpp"

#include "davinci/payloads.hpp"

namespace dv {

namespace {

// No run of ids begins here.
constexpr uint64_t kNoRun = ~uint64_t(0);

// Words that may be read out of any value.
typedef uint64_t __attribute__((may_alias)) Word;
typedef uint32_t __attribute__((may_alias)) HalfWord;

} // namespace

// Word by word; the thread sanitizer isn't told, because the caller checks.
__attribute__((no_sanitize("thread"))) void read_shared(const void* from, void* to, size_t n) {
    const auto* f = static_cast<const std::byte*>(from);
    auto* t = static_cast<std::byte*>(to);
    size_t at = 0;
    if (uintptr_t(f) % sizeof(Word) == 0)
        for (; at + sizeof(Word) <= n; at += sizeof(Word)) {
            const Word w = *reinterpret_cast<const volatile Word*>(f + at);
            __builtin_memcpy(t + at, &w, sizeof(w));
        }
    if (uintptr_t(f) % sizeof(HalfWord) == 0)
        for (; at + sizeof(HalfWord) <= n; at += sizeof(HalfWord)) {
            const HalfWord w = *reinterpret_cast<const volatile HalfWord*>(f + at);
            __builtin_memcpy(t + at, &w, sizeof(w));
        }
    for (; at < n; ++at) t[at] = *static_cast<const volatile std::byte*>(f + at);
}

bool BoardReader::lasts() const {
    std::atomic_thread_fence(std::memory_order_acquire);
    return steps_->turn.load(std::memory_order_relaxed) == turn_;
}

bool BoardReader::read(const void* from, void* to, size_t n) const {
    read_shared(from, to, n);
    return lasts();
}

bool BoardReader::open_payloads() {
    static_assert(std::is_trivially_copyable_v<Store>);
    turn_ = steps_->turn.load(std::memory_order_acquire);
    return turn_ % 2 == 0 && read(board_, s_);
}

bool BoardReader::payload(Hash128 h, const std::byte*& at, size_t& size) const {
    void* table;
    return read(&s_.arena->payloads, table) && Payloads::find_beside(*this, table, h, at, size);
}

bool BoardReader::open() {
    static_assert(std::is_trivially_copyable_v<Pool> && std::is_trivially_copyable_v<Table>);
    run_first_ = kNoRun;
    if (!open_payloads()) return false;
    metas_.resize(s_.meta.n);
    pool_at_.resize(s_.pools.n);
    pools_.resize(s_.pools.n);
    tables_.resize(s_.tables.n);
    if (!read(s_.meta.data, metas_.data(), metas_.size() * sizeof(TypeMeta))) return false;
    if (!read(s_.pools.ptrs.data, pool_at_.data(), pool_at_.size() * sizeof(Pool*))) return false;
    for (size_t i = 0; i < pools_.size(); ++i)
        if (!read(pool_at_[i], pools_[i])) return false;
    return true;
}

bool BoardReader::table(uint32_t index, const TableView*& out) {
    TableView& v = tables_[index];
    out = &v;
    if (v.turn == turn_) return true;
    v.turn = 0;
    Table* at;
    if (!read(s_.tables.ptrs.data + index, at) || !read(at, v.table)) return false;
    v.types.resize(v.table.ntypes);
    if (!read(v.table.types, v.types.data(), v.types.size() * sizeof(TypeId))) return false;
    v.turn = turn_;
    return true;
}

bool BoardReader::text(const Str& s, std::string& out) const {
    out.resize(s.len);
    return read(s.p, out.data(), s.len);
}

bool BoardReader::type(TypeId t, TypeDesc& out) const {
    TypeInfo info;
    if (!read(s_.types.data + t, info) || !text(info.name, out.name) || !text(info.source, out.source)) return false;
    out.version = info.version;
    out.size = info.size;
    out.align = info.align;
    out.flags = info.flags;
    out.storage = info.storage;
    std::vector<FieldInfo> fields(info.fields.n);
    if (!read(info.fields.data, fields.data(), fields.size() * sizeof(FieldInfo))) return false;
    out.fields.clear();
    for (const FieldInfo& f : fields) {
        out.fields.push_back({{}, f.offset, f.size, f.count, f.kind, f.delivery});
        if (!text(f.name, out.fields.back().name)) return false;
    }
    out.defaults.resize(info.defaults.n);
    return read(info.defaults.data, out.defaults.data(), out.defaults.size());
}

// The id table's own search, where every bucket is checked before its places are followed.
bool BoardReader::find_run(Id id) {
    const uint64_t key = IdRuns::key(id);
    run_first_ = id.v & ~uint64_t(kRunMask);
    run_ = {};
    const IdRuns& runs = s_.id_table;
    for (const auto& [buckets, cap] : {std::pair(runs.tab, runs.cap), std::pair(runs.old, runs.old_cap)})
        for (uint64_t i = IdEntry::hash(key); cap; ++i) {
            IdEntry e;
            if (!read(buckets + (i & (cap - 1)), e)) return false;
            if (IdEntry::empty(e)) break;
            if (!IdEntry::full(e) || e.key != key) continue;
            run_ = e;
            return true;
        }
    return true;
}

bool BoardReader::find(Id id, Place& out) {
    out = {};
    if ((id.v ^ run_first_) >= kRunSlots && !find_run(id)) return false;
    if (!run_.run) return true;
    const uint32_t low = uint32_t(id.v) & kRunMask;
    out.slot = run_.run << kRunBits | low;
    return read(run_.places + low, out.place);
}

bool BoardReader::stand(Place& out) const {
    RowBlock block;
    Link link;
    if (!read(s_.blocks.data + (out.place >> kBlockShift), block) || !read(block.links + (out.place & kRowMask), link)) return false;
    out.table = block.table;
    if (!link.parent) return true;
    IdRun above;
    if (!read(s_.runs.data + (link.parent >> kRunBits), above)) return false;
    out.parent = Id(above.first.v + (link.parent & kRunMask));
    return true;
}

bool BoardReader::value(const Place& at, TypeId t, bool& has, std::vector<std::byte>& to) const {
    has = false;
    if (t >= metas_.size()) return true;
    const TypeMeta& m = metas_[t];
    const std::byte* from = nullptr;
    if (m.pool < 0) {
        TypeBlock block{};
        if (m.blocks && !read(m.blocks + (at.place >> kBlockShift), block)) return false;
        if (!block.values) return true;
        from = block.values + size_t(at.place & kRowMask) * m.size;
    } else {
        const Pool& p = pools_[size_t(m.pool)];
        const uint32_t page = at.slot >> kPageBits;
        if (page >= p.member.at.n) return true;
        MemberPage* members;
        uint32_t index = 0;
        if (!read(p.member.at.data + page, members)) return false;
        if (members && !read(members->at + (at.slot & (kPageSlots - 1)), index)) return false;
        if (!index) return true;
        from = p.data + size_t(index - 1) * p.elem;
    }
    has = true;
    const size_t end = to.size();
    to.resize(end + m.size);
    return read(from, to.data() + end, m.size);
}

} // namespace dv
