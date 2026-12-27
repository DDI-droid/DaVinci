// What asynchronous systems cost: a copy's pulls and pushes, writing the pushes on the board, and each step's list of changes.
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "davinci/copy.hpp"

using namespace dv;

namespace bench {
// As large as a position, its speed and a size: 32 bytes.
struct Body {
    float at[3], speed[3], size, turn;
};
} // namespace bench
DV_FIELDS(bench::Body, at, speed, size, turn)

namespace {

using bench::Body;
constexpr int kRounds = 41;
constexpr size_t kReserve = size_t(16) << 30;

struct Timer {
    std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
    double us() const { return std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count(); }
};

double median(std::vector<double> v) {
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

// A system on a copy that does what it is told, while the board stands still, and says how long that took.
class OnCopy {
public:
    explicit OnCopy(World& board) {
        board.system("bench", [s = shared_](World& w) { s->work(w); }, asynchronous);
        board.step();
    }
    ~OnCopy() {
        std::lock_guard<std::mutex> g(shared_->m);
        shared_->quit = true;
        shared_->cv.notify_all();
    }
    double us(World::SystemFn f) {
        std::unique_lock<std::mutex> g(shared_->m);
        shared_->next = std::move(f);
        shared_->cv.notify_all();
        shared_->cv.wait(g, [&] { return !shared_->next; });
        return shared_->us;
    }

private:
    struct Shared {
        std::mutex m;
        std::condition_variable cv;
        std::function<void(World&)> next;
        double us = 0;
        bool quit = false;

        void work(World& w) {
            std::unique_lock<std::mutex> g(m);
            for (;;) {
                cv.wait(g, [&] { return quit || next; });
                if (quit) return;
                const Timer t;
                next(w);
                us = t.us();
                next = nullptr;
                cv.notify_all();
            }
        }
    };
    std::shared_ptr<Shared> shared_ = std::make_shared<Shared>();
};

std::vector<Id> fill(World& w, int n) {
    std::vector<Id> ids;
    for (int i = 0; i < n; ++i) {
        ids.push_back(w.create());
        w.set(ids.back(), Body{{float(i), 0, 0}, {}, 1, 0});
    }
    w.step();
    return ids;
}

// Another `turn` for one value in `every`.
void change(World& w, const std::vector<Id>& ids, size_t every) {
    for (size_t i = 0; i < ids.size(); i += every) w.write<Body>(ids[i])->turn += 1;
}

void copies(int n) {
    const size_t part = 100;
    std::vector<double> first, pulled, pushed, pushed_part, steps, slowest;
    for (int round = 0; round < 5; ++round) {
        auto board = World::create(0, kReserve);
        const std::vector<Id> ids = fill(*board, n);
        bool changes = false;
        board->system("changes", [&](World& w) {
            if (changes) change(w, ids, part);
        });
        OnCopy copy(*board);
        first.push_back(copy.us([](World& w) { pull(w); }));
        for (int i = 0; i < kRounds; ++i) {
            changes = true;
            board->step();
            changes = false;
            pulled.push_back(copy.us([](World& w) { pull(w); }));
            copy.us([&](World& w) { change(w, ids, part); });
            pushed_part.push_back(copy.us([](World& w) { push(w); }));
            board->step();
            copy.us([](World& w) { pull(w); });
        }
        copy.us([&](World& w) { change(w, ids, 1); });
        pushed.push_back(copy.us([](World& w) { push(w); }));
        double longest = 0;
        int count = 0;
        // The last one it writes is the last entity's.
        for (const float before = board->get<Body>(ids.back())->turn; board->get<Body>(ids.back())->turn == before; ++count) {
            const Timer t;
            board->step();
            longest = std::max(longest, t.us());
        }
        steps.push_back(count);
        slowest.push_back(longest);
    }
    std::printf("%7d  %10.1f  %10.1f  %10.1f  %10.1f  %6.0f  %10.1f\n", n, median(first), median(pulled), median(pushed_part), median(pushed), median(steps),
                median(slowest));
}

bool all_have_a_copy(const World& board) {
    for (const World::SystemInfo& s : board.systems())
        if (s.asynchronous && !s.last_pull) return false;
    return true;
}

double step_us(int changed, bool listed) {
    auto board = World::create(0, kReserve);
    const std::vector<Id> ids = fill(*board, std::max(changed, 1));
    if (changed) board->system("changes", [&](World& w) { change(w, ids, 1); });
    if (listed) board->system("waits", [](World& w) { while (wait(w, Id(1, 1))) {} }, asynchronous);
    while (!all_have_a_copy(*board)) board->step();
    // The list's memory is used for the first time in here, so that isn't measured.
    for (int i = 0; i < 20; ++i) board->step();
    std::vector<double> t;
    for (int i = 0; i < 201; ++i) {
        const Timer s;
        board->step();
        t.push_back(s.us());
    }
    return median(t);
}

size_t resident_mb() {
    std::ifstream status("/proc/self/status");
    std::string word;
    while (status >> word && word != "VmRSS:") {}
    size_t kb = 0;
    status >> kb;
    return kb >> 10;
}

// Systems that each have a copy of the whole board and sleep until an entity of their own changes.
void many_wait(int systems, int entities) {
    const size_t before = resident_mb();
    auto board = World::create(0, kReserve);
    const std::vector<Id> ids = fill(*board, entities);
    const size_t with_board = resident_mb();
    int changed = 0;
    board->system("changes", [&](World& w) {
        for (int i = 0; i < changed; ++i) w.write<Body>(ids[size_t(i)])->turn += 1;
    });
    for (int i = 0; i < systems; ++i)
        board->system("waits " + std::to_string(i), [](World& w) { while (wait(w, Id(1, 1))) {} }, asynchronous);
    while (!all_have_a_copy(*board)) board->step();
    std::printf("\n%d systems with a copy of %d entities, all waiting: %zu MB for the board, %zu MB for each copy\n", systems, entities, with_board - before,
                (resident_mb() - with_board) / size_t(systems));
    std::printf("%7s  %10s  %10s\n", "changed", "step", "longest");
    for (const int n : {0, 1000, 10000, 100000}) {
        changed = n;
        std::vector<double> t;
        for (int i = 0; i < 301; ++i) {
            const Timer s;
            board->step();
            t.push_back(s.us());
        }
        std::printf("%7d  %10.1f  %10.1f\n", n, median(t), *std::max_element(t.begin(), t.end()));
    }
}

} // namespace

int main() {
    std::printf("A copy, and what it hands in; microseconds, median\n");
    std::printf("%7s  %10s  %10s  %10s  %10s  %6s  %10s\n", "values", "first pull", "pull 1%", "push 1%", "push all", "steps", "slowest");
    copies(1000);
    copies(100000);
    std::printf("\nA step in which this many values change; microseconds, median\n");
    std::printf("%7s  %10s  %10s  %12s\n", "changed", "no list", "with list", "ns a change");
    for (const int n : {0, 100, 1000, 10000, 100000}) {
        const double without = step_us(n, false), with = step_us(n, true);
        std::printf("%7d  %10.1f  %10.1f  %12.1f\n", n, without, with, n ? (with - without) * 1000 / n : 0);
    }
    many_wait(10, 100000);
}
