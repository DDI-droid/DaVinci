#include "davinci/payloads.hpp"

#include <blake3.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <utility>

#include "board_reader.hpp"
#include "davinci/lib/loader.hpp"
#include "davinci/lib/media.hpp"
#include "davinci/render/shader.hpp"

namespace dv {

// BLAKE3's first 128 bits.
Hash128 content_hash(const void* data, size_t n) {
    blake3_hasher hasher;
    blake3_hasher_init(&hasher);
    blake3_hasher_update(&hasher, data, n);
    uint8_t bytes[16];
    blake3_hasher_finalize(&hasher, bytes, sizeof(bytes));
    Hash128 out;
    std::memcpy(&out.lo, bytes, sizeof(out.lo));
    std::memcpy(&out.hi, bytes + sizeof(out.lo), sizeof(out.hi));
    if (!out) out.lo = 1;
    return out;
}

namespace {

// Memory from a board's arena, or from the heap when there is none.
void* take(Arena* arena, size_t n) {
    void* p = arena ? arena->alloc(n) : std::malloc(n);
    DV_CHECK(p, "payloads: no memory for %zu bytes", n);
    return p;
}

void give_back(Arena* arena, void* p) {
    if (arena) arena->free(p);
    else std::free(p);
}

} // namespace

const PayloadBytes* PayloadBytes::make(Arena* arena, const void* data, size_t n) {
    auto* b = new (take(arena, sizeof(PayloadBytes) + n)) PayloadBytes(arena, n);
    if (n) std::memcpy(static_cast<void*>(b + 1), data, n);
    return b;
}

bool PayloadBytes::was_last() const { return holders_.fetch_sub(1, std::memory_order_acq_rel) == 1; }

void PayloadBytes::let_go(const PayloadBytes* b) {
    if (b->was_last()) give_back(b->arena_, const_cast<PayloadBytes*>(b));
}

struct Payloads::Entry {
    // Null while the payload is named but not here.
    const PayloadBytes* bytes = nullptr;
    Hash128 previous;
    uint64_t touched = 0, born = 0, image_ticket = 0;
    uint32_t refs = 0, image_refs = 0;
    bool pinned = false, image_listed = false;
    // In `unreferenced_`, where it also stays when it is referred to again, until a sweep comes to it.
    bool listed = false;
    // This machine's files turned out not to have it.
    bool not_in_files = false;
    // Whether peers are asked for it then.
    bool ask = false, near_ask = false;
    // Looked for without an entity, so it's kept whoever is gone.
    bool for_code = false;
};

// Payloads by hash, with their bytes and buckets where the table itself stands.
struct Payloads::Table {
    using Bucket = SteadyEntry<std::pair<Hash128, Entry>, Hash128, SteadyFirst, Hash128Hash>;
    struct Buckets {
        Table& of;
        Bucket* make(uint64_t n) {
            void* p = take(of.arena, n * sizeof(Bucket));
            if (of.arena) of.arena->zero(p, n * sizeof(Bucket));
            else std::memset(p, 0, n * sizeof(Bucket));
            return static_cast<Bucket*>(p);
        }
        Bucket* reuse(uint64_t) { return nullptr; }
        void drop(Bucket* t, uint64_t n) { of.drop(t, n * sizeof(Bucket)); }
    };
    // Memory the table is done with, noted in its own first bytes.
    struct Dropped {
        Dropped* next;
        size_t bytes;
    };

    Arena* arena;
    SteadyCore<Bucket> core{};
    size_t bytes = 0;
    uint64_t arrivals = 0;
    Dropped* dropped = nullptr;

