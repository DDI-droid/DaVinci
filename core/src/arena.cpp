#include "davinci/arena.hpp"

#include <sched.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <new>

#if defined(__linux__)
#include <fcntl.h>
#endif

namespace dv {

struct Arena::Block {
    size_t prev_size;
    size_t size_flags;
    Block* next_free;
    Block* prev_free;

    size_t size() const { return size_flags & ~size_t(15); }
    bool is_free() const { return size_flags & 1; }
    void set(size_t s, bool f) { size_flags = s | (f ? 1 : 0); }
    Block* next() { return reinterpret_cast<Block*>(reinterpret_cast<char*>(this) + size()); }
    Block* prev() { return prev_size ? reinterpret_cast<Block*>(reinterpret_cast<char*>(this) - prev_size) : nullptr; }
    void* payload() { return reinterpret_cast<char*>(this) + 16; }
    Gone& gone() { return *reinterpret_cast<Gone*>(this + 1); }
    // The whole pages behind the header of a free block of kReleaseMin or more.
    Gone pages() { return {align_up(uintptr_t(this + 1) + sizeof(Gone), page_bytes()), uintptr_t(next()) & ~(page_bytes() - 1)}; }
    static Block* of(const void* p) { return reinterpret_cast<Block*>(const_cast<char*>(static_cast<const char*>(p)) - 16); }
};

static int msb(size_t x) { return 63 - __builtin_clzll(x); }

static size_t page_size() {
    static size_t p = size_t(sysconf(_SC_PAGESIZE));
    return p;
}

size_t Arena::page_bytes() { return page_size(); }

static void cpu_pause() {
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    asm volatile("yield");
#endif
}

#if defined(MAP_NORESERVE)
static constexpr int kNoReserve = MAP_NORESERVE;
#else
static constexpr int kNoReserve = 0;
#endif

// Huge pages cut TLB misses on random access across a large world; the kernel ignores the hint where it cannot.
static void prefer_huge_pages(void* p, size_t n) {
#if defined(__linux__) && defined(MADV_HUGEPAGE)
    if (getenv("DV_NO_HUGEPAGES")) return;
    madvise(p, n, MADV_HUGEPAGE);
#else
    (void)p;
    (void)n;
#endif
}

Arena* Arena::create_private(size_t reserve) {
    reserve = align_up(reserve, page_size());
    void* p = MAP_FAILED;
    for (;;) {
        p = mmap(nullptr, reserve, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | kNoReserve, -1, 0);
        if (p != MAP_FAILED || reserve < (size_t(128) << 20)) break;
        reserve = align_up(reserve / 2, page_size());
    }
    DV_CHECK(p != MAP_FAILED, "arena: cannot reserve address space (%s)", strerror(errno));
    prefer_huge_pages(p, reserve);
    auto* a = new (p) Arena();
    a->base_ = uintptr_t(p);
    a->init(reserve, false);
    return a;
}

#if defined(__linux__)
Arena* Arena::create_shared(size_t reserve, void* fixed_addr, int* out_fd) {
    reserve = align_up(reserve, page_size());
    int fd = memfd_create("davinci-world", MFD_CLOEXEC);
    DV_CHECK(fd >= 0, "arena: memfd_create failed (%s)", strerror(errno));
    DV_CHECK(ftruncate(fd, off_t(reserve)) == 0, "arena: ftruncate failed (%s)", strerror(errno));
    void* p = mmap(fixed_addr, reserve, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED_NOREPLACE | kNoReserve, fd, 0);
    DV_CHECK(p != MAP_FAILED && p == fixed_addr, "arena: cannot map shared world at %p, %zu bytes (%s); the address width may be too small",
             fixed_addr, reserve, strerror(errno));
    prefer_huge_pages(p, reserve);
    auto* a = new (p) Arena();
    a->base_ = uintptr_t(p);
    a->init(reserve, true);
    *out_fd = fd;
    return a;
}

Arena* Arena::attach(int fd, void* fixed_addr, size_t reserve) {
    void* p = mmap(fixed_addr, reserve, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED_NOREPLACE | kNoReserve, fd, 0);
    DV_CHECK(p != MAP_FAILED && p == fixed_addr, "arena: cannot attach shared world at %p (%s)", fixed_addr, strerror(errno));
    auto* a = static_cast<Arena*>(p);
    DV_CHECK(a->magic_ == kMagic && a->reserve_ == reserve && a->base_ == uintptr_t(p), "arena: attached memory is not a world");
    return a;
}
#endif

void Arena::destroy(Arena* a) {
    if (a) munmap(reinterpret_cast<void*>(a->base_), a->reserve_);
}

void Arena::init(size_t reserve, bool shared) {
    magic_ = kMagic;
    reserve_ = reserve;
    shared_ = shared ? 1 : 0;
    asks_huge_ = shared;
    heap_begin_ = align_up(base_ + sizeof(Arena), 64);
    range_low_ = (base_ + reserve) & ~((uintptr_t(1) << kRangeMinLog2) - 1);
    sentinel_ = reinterpret_cast<Block*>(heap_begin_);
    sentinel_->prev_size = 0;
    sentinel_->size_flags = 0;
}

void Arena::lock() {
    for (uint32_t spins = 0;; ++spins) {
        uint32_t expected = 0;
        if (lock_.compare_exchange_weak(expected, 1, std::memory_order_acquire, std::memory_order_relaxed)) return;
        if (spins < 64) cpu_pause();
        else sched_yield();
    }
}

void Arena::unlock() { lock_.store(0, std::memory_order_release); }

void Arena::map_insert(size_t size, int& fl, int& sl) {
    if (size < kSmall) {
        fl = 0;
        sl = int(size / (kSmall / kSLCount));
    } else {
        int m = msb(size);
        sl = int(size >> (m - kSLLog2)) ^ kSLCount;
        fl = m - kFLShift + 1;
    }
}

void Arena::insert(Block* b, Gone gone) {
    if (b->size() >= kReleaseMin) {
        gone.from = std::max(gone.from, b->pages().from);
        b->gone() = gone.from < gone.to ? gone : Gone{};
    }
    int fl, sl;
    map_insert(b->size(), fl, sl);
    Block* h = heads_[fl][sl];
    b->next_free = h;
    b->prev_free = nullptr;
    if (h) h->prev_free = b;
    heads_[fl][sl] = b;
    fl_bitmap_ |= uint64_t(1) << fl;
    sl_bitmap_[fl] |= uint32_t(1) << sl;
}

Arena::Gone Arena::remove(Block* b) {
    int fl, sl;
    map_insert(b->size(), fl, sl);
    if (b->prev_free) {
        b->prev_free->next_free = b->next_free;
    } else {
        heads_[fl][sl] = b->next_free;
        if (!b->next_free) {
            sl_bitmap_[fl] &= ~(uint32_t(1) << sl);
            if (!sl_bitmap_[fl]) fl_bitmap_ &= ~(uint64_t(1) << fl);
        }
    }
    if (b->next_free) b->next_free->prev_free = b->prev_free;
    return b->size() >= kReleaseMin ? b->gone() : Gone{};
}

Arena::Block* Arena::find_free(size_t need) {
    size_t s = need;
    if (s >= kSmall) s += (size_t(1) << (msb(s) - kSLLog2)) - 1;
    int fl, sl;
    map_insert(s, fl, sl);
    if (fl >= kFLCount) return nullptr;
    uint32_t slm = sl_bitmap_[fl] & (~uint32_t(0) << sl);
    if (!slm) {
        uint64_t flm = fl + 1 < 64 ? fl_bitmap_ & (~uint64_t(0) << (fl + 1)) : 0;
        if (!flm) return nullptr;
        fl = __builtin_ctzll(flm);
        slm = sl_bitmap_[fl];
    }
    sl = __builtin_ctz(slm);
    return heads_[fl][sl];
}

Arena::Block* Arena::grow(size_t need) {
    Block* s = sentinel_;
    Block* last = s->prev();
    if (last && last->is_free()) {
        remove(last);
        if (last->size() >= need) {
            last->set(last->size(), false);
            return last;
        }
        DV_CHECK(uintptr_t(last) + need + 16 <= range_low_, "arena: out of reserved memory (%zu bytes)", reserve_);
        last->set(need, false);
    } else {
        DV_CHECK(uintptr_t(s) + need + 16 <= range_low_, "arena: out of reserved memory (%zu bytes)", reserve_);
        last = s;
        last->set(need, false);
    }
    Block* ns = last->next();
    ns->prev_size = need;
    ns->size_flags = 0;
    sentinel_ = ns;
    return last;
}

void Arena::split(Block* b, size_t need, Gone gone) {
    size_t total = b->size();
    if (total - need < kMinBlock) return;
    b->set(need, b->is_free());
    Block* r = b->next();
    r->prev_size = need;
    r->set(total - need, true);
    r->next()->prev_size = r->size();
    insert(r, gone);
}

void* Arena::alloc(size_t size, size_t align) {
    lock();
    void* p = alloc_locked(size, align);
    unlock();
    return p;
}

void* Arena::alloc_locked(size_t size, size_t align) {
    DV_CHECK(align && (align & (align - 1)) == 0 && align <= kMaxAlign, "arena: bad alignment %zu", align);
    size_t need = align_up(size ? size : 1, kAlign) + kHeader;
    if (need < kMinBlock) need = kMinBlock;
    if (align <= kAlign) {
        Block* b = find_free(need);
        Gone gone;
        if (b) gone = remove(b);
        else b = grow(need);
        b->set(b->size(), false);
        split(b, need, gone);
        used_ += b->size();
        return b->payload();
    }
    size_t req = need + align + kMinBlock;
    Block* b = find_free(req);
    Gone gone;
    if (b) gone = remove(b);
    else b = grow(req);
    b->set(b->size(), false);
    uintptr_t pay = uintptr_t(b->payload());
    uintptr_t al = align_up(pay, align);
    if (al != pay && al - pay < kMinBlock) al = align_up(pay + kMinBlock, align);
    size_t gap = al - pay;
    if (gap) {
        size_t total = b->size();
        auto* nb = reinterpret_cast<Block*>(reinterpret_cast<char*>(b) + gap);
        b->set(gap, true);
        nb->prev_size = gap;
        nb->set(total - gap, false);
        nb->next()->prev_size = nb->size();
        insert(b, {});
        b = nb;
    }
    split(b, need, gone);
    used_ += b->size();
    return b->payload();
}

void Arena::free(void* p) {
    if (!p) return;
    lock();
    free_locked(p);
    unlock();
}

void Arena::free_locked(void* p) {
    Block* b = Block::of(p);
    DV_CHECK(owns(p) && !b->is_free(), "arena: bad or double free %p", p);
    used_ -= b->size();
    Gone gone;
    Block* n = b->next();
    if (n != sentinel_ && n->is_free()) {
        gone = remove(n);
        b->set(b->size() + n->size(), false);
    }
    Block* pv = b->prev();
    if (pv && pv->is_free()) {
        if (const Gone below = remove(pv); below.size() > gone.size()) gone = below;
        pv->set(pv->size() + b->size(), false);
        b = pv;
    }
    b->set(b->size(), true);
    Block* nx = b->next();
    if (nx == sentinel_) {
        uintptr_t old_end = uintptr_t(nx) + 16;
        b->size_flags = 0;
        sentinel_ = b;
        if (old_end - uintptr_t(b) >= kReleaseMin) release(uintptr_t(b) + 16, old_end);
        return;
    }
    nx->prev_size = b->size();
    insert(b, give_back(b, gone));
}

// Gives the rest of a free block back once kReleaseMin of it may have been written, so no small free pays for a large hole.
Arena::Gone Arena::give_back(Block* b, Gone gone) {
    if (b->size() - gone.size() < kReleaseMin) return gone;
    const Gone all = b->pages();
    if (!gone.size()) gone.from = gone.to = all.to;
    release(all.from, gone.from);
    release(gone.to, all.to);
    return all;
}

// Whole pages replaced by fresh zero pages: madvise on Linux, a new private mapping elsewhere.
bool Arena::fresh(uintptr_t from, uintptr_t to) {
#if defined(__linux__)
    return madvise(reinterpret_cast<void*>(from), to - from, shared_ ? MADV_REMOVE : MADV_DONTNEED) == 0;
#else
    return mmap(reinterpret_cast<void*>(from), to - from, PROT_READ | PROT_WRITE, MAP_FIXED | MAP_PRIVATE | MAP_ANONYMOUS | kNoReserve, -1, 0) !=
           MAP_FAILED;
#endif
}

// Memory going back to the heap or the free ranges gets fresh pages, so whoever takes it next needs no recommit.
void Arena::release(uintptr_t from, uintptr_t to) {
    from = align_up(from, page_size());
    to &= ~(page_size() - 1);
    if (to > from) fresh(from, to);
}

// The whole pages inside [p, p + n), as [from, to); false when there are none.
static bool inner_pages(const void* p, size_t n, uintptr_t& from, uintptr_t& to) {
    from = align_up(uintptr_t(p), page_size());
    to = (uintptr_t(p) + n) & ~(page_size() - 1);
    return to > from;
}

void Arena::decommit(void* p, size_t n) {
    uintptr_t from, to;
    if (!inner_pages(p, n, from, to)) return;
    given_back_ += to - from;
#if defined(__APPLE__)
    madvise(reinterpret_cast<void*>(from), to - from, MADV_FREE_REUSABLE);
#else
    fresh(from, to);
#endif
}

void Arena::recommit(void* p, size_t n) {
    uintptr_t from, to;
    if (!inner_pages(p, n, from, to)) return;
    counted_in_ += to - from;
#if defined(__APPLE__)
    madvise(reinterpret_cast<void*>(from), to - from, MADV_FREE_REUSE);
#endif
}

void Arena::discard(void* p, size_t n) {
    uintptr_t from, to;
    if (!inner_pages(p, n, from, to)) return;
    given_back_ += to - from;
    fresh(from, to);
}

void Arena::no_huge_pages(void* p, size_t n) {
#if defined(__linux__) && defined(MADV_NOHUGEPAGE)
    madvise(p, n, MADV_NOHUGEPAGE);
#else
    (void)p;
    (void)n;
#endif
}

void Arena::ask_huge_pages([[maybe_unused]] void* p, [[maybe_unused]] size_t n) {
#if defined(__linux__)
    // MADV_COLLAPSE, from Linux 6.1 on; the C library DaVinci is built with doesn't name it.
    constexpr int kCollapse = 25;
    for (auto *at = static_cast<volatile std::byte*>(p), *end = at + n; asks_huge_ && at < end; at += kHuge) {
        // The kernel wants one page to be there.
        *at = *at;
        asks_huge_ = madvise(const_cast<std::byte*>(at), kHuge, kCollapse) == 0;
    }
#endif
}

void Arena::zero(void* p, size_t n) {
    uintptr_t a = uintptr_t(p), e = a + n, from = align_up(a, page_size()), to = e & ~(page_size() - 1);
    if (to <= from) {
        std::memset(p, 0, n);
        return;
    }
    std::memset(p, 0, from - a);
    if (!fresh(from, to)) std::memset(reinterpret_cast<void*>(from), 0, to - from);
    std::memset(reinterpret_cast<void*>(to), 0, e - to);
}

void* Arena::realloc(void* p, size_t size, size_t align) {
    if (!p) return alloc(size, align);
    lock();
    Block* b = Block::of(p);
    size_t need = align_up(size ? size : 1, kAlign) + kHeader;
    if (need < kMinBlock) need = kMinBlock;
    if ((uintptr_t(p) & (align - 1)) == 0) {
        if (b->size() >= need) {
            unlock();
            return p;
        }
        Block* n = b->next();
        if (n == sentinel_) {
            DV_CHECK(uintptr_t(b) + need + 16 <= range_low_, "arena: out of reserved memory (%zu bytes)", reserve_);
            used_ += need - b->size();
            b->set(need, false);
            Block* ns = b->next();
            ns->prev_size = need;
            ns->size_flags = 0;
            sentinel_ = ns;
            unlock();
            return p;
        }
        if (n->is_free() && b->size() + n->size() >= need) {
            const Gone gone = remove(n);
            used_ -= b->size();
            b->set(b->size() + n->size(), false);
            b->next()->prev_size = b->size();
            split(b, need, gone);
            used_ += b->size();
            unlock();
            return p;
        }
    }
    void* q = alloc_locked(size, align);
    std::memcpy(q, p, std::min(b->size() - kHeader, size));
    free_locked(p);
    unlock();
    return q;
}

size_t Arena::usable_size(const void* p) { return Block::of(p)->size() - kHeader; }

size_t Arena::range_size(size_t bytes) {
    size_t s = size_t(1) << kRangeMinLog2;
    while (s < bytes) s *= 2;
    return s;
}

// Ranges stay in the top half of the reserve and an eighth of it clear of the heap, which always has room to grow.
void* Arena::reserve_range(size_t bytes) {
    size_t size = range_size(bytes);
    int c = msb(size) - kRangeMinLog2;
    if (c >= kRangeClasses) return nullptr;
    lock();
    uintptr_t p = 0;
    if (auto* link = reinterpret_cast<RangeLink*>(free_ranges_[c])) {
        free_ranges_[c] = link->next;
        p = link->at;
        free_locked(link);
    } else {
        uintptr_t floor = std::max(uintptr_t(sentinel_) + 16 + reserve_ / 8, base_ + reserve_ / 2);
        if (range_low_ < floor + size) {
            unlock();
            return nullptr;
        }
        range_low_ -= size;
        p = range_low_;
    }
    ranges_ += size;
    unlock();
    return reinterpret_cast<void*>(p);
}

// A free range is listed from the heap, never from its own pages, so listing it commits none of them again.
void Arena::release_range(void* p, size_t bytes, bool pages_gone) {
    size_t size = range_size(bytes);
    int c = msb(size) - kRangeMinLog2;
    lock();
    if (!pages_gone) release(uintptr_t(p), uintptr_t(p) + size);
    auto* link = static_cast<RangeLink*>(alloc_locked(sizeof(RangeLink), kAlign));
    *link = RangeLink{free_ranges_[c], uintptr_t(p)};
    free_ranges_[c] = uintptr_t(link);
    ranges_ -= size;
    unlock();
}

size_t Arena::heap_size() const { return uintptr_t(sentinel_) + 16 - heap_begin_; }

size_t Arena::left() const {
    const uintptr_t end = uintptr_t(sentinel_) + 2 * kHeader + kAlign;
    return end < range_low_ ? range_low_ - end : 0;
}

bool Arena::check() const {
    auto* self = const_cast<Arena*>(this);
    size_t used = 0, prev = 0;
    bool prev_free = false;
    auto* b = reinterpret_cast<Block*>(heap_begin_);
    while (b != sentinel_) {
        if (b->prev_size != prev) return false;
        if (b->size() < kMinBlock || (b->size() & 15)) return false;
        if (b->is_free()) {
            if (prev_free) return false;
            if (b->size() >= kReleaseMin && b->gone().size() && (b->gone().from < b->pages().from || b->gone().to > b->pages().to)) return false;
            int fl, sl;
            map_insert(b->size(), fl, sl);
            bool found = false;
            for (Block* f = self->heads_[fl][sl]; f; f = f->next_free) found |= f == b;
            if (!found) return false;
        } else {
            used += b->size();
        }
        prev_free = b->is_free();
        prev = b->size();
        b = b->next();
        if (uintptr_t(b) > uintptr_t(sentinel_)) return false;
    }
    if (sentinel_->prev_size != prev) return false;
    for (int fl = 0; fl < kFLCount; ++fl)
        for (int sl = 0; sl < kSLCount; ++sl) {
            bool bit = (sl_bitmap_[fl] >> sl) & 1;
            if (bit != (heads_[fl][sl] != nullptr)) return false;
            for (Block* f = heads_[fl][sl]; f; f = f->next_free) {
                if (!f->is_free()) return false;
                int a, c;
                map_insert(f->size(), a, c);
                if (a != fl || c != sl) return false;
            }
        }
    return used == used_;
}

} // namespace dv
