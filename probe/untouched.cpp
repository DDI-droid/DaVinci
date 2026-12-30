// Does MADV_COLLAPSE work on shared memory where nothing was ever written?
#include <sys/mman.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>

int main() {
    constexpr size_t kHuge = size_t(2) << 20;
    const int fd = memfd_create("pages", 0);
    if (ftruncate(fd, 64 * kHuge)) return 1;
    auto* p = static_cast<char*>(mmap(reinterpret_cast<void*>(uintptr_t(0x200000000000)), 64 * kHuge, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED_NOREPLACE, fd, 0));
    for (int touched : {0, 1}) {
        int given = 0, last = 0;
        for (int i = 0; i < 32; ++i) {
            char* at = p + size_t(touched * 32 + i) * kHuge;
            if (touched) *at = 1;
            if (madvise(at, kHuge, 25) == 0) ++given;
            else last = errno;
        }
        std::printf("UNTOUCHED %s: %d of 32 given, last refusal: %s\n", touched ? "one page written first" : "nothing written", given, last ? std::strerror(last) : "none");
    }
}
