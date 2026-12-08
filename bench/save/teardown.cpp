// A board's steps while another thread builds a large scratch world and tears it down, as the saver's snapshot build
// does: the worst step during each teardown, the reserve unmapped at once against pages given back in slices first.
//   bench_teardown [--elements 6000000] [--rounds 3]
#include <sys/mman.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <deque>
#include <string>
#include <thread>
#include <vector>

#include "davinci/world.hpp"

namespace bench {
struct Body {
    float v[48];
};
struct Mark {
    uint64_t n;
};
} // namespace bench

DV_FIELDS(bench::Body, v)
DV_FIELDS(bench::Mark, n)

namespace {

using Clock = std::chrono::steady_clock;

double ms(Clock::duration d) { return std::chrono::duration<double, std::milli>(d).count(); }

struct Span {
    Clock::time_point from, to;
};

// A scratch world as the snapshot build makes one: a whole board loaded, then dropped.
std::unique_ptr<dv::World> scratch(uint32_t elements) {
    auto w = dv::World::create(0);
    for (uint32_t i = 0; i < elements; ++i) w->set(w->create(), bench::Body{});
    w->store().drain_changes([](dv::Id, dv::TypeId, const void*) {});
    w->store().drain_log([](const dv::StructOp&) {});
    return w;
}

} // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    uint32_t elements = 6000000, rounds = 3;
    for (int i = 1; i + 1 < argc; i += 2) {
        std::string a = argv[i];
        if (a == "--elements") elements = uint32_t(std::strtoul(argv[i + 1], nullptr, 10));
        else if (a == "--rounds") rounds = uint32_t(std::strtoul(argv[i + 1], nullptr, 10));
    }
    std::atomic<bool> done{false};
    std::vector<Span> steps;
    // The board's thread: elements churn, fresh pages are faulted in, and scratch buffers come and go, as steps that save do.
    std::thread stepper([&] {
        auto board = dv::World::create(0);
        dv::Arena* pages = dv::Arena::create_private(size_t(1) << 30);
        std::deque<dv::Id> live;
        uint64_t n = 0;
        while (!done.load()) {
            auto t0 = Clock::now();
            for (int i = 0; i < 1000; ++i) {
                live.push_back(board->create());
                board->set(live.back(), bench::Mark{++n});
            }
            while (live.size() > 100000) {
                board->destroy(live.front());
                live.pop_front();
            }
            void* p = pages->alloc(size_t(2) << 20);
            std::memset(p, 1, size_t(2) << 20);
            pages->free(p);
            std::vector<std::byte> buffer(size_t(1) << 20);
            std::memset(buffer.data(), 1, buffer.size());
            board->step();
            steps.push_back({t0, Clock::now()});
        }
        dv::Arena::destroy(pages);
    });
    struct Teardown {
        int method;
        uint32_t round;
        Span span;
    };
    std::vector<Teardown> teardowns;
    for (int method = 0; method < 2; ++method)
        for (uint32_t r = 0; r < rounds; ++r) {
            auto w = scratch(elements);
            dv::Arena* a = w->store().arena;
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            auto t0 = Clock::now();
            if (method == 0) {
                // As before: the whole reserve unmapped in one call; the world object is left behind.
                w.release();
                munmap(static_cast<void*>(a), a->reserved());
            } else {
                w.reset();
            }
            teardowns.push_back({method, r, {t0, Clock::now()}});
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
    done.store(true);
    stepper.join();
    std::printf("== a board stepping while another thread tears down a scratch world of %u elements (%zu B each), %u rounds ==\n", elements,
                sizeof(bench::Body), rounds);
    std::vector<bool> during(steps.size(), false);
    for (const Teardown& t : teardowns) {
        double worst = 0;
        size_t count = 0;
        for (size_t i = 0; i < steps.size(); ++i)
            if (steps[i].to > t.span.from && steps[i].from < t.span.to) {
                worst = std::max(worst, ms(steps[i].to - steps[i].from));
                ++count;
                during[i] = true;
            }
        std::printf("%-38s round %u: teardown %8.1f ms, %4zu steps overlap it, worst %7.2f ms\n",
                    t.method == 0 ? "reserve unmapped at once" : "pages given back in slices first", t.round, ms(t.span.to - t.span.from), count, worst);
    }
    std::vector<double> rest;
    for (size_t i = 0; i < steps.size(); ++i)
        if (!during[i]) rest.push_back(ms(steps[i].to - steps[i].from));
    std::sort(rest.begin(), rest.end());
    if (!rest.empty())
        std::printf("other steps: %zu, p50 %.3f ms, p99 %.3f ms, worst %.2f ms\n", rest.size(), rest[rest.size() / 2],
                    rest[std::min(rest.size() - 1, rest.size() * 99 / 100)], rest.back());
    return 0;
}
