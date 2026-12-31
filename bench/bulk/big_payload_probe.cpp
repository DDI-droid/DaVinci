#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <sys/resource.h>
#include <vector>
#include "davinci/payloads.hpp"

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    const size_t mb = std::strtoull(argv[1], nullptr, 10);
    const size_t n = mb * 1000 * 1000;
    std::vector<std::byte> input(n, std::byte{0x5a});
    using Clock = std::chrono::steady_clock;
    const auto a = Clock::now();
    const dv::Hash128 h = dv::content_hash(input.data(), input.size());
    const auto b = Clock::now();
    dv::Payloads p;
    const dv::Hash128 actual = p.put(input.data(), input.size());
    const auto c = Clock::now();
    if (actual != h || !p.get(h) || p.get(h)->size() != n) return 3;
    rusage r{};
    if (getrusage(RUSAGE_SELF, &r)) return 4;
    auto ms = [](auto x, auto y) { return std::chrono::duration<double, std::milli>(y - x).count(); };
    std::printf("size_MB=%zu hash_ms=%.3f put_hash_and_copy_ms=%.3f maxrss_raw=%ld\n", mb, ms(a,b), ms(b,c), r.ru_maxrss);
}
