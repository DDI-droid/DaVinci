#include "agent/shared_world.hpp"

#include <unistd.h>

#include <bit>
#include <cinttypes>
#include <cstdio>
#include <cstring>

namespace dv::agent {

namespace {

// The main thread's stack, from the kernel's own map of this process.
uintptr_t stack_end() {
    FILE* f = std::fopen("/proc/self/maps", "r");
    if (!f) return 0;
    char line[512];
    uintptr_t end = 0;
    while (std::fgets(line, sizeof(line), f)) {
        if (!std::strstr(line, "[stack]")) continue;
        uintptr_t lo = 0, hi = 0;
        if (std::sscanf(line, "%" SCNxPTR "-%" SCNxPTR, &lo, &hi) == 2) end = hi;
        break;
    }
    std::fclose(f);
    return end;
}

} // namespace

uintptr_t user_address_end() {
    uintptr_t s = stack_end();
    return s ? std::bit_ceil(s) : 0;
}

std::string check_place(const WorldPlace& p) {
    char buf[256];
    if (p.address % WorldPlace::kAlign) {
        std::snprintf(buf, sizeof(buf), "world address %#" PRIxPTR " is not 2 MB aligned", p.address);
        return buf;
    }
    uintptr_t end = user_address_end();
    if (!end) return "cannot read this process's address map";
    if (p.reserve > end || p.address > end - p.reserve) {
        std::snprintf(buf, sizeof(buf), "world at %#" PRIxPTR " + %zu GB passes the %d-bit user address range (ends %#" PRIxPTR ")", p.address,
                      p.reserve >> 30, std::countr_zero(end), end);
        return buf;
    }
    return {};
}

SharedWorld::SharedWorld(Arena* a, int fd, const WorldPlace& p) : arena_(a), fd_(fd), place_(p) {
    world_ = std::make_unique<World>(static_cast<Store*>(a->root));
}

SharedWorld::~SharedWorld() {
    world_.reset();
    Arena::destroy(arena_);
    close(fd_);
}

std::unique_ptr<SharedWorld> SharedWorld::create(uint16_t device, const WorldPlace& p, std::string* error) {
    if (std::string why = check_place(p); !why.empty()) {
        if (error) *error = why;
        return nullptr;
    }
    int fd = -1;
    Arena* a = Arena::create_shared(p.reserve, reinterpret_cast<void*>(p.address), &fd);
    a->root = Store::create(a, device);
    return std::unique_ptr<SharedWorld>(new SharedWorld(a, fd, p));
}

std::unique_ptr<SharedWorld> SharedWorld::map(int fd, const WorldPlace& p, std::string* error) {
    if (std::string why = check_place(p); !why.empty()) {
        if (error) *error = why;
        return nullptr;
    }
    Arena* a = Arena::attach(fd, reinterpret_cast<void*>(p.address), p.reserve);
    return std::unique_ptr<SharedWorld>(new SharedWorld(a, fd, p));
}

} // namespace dv::agent
