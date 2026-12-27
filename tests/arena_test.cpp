#include <doctest/doctest.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstring>
#include <random>
#include <vector>

#include "davinci/arena.hpp"

using namespace dv;

namespace {

struct Live {
    uint8_t* p;
    size_t size;
    uint8_t tag;
};

bool intact(const Live& l) {
    for (size_t i = 0; i < l.size; ++i)
        if (l.p[i] != uint8_t(l.tag + i)) return false;
    return true;
}

void fill(Live& l) {
    for (size_t i = 0; i < l.size; ++i) l.p[i] = uint8_t(l.tag + i);
}

} // namespace

TEST_CASE("arena: random alloc, free and realloc keep contents and invariants") {
    Arena* a = Arena::create_private(size_t(4) << 30);
    std::mt19937_64 rng(7);
    std::vector<Live> live;
    for (int round = 0; round < 20000; ++round) {
        int op = int(rng() % 10);
        if (op < 5 || live.empty()) {
            size_t size = rng() % 4 == 0 ? rng() % 200000 : rng() % 700;
            size_t align = size_t(1) << (rng() % 8);
            if (align < 16) align = 16;
            auto* p = static_cast<uint8_t*>(a->alloc(size, align));
            REQUIRE(uintptr_t(p) % align == 0);
            live.push_back({p, size, uint8_t(rng())});
            fill(live.back());
        } else if (op < 8) {
            size_t i = rng() % live.size();
            REQUIRE(intact(live[i]));
            a->free(live[i].p);
            live[i] = live.back();
            live.pop_back();
        } else {
            size_t i = rng() % live.size();
            REQUIRE(intact(live[i]));
            size_t ns = rng() % 300000;
            auto* p = static_cast<uint8_t*>(a->realloc(live[i].p, ns));
            size_t keep = std::min(ns, live[i].size);
            for (size_t k = 0; k < keep; ++k) REQUIRE(p[k] == uint8_t(live[i].tag + k));
            live[i].p = p;
            live[i].size = ns;
            fill(live[i]);
        }
        if (round % 1000 == 0) REQUIRE(a->check());
    }
    for (auto& l : live) {
        REQUIRE(intact(l));
        a->free(l.p);
    }
    REQUIRE(a->check());
    CHECK(a->used() == 0);
    CHECK(a->heap_size() == 16);
    Arena::destroy(a);
}

TEST_CASE("arena: a freed block is reused before the heap grows") {
    Arena* a = Arena::create_private(size_t(1) << 30);
    void* x = a->alloc(1000);
    void* keep = a->alloc(64);
    size_t top = a->heap_size();
    a->free(x);
    void* y = a->alloc(900);
    CHECK(y == x);
    CHECK(a->heap_size() == top);
    a->free(y);
    a->free(keep);
    CHECK(a->check());
    Arena::destroy(a);
}

TEST_CASE("arena: what is freed beside a large hole goes back to the system once it adds up, not each time") {
    Arena* a = Arena::create_private(size_t(1) << 30);
    constexpr size_t kSmall = size_t(100) << 10, kLarge = size_t(3) << 20;
    auto* hole = static_cast<uint8_t*>(a->alloc(size_t(20) << 20));
    a->alloc(64);
    a->free(hole);
    auto written = [&](size_t size) {
        auto* p = static_cast<uint8_t*>(a->alloc(size));
        REQUIRE(p == hole);
        const bool was = p[size / 2] == 7;
        std::memset(p, 7, size);
        a->free(p);
        CHECK(a->check());
        return was;
    };
    CHECK_FALSE(written(kSmall));
    CHECK(written(kSmall));
    written(kLarge);
    CHECK_FALSE(written(kLarge));
    Arena::destroy(a);
}

#if defined(__linux__)
TEST_CASE("arena: shared memory is visible to another process at the same address") {
    int fd = -1;
    void* addr = reinterpret_cast<void*>(uintptr_t(0x7d0000000000));
    Arena* a = Arena::create_shared(size_t(1) << 30, addr, &fd);
    auto* shared = static_cast<uint64_t*>(a->alloc(sizeof(uint64_t) * 4));
    shared[0] = 41;
    a->root = shared;
    pid_t pid = fork();
    if (pid == 0) {
        // Drop the inherited mapping and attach from the descriptor, as the code process does.
        munmap(addr, size_t(1) << 30);
        Arena* b = Arena::attach(fd, addr, size_t(1) << 30);
        auto* s = static_cast<uint64_t*>(b->root);
        auto* extra = static_cast<uint64_t*>(b->alloc(64));
        extra[0] = 99;
        s[1] = s[0] + 1;
        s[2] = uint64_t(uintptr_t(extra));
        _exit(b->check() ? 0 : 3);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    REQUIRE(WIFEXITED(status));
    CHECK(WEXITSTATUS(status) == 0);
    CHECK(shared[1] == 42);
    auto* extra = reinterpret_cast<uint64_t*>(uintptr_t(shared[2]));
    CHECK(extra[0] == 99);
    CHECK(a->check());
    a->free(extra);
    a->free(shared);
    CHECK(a->used() == 0);
    Arena::destroy(a);
    close(fd);
}
#endif
