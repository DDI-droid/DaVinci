#include "agent/shared_world.hpp"

#include <sys/mman.h>
#include <unistd.h>

#include <bit>
#include <cinttypes>
#include <cstdio>
#include <cstring>

namespace dv::board_process {

namespace {

// Long enough for any line of /proc/self/maps that names [stack]; and for a reason a place cannot be used.
constexpr size_t kMapsLineChars = 512, kReasonChars = 256;

// The main thread's stack, from the kernel's own map of this process.
uintptr_t stack_end() {
    FILE* f = std::fopen("/proc/self/maps", "re");
    if (!f) return 0;
    char line[kMapsLineChars];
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

// Why something in this process already holds part of the range, as an empty reservation there finds; empty when nothing does.
std::string held(const WorldPlace& p) {
    void* at = reinterpret_cast<void*>(p.address);
    void* got = mmap(at, p.reserve, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
    if (got == at) {
        munmap(got, p.reserve);
        return {};
    }
    if (got != MAP_FAILED) munmap(got, p.reserve);
    char buf[kReasonChars];
    std::snprintf(buf, sizeof(buf), "something in the process already holds part of %#" PRIxPTR " + %zu GB", p.address, p.reserve >> 30);
    return buf;
}

} // namespace

uintptr_t user_address_end() {
    uintptr_t s = stack_end();
    return s ? std::bit_ceil(s) : 0;
}

std::string check_place(const WorldPlace& p) {
    char buf[kReasonChars];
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
    return held(p);
}

std::unique_ptr<World> SharedWorld::make_world() {
    if (made_) return nullptr;
    made_ = true;
    return std::make_unique<World>(static_cast<Store*>(arena_->root));
}

SharedWorld::~SharedWorld() {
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

} // namespace dv::board_process
