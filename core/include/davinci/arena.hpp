#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>

#include "davinci/base.hpp"

namespace dv {

// One region holding a board's world, allocator state included, so another process can map it at the same address.
class Arena {
public:
    static constexpr size_t kAlign = 16;
    static constexpr size_t kMaxAlign = size_t(64) << 10;
    static constexpr uint64_t kMagic = 0x4441564E41524E41ull;
    // Memory goes back in huge pages where it can, so none is split.
    static constexpr int kHugeLog2 = 21;
    static constexpr size_t kHuge = size_t(1) << kHugeLog2;

    static Arena* create_private(size_t reserve);
#if defined(__linux__)
    static Arena* create_shared(size_t reserve, void* fixed_addr, int* out_fd);
    static Arena* attach(int fd, void* fixed_addr, size_t reserve);
#endif
    static void destroy(Arena* a);

    void* alloc(size_t size, size_t align = kAlign);
    void free(void* p);
    void* realloc(void* p, size_t size, size_t align = kAlign);
    static size_t usable_size(const void* p);
    // Zeroes [p, p + n), dropping whole pages instead of writing them where the OS refills them with zeros.
    void zero(void* p, size_t n);
    // Gives the whole pages of [p, p + n) back to the system; the address stays and reads as zeros or its old bytes.
    void decommit(void* p, size_t n);
    // Before decommitted pages are written again, so Apple counts them in the footprint once more.
    void recommit(void* p, size_t n);
    // Gives the whole pages of [p, p + n) back for good: they read as zeros and need no recommit.
    void discard(void* p, size_t n);
    // Pages written sparsely stay small, so a few writes never commit a whole huge page.
    void no_huge_pages(void* p, size_t n);
    // Shared memory has huge pages only where they are asked for, best before anything is written there; small ones serve where the kernel gives none.
    void ask_huge_pages(void* p, size_t n);
    // Whether there is anything to ask: in shared memory, until the kernel refuses.
    bool asks_huge_pages() const { return asks_huge_; }
    static size_t page_bytes();
    // Bytes given back through decommit and discard, and counted in again through recommit, since the arena began.
    size_t given_back() const { return given_back_; }
    size_t counted_in() const { return counted_in_; }

    // Address for an array that grows in place, its pages committed when first written; null when none is left.
    void* reserve_range(size_t bytes);
    // A range's address goes back for reuse; its pages go back too unless the caller already gave them back.
    static constexpr bool kPagesGone = true;
    void release_range(void* p, size_t bytes, bool pages_gone = false);
    // The size a range asked for with `bytes` really has: a power of two, at least one huge page.
    static size_t range_size(size_t bytes);
    size_t range_bytes() const { return ranges_; }
    bool in_ranges(const void* p) const { return uintptr_t(p) >= range_low_ && owns(p); }

    template <class T> T* make() { return new (alloc(sizeof(T), alignof(T) < kAlign ? kAlign : alignof(T))) T(); }

    size_t used() const { return used_; }
    size_t heap_size() const;
    // The largest block the heap can still grow by.
    size_t left() const;
    size_t reserved() const { return reserve_; }
    bool owns(const void* p) const { auto u = uintptr_t(p); return u >= base_ && u < base_ + reserve_; }
    bool check() const;

    void* root = nullptr;
    // The payloads of the board whose world this is, where both of its processes find them.
    void* payloads = nullptr;

    struct Block;

private:
    static constexpr int kSLLog2 = 5;
    static constexpr int kSLCount = 1 << kSLLog2;
    static constexpr int kFLShift = kSLLog2 + 4;
    static constexpr int kFLCount = 48 - kFLShift + 2;
    static constexpr size_t kSmall = size_t(1) << kFLShift;
    static constexpr size_t kHeader = 16;
    static constexpr size_t kMinBlock = 32;
    static constexpr size_t kReleaseMin = kHuge;
    // Whole pages that went back to the system and were not written since.
    struct Gone {
        uintptr_t from = 0, to = 0;
        size_t size() const { return to - from; }
    };
    static constexpr int kRangeMinLog2 = kHugeLog2;
    static constexpr int kRangeClasses = 48 - kRangeMinLog2;

    void init(size_t reserve, bool shared);
    void lock();
    void unlock();
    void* alloc_locked(size_t size, size_t align);
    void free_locked(void* p);
    Block* find_free(size_t need);
    Block* grow(size_t need);
    // A free block of kReleaseMin or more keeps which of its pages are gone.
    void insert(Block* b, Gone gone);
    Gone remove(Block* b);
    void split(Block* b, size_t need, Gone gone);
    Gone give_back(Block* b, Gone gone);
    void release(uintptr_t from, uintptr_t to);
    bool fresh(uintptr_t from, uintptr_t to);
    static void map_insert(size_t size, int& fl, int& sl);

    uint64_t magic_ = 0;
    size_t reserve_ = 0;
    uintptr_t base_ = 0;
    uintptr_t heap_begin_ = 0;
    Block* sentinel_ = nullptr;
    size_t used_ = 0;
    // Ranges take address downward from here; the heap grows up to it.
    uintptr_t range_low_ = 0;
    size_t ranges_ = 0;
    struct RangeLink {
        uintptr_t next, at;
    };
    // Free ranges by size class, each listed by a RangeLink in the heap.
    uintptr_t free_ranges_[kRangeClasses] = {};
    size_t given_back_ = 0, counted_in_ = 0;
    std::atomic<uint32_t> lock_{0};
    uint32_t shared_ = 0;
    bool asks_huge_ = false;
    uint64_t fl_bitmap_ = 0;
    uint32_t sl_bitmap_[kFLCount] = {};
    Block* heads_[kFLCount][kSLCount] = {};
};

} // namespace dv
