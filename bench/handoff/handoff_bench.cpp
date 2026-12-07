// Q13: the cost of handing a board step from the main process to the board's agent process and back, through the
// shared world arena, for three ways of waiting; and the cost of the agent touching shared rows versus in-process.
#include <linux/futex.h>
#include <sched.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "davinci/arena.hpp"

namespace {

enum class Wait : uint32_t { Block, SpinBlock, Spin };

struct alignas(64) Flag {
    std::atomic<uint32_t> seq{0};
    std::atomic<uint32_t> sleepers{0};
};

struct Row {
    float x, y, z, vx, vy, vz;
};

struct Shared {
    Flag go, done;
    std::atomic<uint32_t> quit{0};
    Wait wait = Wait::Block;
    uint32_t spin_ns = 0;
    uint32_t rows = 0;
    Row* data = nullptr;
};

void cpu_pause() {
#if defined(__x86_64__)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    asm volatile("yield");
#endif
}

uint64_t now_ns() { return uint64_t(std::chrono::steady_clock::now().time_since_epoch().count()); }

void wait_for(Flag& f, uint32_t value, Wait w, uint32_t spin_ns) {
    if (w != Wait::Block) {
        uint64_t until = now_ns() + spin_ns;
        while (f.seq.load(std::memory_order_acquire) != value) {
            cpu_pause();
            if (w == Wait::SpinBlock && now_ns() > until) break;
        }
        if (f.seq.load(std::memory_order_acquire) == value) return;
    }
    for (;;) {
        f.sleepers.fetch_add(1, std::memory_order_seq_cst);
        uint32_t cur = f.seq.load(std::memory_order_seq_cst);
        if (cur != value) syscall(SYS_futex, &f.seq, FUTEX_WAIT, cur, nullptr, nullptr, 0);
        f.sleepers.fetch_sub(1, std::memory_order_seq_cst);
        if (f.seq.load(std::memory_order_acquire) == value) return;
    }
}

void signal(Flag& f, uint32_t value) {
    f.seq.store(value, std::memory_order_seq_cst);
    if (f.sleepers.load(std::memory_order_seq_cst)) syscall(SYS_futex, &f.seq, FUTEX_WAKE, 1, nullptr, nullptr, 0);
}

void system_step(Row* r, uint32_t n) {
    for (uint32_t i = 0; i < n; ++i) {
        r[i].x += r[i].vx * (1.f / 120);
        r[i].y += r[i].vy * (1.f / 120);
        r[i].z += r[i].vz * (1.f / 120);
    }
}

float publish_read(const Row* r, uint32_t n) {
    float s = 0;
    for (uint32_t i = 0; i < n; ++i) s += r[i].x + r[i].y;
    return s;
}

void pin(int cpu) {
    if (cpu < 0) return;
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    sched_setaffinity(0, sizeof(set), &set);
}

struct Result {
    double p50, p99, p999;
};

Result summarize(std::vector<double>& v) {
    std::sort(v.begin(), v.end());
    auto q = [&](double p) { return v[std::min(v.size() - 1, size_t(p * double(v.size() - 1) + 0.5))]; };
    return {q(0.5), q(0.99), q(0.999)};
}

volatile float g_sink;

} // namespace

int main(int argc, char** argv) {
    int iters = argc > 1 ? std::atoi(argv[1]) : 20000;
    int cpu_main = argc > 2 ? std::atoi(argv[2]) : 0;
    int cpu_agent = argc > 3 ? std::atoi(argv[3]) : 2;
    int fd = -1;
    void* addr = reinterpret_cast<void*>(uintptr_t(0x7c0000000000));
    dv::Arena* arena = dv::Arena::create_shared(size_t(4) << 30, addr, &fd);
    auto* sh = new (arena->alloc(sizeof(Shared), 64)) Shared();
    const uint32_t kMaxRows = 100000;
    sh->data = static_cast<Row*>(arena->alloc(sizeof(Row) * kMaxRows, 64));
    for (uint32_t i = 0; i < kMaxRows; ++i) sh->data[i] = {float(i), 0, 0, 1, 2, 3};

    pid_t pid = fork();
    if (pid == 0) {
        pin(cpu_agent);
        uint32_t seen = 0;
        for (;;) {
            wait_for(sh->go, seen + 1, sh->wait, sh->spin_ns);
            seen += 1;
            if (sh->quit.load()) _exit(0);
            system_step(sh->data, sh->rows);
            signal(sh->done, seen);
        }
    }
    pin(cpu_main);

    struct Config {
        const char* name;
        Wait wait;
        uint32_t spin_ns;
    } configs[] = {{"block", Wait::Block, 0}, {"spin20us_then_block", Wait::SpinBlock, 20000},
                   {"spin200us_then_block", Wait::SpinBlock, 200000}, {"spin", Wait::Spin, 0}};
    uint32_t seq = 0;
    for (uint32_t rows : {0u, 10000u, 100000u}) {
        for (const Config& c : configs) {
            sh->wait = c.wait;
            sh->spin_ns = c.spin_ns;
            sh->rows = rows;
            std::vector<double> rt, after;
            rt.reserve(size_t(iters));
            for (int i = 0; i < iters + 200; ++i) {
                uint64_t t0 = now_ns();
                signal(sh->go, ++seq);
                wait_for(sh->done, seq, c.wait, c.spin_ns);
                uint64_t t1 = now_ns();
                g_sink = publish_read(sh->data, rows);
                uint64_t t2 = now_ns();
                if (i >= 200) {
                    rt.push_back(double(t1 - t0) / 1000.0);
                    after.push_back(double(t2 - t1) / 1000.0);
                }
            }
            Result r = summarize(rt), a = summarize(after);
            std::printf("RESULT handoff rows=%u wait=%s round_trip_us p50=%.2f p99=%.2f p999=%.2f | main_reads_after_us p50=%.2f p99=%.2f\n", rows,
                        c.name, r.p50, r.p99, r.p999, a.p50, a.p99);
            std::fflush(stdout);
        }
        std::vector<double> local, local_read;
        for (int i = 0; i < iters + 200; ++i) {
            uint64_t t0 = now_ns();
            system_step(sh->data, rows);
            uint64_t t1 = now_ns();
            g_sink = publish_read(sh->data, rows);
            uint64_t t2 = now_ns();
            if (i >= 200) {
                local.push_back(double(t1 - t0) / 1000.0);
                local_read.push_back(double(t2 - t1) / 1000.0);
            }
        }
        Result l = summarize(local), lr = summarize(local_read);
        std::printf("RESULT in_process rows=%u system_us p50=%.2f p99=%.2f | reads_after_us p50=%.2f p99=%.2f\n", rows, l.p50, l.p99, lr.p50, lr.p99);
        std::fflush(stdout);
    }
    sh->quit.store(1);
    sh->wait = Wait::Block;
    signal(sh->go, ++seq);
    int status = 0;
    waitpid(pid, &status, 0);
    dv::Arena::destroy(arena);
    close(fd);
    return 0;
}