    static Table* make(Arena* arena) { return new (take(arena, sizeof(Table))) Table{arena}; }
    static void end(Table* t) {
        t->core.each([](Bucket& b) {
            if (const PayloadBytes* bytes = b.item().second.bytes) PayloadBytes::let_go(bytes);
        });
        t->core.clear(Buckets{*t});
        t->release(SIZE_MAX);
        give_back(t->arena, t);
    }
    Entry* find(Hash128 h) const {
        Bucket* b = core.entry(h);
        return b ? &b->item().second : nullptr;
    }
    Entry& at(Hash128 h) {
        if (Entry* e = find(h)) return *e;
        return core.insert(Buckets{*this}, h).item().second;
    }
    void release_bytes(Entry& e) {
        if (!e.bytes) return;
        const PayloadBytes* b = std::exchange(e.bytes, nullptr);
        bytes -= b->size();
        if (b->was_last()) drop(const_cast<PayloadBytes*>(b), sizeof(PayloadBytes) + b->size());
    }
    void erase(Hash128 h, Entry& e) {
        release_bytes(e);
        core.erase(Buckets{*this}, h);
    }
    void drop(void* p, size_t n) {
        if (p) dropped = new (p) Dropped{dropped, n};
    }
    // Gives up to `most` dropped bytes back, a large block from its end on; returns how much of `most` is left.
    size_t release(size_t most) {
        while (dropped && most) {
            if (most < dropped->bytes) {
                dropped->bytes -= most;
                if (arena) arena->discard(reinterpret_cast<std::byte*>(dropped) + dropped->bytes, most);
                return 0;
            }
            most -= dropped->bytes;
            give_back(arena, std::exchange(dropped, dropped->next));
        }
        return most;
    }
};

Payloads::Table& Payloads::own_table() {
    if (!table_) table_ = Table::make(nullptr);
    return *table_;
}

Payloads::Table* Payloads::board_table() const { return agents_ ? static_cast<Table*>(agents_->store().arena->payloads) : nullptr; }

Payloads::Entry* Payloads::find(Hash128 h) const {
    for (const Table* t : {table_, board_table()})
        if (Entry* e = t ? t->find(h) : nullptr) return e;
    return nullptr;
}

size_t Payloads::count() const {
    const Table* b = board_table();
    return (table_ ? table_->core.live : 0) + (b ? b->core.live : 0);
}

size_t Payloads::bytes() const {
    const Table* b = board_table();
    return (table_ ? table_->bytes : 0) + (b ? b->bytes : 0);
}

uint64_t Payloads::arrivals() const {
    const Table* b = board_table();
    return (table_ ? table_->arrivals : 0) + (b ? b->arrivals : 0);
}

// The table's own search, where every bucket is checked before its bytes are followed.
bool Payloads::find_beside(const BoardReader& board, const void* table, Hash128 h, const std::byte*& at, size_t& size) {
    using Bucket = Table::Bucket;
    at = nullptr;
    if (!table) return true;
    SteadyCore<Bucket> core;
    if (!board.read(&static_cast<const Table*>(table)->core, core)) return false;
    for (const auto& [buckets, cap] : {std::pair(core.tab, core.cap), std::pair(core.old, core.old_cap)})
        for (uint64_t i = Bucket::hash(h); cap; ++i) {
            Bucket b{};
            if (!board.read(buckets + (i & (cap - 1)), b)) return false;
            if (Bucket::empty(b)) break;
            if (!Bucket::full(b) || Bucket::key_of(b) != h) continue;
            const PayloadBytes* bytes = b.item().second.bytes;
            if (!bytes) return true;
            if (!board.read(&bytes->size_, size)) return false;
            at = bytes->data();
            return true;
        }
    return true;
}

Hash128 Payloads::put(const void* data, size_t n, uint64_t step) {
    Hash128 h = content_hash(data, n);
    if (keep(h, data, n, step) && on_put) on_put(h, get(h)->data(), n);
    return h;
}

Payloads::NewBytes Payloads::new_bytes(size_t n) {
    Arena* const arena = own_table().arena;
    if (arena && (n > arena->reserved() || sizeof(PayloadBytes) + n > arena->left())) return {};
    return {new (take(arena, sizeof(PayloadBytes) + n)) PayloadBytes(arena, n), {this}};
}

// They go a fixed amount a step, as all others do.
void Payloads::Drop::operator()(PayloadBytes* b) const { of->own_table().drop(b, sizeof(PayloadBytes) + b->size()); }

void Payloads::put(Hash128 h, NewBytes bytes, uint64_t step) {
    const PayloadBytes* const b = bytes.get();
    if (keep(h, step, [&](Arena*) { return bytes.release(); }) && on_put) on_put(h, b->data(), b->size());
}

bool Payloads::keep(Hash128 h, const void* data, size_t n, uint64_t step) {
    return keep(h, step, [&](Arena* arena) { return PayloadBytes::make(arena, data, n); });
}

// Bytes agents' code puts that the board has already are only kept from being freed.
template <class Make> bool Payloads::keep(Hash128 h, uint64_t step, Make&& make) {
    const Table* b = board_table();
    if (Entry* e = b ? b->find(h) : nullptr; e && e->bytes) {
        e->touched = agents_->board_step();
        return false;
    }
    Table& t = own_table();
    Entry& e = t.at(h);
    e.touched = step;
    if (!e.refs) list(h, e);
    if (e.bytes) return false;
    store(t, h, make(t.arena), step);
    wake(h);
    return true;
}

// Bytes that are new here also count what they name, such as a drawing's shader and its code.
void Payloads::store(Table& t, Hash128 h, const PayloadBytes* bytes, uint64_t step) {
    Entry& e = t.at(h);
    e.bytes = bytes;
    e.ask = e.near_ask = false;
    e.born = e.touched = step;
    t.bytes += bytes->size();
    ++t.arrivals;
    if (agents_) return;
    for (Hash128 named : render::named_payloads(*bytes)) ref(named, +1, step);
}

const PayloadBytes* Payloads::get(Hash128 h) const {
    const Entry* e = find(h);
    return e ? e->bytes : nullptr;
}

// Agents' code gets a copy of its own: its process can end at any moment, and would never let go of the board's.
std::shared_ptr<const PayloadBytes> Payloads::share(Hash128 h) const {
    const PayloadBytes* b = get(h);
    if (!b) return nullptr;
    if (agents_) b = PayloadBytes::make(nullptr, b->data(), b->size());
    else b->holders_.fetch_add(1, std::memory_order_relaxed);
    return {b, &PayloadBytes::let_go};
}

bool Payloads::touch(Hash128 h, uint64_t step) {
    Entry* e = find(h);
    if (!e || !e->bytes) return false;
    e->touched = step;
    return true;
}

const PayloadBytes* Payloads::fetch(Hash128 h, uint64_t step) { return bring(h, step, true); }

const PayloadBytes* Payloads::held(Hash128 h, uint64_t step) { return bring(h, step, false); }

// The one place where bytes that aren't here are asked for; an empty hash names none.
const PayloadBytes* Payloads::bring(Hash128 h, uint64_t step, bool ask) {
    if (!h) return nullptr;
    if (const PayloadBytes* here = get(h)) return here;
    if (!loader) {
        if (const PayloadBytes* read = read_now(h, step)) return read;
    } else if (loader->take(h)) {
        if (const PayloadBytes* here = get(h)) return here;
    }
    if (asks_) asks_->missed_ = true;
    if (on_miss) {
        on_miss(h, ask);
        return nullptr;
    }
    Entry& e = own_table().at(h);
    e.touched = step;
    const bool near = asks_ && asks_->near_;
    if (ask) {
        e.near_ask = e.ask ? e.near_ask && near : near;
        e.ask = true;
    }
    e.for_code |= !asks_;
    if (!e.refs) list(h, e);
    const bool newly = asks_ && waits_.insert({h, asks_->id_.v}).second;
    if (e.not_in_files || !loader || !backing) {
        if (ask) {
            if (near && ask_near_peers) ask_near_peers(h);
            else if (ask_peers) ask_peers(h);
        }
        return nullptr;
    }
    if (newly || !loader->reads(h)) loader->read(h, asks_ ? asks_->id_ : Id{});
    if (asks_) asks_->reading_ = true;
    return nullptr;
}

bool Payloads::wake(Hash128 h) {
    bool any = false;
    for (auto at = waits_.lower_bound({h, 0}); at != waits_.end() && at->payload == h; at = waits_.erase(at)) {
        if (!tracked_ || !tracked_->alive(Id(at->entity))) continue;
        woken_.push_back(Id(at->entity));
        any = true;
    }
    return any;
}

bool Payloads::being_read(Hash128 h) const { return loader && loader->reads(h); }

const PayloadBytes* Payloads::read_now(Hash128 h, uint64_t step) {
    if (const PayloadBytes* here = get(h)) return here;
    std::vector<std::byte> data;
    if (!backing || !backing(h, data) || content_hash(data.data(), data.size()) != h) return nullptr;
    keep(h, data.data(), data.size(), step);
    return get(h);
}

std::shared_ptr<const PayloadBytes> Payloads::read_file(Hash128 h) const {
    std::vector<std::byte> data;
    if (!backing(h, data) || content_hash(data.data(), data.size()) != h) return nullptr;
    return {PayloadBytes::make(table_->arena, data.data(), data.size()), &PayloadBytes::let_go};
}

// Bytes that came another way meanwhile stay; what only entities that are gone waited for is dropped.
void Payloads::arrive(Hash128 h, const std::shared_ptr<const PayloadBytes>& bytes, uint64_t step) {
    const bool waited = wake(h);
    Entry& e = table_->at(h);
    if (!e.refs) list(h, e);
    e.not_in_files = !bytes;
    if (e.bytes) return;
    if (!bytes) {
        if (e.ask) {
            if (e.near_ask && ask_near_peers) ask_near_peers(h);
            else if (ask_peers) ask_peers(h);
        }
        return;
    }
    if (!e.refs && !e.for_code && !waited) return;
    bytes->holders_.fetch_add(1, std::memory_order_relaxed);
    store(*table_, h, bytes.get(), step);
}

// Older versions are looked for in the files only once those turn out not to have h itself.
const PayloadBytes* Payloads::newest_held(Hash128 h, uint64_t step, bool ask, Hash128& version) {
    constexpr int kVersions = 64;
    version = h;
    if (const auto* d = ask ? fetch(h, step) : held(h, step)) return d;
    for (int k = 0; k < kVersions && (version = previous(version)); ++k)
        if (const auto* d = being_read(h) ? get(version) : held(version, step)) return d;
    version = {};
    return nullptr;
}

void Payloads::pin(Hash128 h, bool on) {
    if (Entry* e = find(h)) e->pinned = on;
}

uint32_t Payloads::refs(Hash128 h) const {
    const Entry* e = find(h);
    return e ? e->refs : 0;
}

uint64_t Payloads::born(Hash128 h) const {
    const Entry* e = find(h);
    return e ? e->born : 0;
}

Hash128 Payloads::previous(Hash128 h) const {
    const Entry* e = find(h);
    return e ? e->previous : Hash128{};
}

// References to a payload not held yet are counted too, so it is kept once it arrives.
void Payloads::ref(Hash128 h, int delta, uint64_t step, bool image) {
    if (!h) return;
    Entry& e = own_table().at(h);
    e.refs = uint32_t(int64_t(e.refs) + delta < 0 ? 0 : int64_t(e.refs) + delta);
    if (image) {
        e.image_refs = uint32_t(std::max<int64_t>(0, int64_t(e.image_refs) + delta));
        if (e.image_refs && !std::exchange(e.image_listed, true)) {
            e.image_ticket = ++image_ticket_;
            images_.emplace_back(h, e.image_ticket);
        }
    }
    e.touched = std::max(e.touched, step);
    if (!e.refs) list(h, e);
}

void Payloads::list(Hash128 h, Entry& e) {
    if (!std::exchange(e.listed, true)) unreferenced_.emplace_back(h, e.touched);
}

void Payloads::image_scene(const void* scene, bool whole) {
    image_scenes_.insert(scene);
    if (whole) whole_image_scenes_.insert(scene);
    else whole_image_scenes_.erase(scene);
}

void Payloads::remove_image_scene(const void* scene) {
    near_images(scene, {}, false, 0);
    image_scenes_.erase(scene);
    whole_image_scenes_.erase(scene);
}

void Payloads::near_images(const void* scene, std::span<const std::pair<Id, Hash128>> images, bool allow, uint64_t step) {
    for (auto it = near_images_.begin(); it != near_images_.end();) {
        const Hash128 h = it->first;
        const bool still = !has(h) && std::any_of(images.begin(), images.end(), [&](const auto& p) { return p.second == h; });
        if (!still) it->second.erase(scene);
        if (!it->second.empty()) { ++it; continue; }
        if (Entry* e = find(h); e && e->near_ask) e->ask = e->near_ask = false;
        if (cancel_near_peers) cancel_near_peers(h);
        it = near_images_.erase(it);
    }
    if (!allow) return;
    for (const auto& [id, h] : images) {
        if (has(h)) continue;
        const auto existing = near_images_.find(h);
        if (existing != near_images_.end()) { existing->second.insert(scene); continue; }
        if (near_images_.size() >= 8) break;
        near_images_[h].insert(scene);
        const For for_entity(*this, id, true);
        fetch(h, step);
    }
}

size_t Payloads::sweep(uint64_t step, uint64_t grace) {
    if (std::getenv("DV_TRACE_PHOTO")) std::fprintf(stderr, "TRACE SWEEP dev=%u step=%llu grace=%llu scenes=%zu whole=%zu images=%zu enabled=%d\n", tracked_ ? unsigned(tracked_->device()) : 0u, (unsigned long long)step, (unsigned long long)grace, image_scenes_.size(), whole_image_scenes_.size(), images_.size(), bool(may_discard_image));
    if (step < grace) return 0;
    due_ = step - grace;
    if (may_discard_image && !image_scenes_.empty() && whole_image_scenes_.empty() && table_) {
        const size_t count = std::min<size_t>(images_.size(), 256);
        for (size_t i = 0; i < count; ++i) {
            const auto [h, ticket] = images_.front();
            images_.pop_front();
            Entry* e = table_->find(h);
            if (!e || e->image_ticket != ticket) continue;
            e->image_listed = false;
            if (!e->image_refs) continue;
            e->image_listed = true;
            images_.emplace_back(h, ticket);
            const bool allowed = may_discard_image(h);
            if (std::getenv("DV_TRACE_PHOTO")) std::fprintf(stderr, "TRACE ENTRY dev=%u step=%llu hash=%llu/%llu bytes=%d pinned=%d refs=%u images=%u touched=%llu born=%llu due=%llu allowed=%d\n", tracked_ ? unsigned(tracked_->device()) : 0u, (unsigned long long)step, (unsigned long long)h.hi, (unsigned long long)h.lo, bool(e->bytes), e->pinned, e->refs, e->image_refs, (unsigned long long)e->touched, (unsigned long long)e->born, (unsigned long long)due_, allowed);
            if (e->bytes && !e->pinned && e->refs == e->image_refs && e->touched <= due_ && e->born <= due_ && allowed) {
                const std::vector<Hash128> named = render::named_payloads(*e->bytes);
                table_->release_bytes(*e);
                for (Hash128 n : named) ref(n, -1, step);
            }
        }
    }
    to_visit_ = unreferenced_.size();
    // While something is left of the sweep before, each step frees its amount already.
    return behind_ ? 0 : free_due();
}

// Oldest first and a fixed amount a step, more only once it stays behind, so what waits never grows without end.
size_t Payloads::free_due() {
    if (!table_) return 0;
    auto is_due = [&] { return to_visit_ && unreferenced_.front().second <= due_; };
    size_t freed = 0, left = table_->release(table_->arena ? kFreeBytes * (1 + behind_ / kBehindSteps) : SIZE_MAX);
    for (; left && is_due(); --to_visit_) {
        const Hash128 h = unreferenced_.front().first;
        unreferenced_.pop_front();
        Entry& e = *table_->find(h);
        e.listed = false;
        left -= std::min(left, kFreeCharge);
        if (e.refs) continue;
        if (e.pinned || e.touched > due_) {
            list(h, e);
            continue;
        }
        const std::vector<Hash128> named = e.bytes && !agents_ ? render::named_payloads(*e.bytes) : std::vector<Hash128>();
        table_->erase(h, e);
        for (Hash128 n : named) ref(n, -1, due_);
        left = table_->release(left);
        ++freed;
    }
    behind_ = table_->dropped || is_due() ? behind_ + 1 : 0;
    return freed;
}

namespace {

// Calls f(id, type) for every component there is.
template <class F> void each_component(Store& s, F&& f) {
    for (uint32_t ti = 1; ti < s.tables.n; ++ti)
        for (uint32_t r = 0; r < s.tables[ti].rows; ++r)
            for (uint32_t c = 0; c < s.tables[ti].ntypes; ++c) f(s.tables[ti].ids[r], s.tables[ti].types[c]);
    for (size_t pi = 0; pi < s.pools.n; ++pi)
        for (uint32_t i = 0; i < s.pools[pi].count; ++i) f(s.pools[pi].owner[i], s.pools[pi].type);
}

} // namespace

// A board's go with its arena.
Payloads::~Payloads() {
    if (tracked_) tracked_->remove_system("dv.payloads");
    if (table_ && !table_->arena) Table::end(table_);
}

void Payloads::track(World& w) {
    if (w.deferred()) {
        agents_ = &w;
        return;
    }
    if (tracked_) tracked_->remove_system("dv.payloads");
    tracked_ = &w;
    Store& s = w.store();
    if (!table_) s.arena->payloads = table_ = Table::make(s.arena);
    held_.clear();
    images_.clear();
    table_->core.each([](Table::Bucket& b) { b.item().second.refs = b.item().second.image_refs = 0; b.item().second.image_listed = false; });
    each_component(s, [&](Id id, TypeId t) { refresh(s, id, t, w.step_number()); });
    table_->core.each([&](Table::Bucket& b) {
        if (auto& [h, e] = b.item(); !e.refs) list(h, e);
    });
    library_system(w, "dv.payloads", [this](World& wd) {
        observe(wd, wd.step_changes(), wd.step_ops());
        if (loader) loader->step();
        reached_.clear();
        std::swap(reached_, woken_);
    });
}

void Payloads::load_pushed() {
    Store& s = tracked_->store();
    each_component(s, [&](Id id, TypeId t) {
        if (!names_payloads(s, t)) return;
        For look(*this, id);
        for_each_payload(s.type(t), s.get(id, t), [&](Hash128 h, Delivery d) {
            if (d == Delivery::Pushed) held(h, tracked_->step_number());
        });
    });
}

bool Payloads::names_payloads(const Store& s, TypeId t) {
    if (has_hash_fields_.size() < s.type_count()) {
        size_t from = has_hash_fields_.size();
        has_hash_fields_.resize(s.type_count(), 0);
        for (size_t k = from; k < s.type_count(); ++k)
            has_hash_fields_[k] = dv::names_payloads(s.type(TypeId(k)));
    }
    return t < has_hash_fields_.size() && has_hash_fields_[t];
}

// Allocates nothing when the entity's references of type t did not change.
void Payloads::refresh(Store& s, Id id, TypeId t, uint64_t step) {
    if (!names_payloads(s, t)) return;
    const bool image = t == s.find_type(Reflect<image::Image>::name);
    constexpr size_t kInline = 16;
    Hash128 inline_now[kInline];
    std::vector<Hash128> many;
    size_t n = 0;
    for_each_hash(s, id, t, [&](Hash128 h) {
        if (n < kInline) inline_now[n] = h;
        else {
            if (many.empty()) many.assign(inline_now, inline_now + kInline);
            many.push_back(h);
        }
        ++n;
    });
    const Hash128* now = many.empty() ? inline_now : many.data();
    auto* found = held_.find(id.v);
    if (!found) {
        if (!n) return;
        found = held_.try_emplace(id.v).first;
    } else {
        size_t k = 0;
        bool same = true;
        for (const auto& [ht, h] : *found)
            if (ht == t) same = same && k < n && now[k++] == h;
        if (same && k == n) return;
    }
    // Only other tables change below, so this stays in place.
    auto& held = *found;
    size_t k = 0;
    for (const auto& [ht, h] : held)
        if (ht == t && k < n) {
            if (h != now[k]) table_->at(now[k]).previous = h;
            ++k;
        }
    for (auto e = held.begin(); e != held.end();) {
        if (e->first == t) {
            ref(e->second, -1, step, image);
            e = held.erase(e);
        } else {
            ++e;
        }
    }
    for (size_t k = 0; k < n; ++k) {
        ref(now[k], +1, step, image);
        held.emplace_back(t, now[k]);
    }
    if (held.empty()) held_.erase(id.v);
}

void Payloads::observe(World& w, std::span<const Change> changes, std::span<const LoggedOp> ops) {
    Store& s = w.store();
    uint64_t step = w.step_number();
    for (const LoggedOp& lo : ops) {
        const StructOp& op = lo.op;
        if (op.op == Op::Destroy) {
            auto* held = held_.find(op.id.v);
            if (!held) continue;
            for (auto& [t, h] : *held) ref(h, -1, step, t == s.find_type(Reflect<image::Image>::name));
            held_.erase(op.id.v);
        } else if (op.op == Op::Create && op.type < s.tables.n) {
            for (uint32_t i = 0; i < s.tables[op.type].ntypes; ++i) refresh(s, op.id, s.tables[op.type].types[i], step);
        } else if (op.op == Op::Add || op.op == Op::Remove) {
            refresh(s, op.id, op.type, step);
        }
    }
    for (const Change& c : changes) refresh(s, c.id, c.type, step);
    settle();
}

// Each table's resize moves on a little every step, so none waits for its next change to finish.
void Payloads::settle() {
    table_->core.settle(Table::Buckets{*table_}, kSettleBuckets);
    held_.settle(kSettleBuckets);
    free_due();
}

} // namespace dv
