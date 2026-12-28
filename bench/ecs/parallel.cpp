// What several threads win: one big query split, systems beside each other, short systems, and how long the work has to be to wake a thread for it.
#include "davinci/world.hpp"
#include "harness.hpp"

using namespace dv;

namespace bench {
struct A { float x, y, z, w; };
struct B { float x, y, z, w; };
struct C { float x, y, z, w; };
struct D { float x, y, z, w; };
struct E { float x, y, z, w; };
struct F { float x, y, z, w; };
struct G { float x, y, z, w; };
struct H { float x, y, z, w; };
} // namespace bench

DV_FIELDS(Transform, x, y, z, rot, sx, sy)
DV_FIELDS(Bounds, minx, miny, maxx, maxy)
DV_FIELDS(Velocity, vx, vy)
DV_FIELDS(bench::A, x, y, z, w)
DV_FIELDS(bench::B, x, y, z, w)
DV_FIELDS(bench::C, x, y, z, w)
DV_FIELDS(bench::D, x, y, z, w)
DV_FIELDS(bench::E, x, y, z, w)
DV_FIELDS(bench::F, x, y, z, w)
DV_FIELDS(bench::G, x, y, z, w)
DV_FIELDS(bench::H, x, y, z, w)

namespace {

constexpr uint32_t kEntities = 1'000'000;
constexpr uint32_t kThreads[] = {1, 2, 3, 4, 8};

double now_us() { return std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

double at(std::vector<double> v, double quantile) {
    std::sort(v.begin(), v.end());
    return v[size_t(quantile * double(v.size() - 1))];
}

void work_for(double us) {
    for (const double until = now_us() + us; now_us() < until;) {}
}

// What comes after a step: its changes are taken, and until the next one the other threads fall asleep.
void end_step(World& w) {
    w.store().drain_changes([](Id, TypeId, const void*) {});
    work_for(1000);
}

// The middle time of 60 runs, without the first ones.
template <class F> double middle(World& w, F&& pass) {
    std::vector<double> took;
    for (int i = 0; i < 70; ++i) {
        const double from = now_us();
        pass();
        if (i >= 10) took.push_back(now_us() - from);
        end_step(w);
    }
    return at(took, 0.5);
}

// Bounds of all, a move of every hundredth, and something with more to calculate for each.
void one_big_query() {
    auto w = World::create(0);
    const Board board = makeBoard(kEntities, 1000, false);
    for (uint32_t i = 0; i < kEntities; ++i) {
        const Id e = w->create({}, board.tr[i], Bounds{});
        if (i % 100 == 0) w->set(e, Velocity{1, 2});
    }
    end_step(*w);
    const auto bounds = [](Id, const Transform& t, Bounds& b) { updateBounds(t, b); };
    const auto moves = [](Id, Transform& t, const Velocity& v) { t.x += v.vx * kDt, t.y += v.vy * kDt; };
    const auto heavy = [](Id, const Transform& t, Bounds& b) { b.minx = std::sin(t.x) * std::cos(t.y) + std::sin(t.rot); };
    auto all = w->query<const Transform, Bounds>();
    auto moving = w->query<Transform, const Velocity>();
    std::printf("one query, us                    bounds of 1M   move 10k   sines of 1M\n");
    std::printf("each                             %12.0f %10.1f %13.0f\n", middle(*w, [&] { all.each(bounds); }), middle(*w, [&] { moving.each(moves); }),
                middle(*w, [&] { all.each(heavy); }));
    for (const uint32_t threads : kThreads) {
        w->set_threads(threads);
        std::printf("par_each, %u threads              %12.0f %10.1f %13.0f\n", threads, middle(*w, [&] { all.par_each(bounds); }),
                    middle(*w, [&] { moving.par_each(moves); }), middle(*w, [&] { all.par_each(heavy); }));
    }
}

// Eight systems that each write a component of their own, over all.
void beside_each_other() {
    using namespace bench;
    auto w = World::create(0);
    for (uint32_t i = 0; i < kEntities; ++i) w->create({}, A{}, B{}, C{}, D{}, E{}, F{}, G{}, H{});
    double from = 0;
    std::vector<double> took;
    w->system("from", [&](World&) { from = now_us(); });
    const auto add = [&]<class T>(const char* name, std::type_identity<T>) {
        w->system(name, [](Query<T> q) { q.each([](Id, T& v) { v.x = std::sqrt(v.x * v.x + 1); }); });
    };
    add("a", std::type_identity<A>{});
    add("b", std::type_identity<B>{});
    add("c", std::type_identity<C>{});
    add("d", std::type_identity<D>{});
    add("e", std::type_identity<E>{});
    add("f", std::type_identity<F>{});
    add("g", std::type_identity<G>{});
    add("h", std::type_identity<H>{});
    w->system("to", [&](World& wd) {
        took.push_back(now_us() - from);
        end_step(wd);
    });
    for (const uint32_t threads : kThreads) {
        w->set_threads(threads);
        took.clear();
        for (int i = 0; i < 40; ++i) w->step();
        std::printf("eight systems over 1M, %u threads: %8.0f us\n", threads, at(took, 0.5));
    }
}

// Steps of n systems that each change ten entities.
double step_of_short(size_t n, bool queries, uint32_t threads) {
    using namespace bench;
    auto w = World::create(0);
    for (int i = 0; i < 10; ++i) w->create({}, A{}, B{}, C{}, D{});
    w->set_threads(threads);
    const auto change = [](Id, auto& v) { v.x += 1; };
    const auto add = [&]<class T>(size_t i, std::type_identity<T>) {
        if (queries) w->system("s" + std::to_string(i), [=](Query<T> q) { q.each(change); });
        else w->system("s" + std::to_string(i), [=](World& wd) { wd.query<T>().each(change); });
    };
    for (size_t i = 0; i < n; i += 4) {
        add(i, std::type_identity<A>{});
        if (i + 1 < n) add(i + 1, std::type_identity<B>{});
        if (i + 2 < n) add(i + 2, std::type_identity<C>{});
        if (i + 3 < n) add(i + 3, std::type_identity<D>{});
    }
    std::vector<double> took;
    for (int i = 0; i < 3000; ++i) {
        const double from = now_us();
        for (int k = 0; k < 10; ++k) w->step();
        took.push_back((now_us() - from) / 10);
    }
    return at(took, 0.5);
}

void short_systems() {
    std::printf("a step of short systems, us   World&   queries   queries, 4 threads\n");
    for (const size_t n : {1, 4, 20, 100})
        std::printf("%3zu systems                  %7.2f   %7.2f   %7.2f\n", n, step_of_short(n, false, 1), step_of_short(n, true, 1), step_of_short(n, true, 4));
}

// Two systems of some microseconds in 60 steps a second, always shared and never.
void worth_waking() {
    using namespace bench;
    std::printf("two systems, 60 steps a second   on one thread, us (99%% under)   on two\n");
    for (const double each : {10.0, 20.0, 35.0, 50.0, 75.0, 100.0, 200.0}) {
        std::printf("%4.0f us each                  ", each);
        for (const double worth : {1.0, 0.0}) {
            auto w = World::create(0);
            w->create({}, A{}, B{});
            w->set_threads(2, worth);
            w->system("a", [each](Query<A>) { work_for(each); });
            w->system("b", [each](Query<B>) { work_for(each); });
            std::vector<double> took;
            for (int i = 0; i < 180; ++i) {
                std::this_thread::sleep_for(std::chrono::microseconds(16'000));
                const double from = now_us();
                w->step();
                took.push_back(now_us() - from);
            }
            std::printf("   %7.1f (%7.1f)", at(took, 0.5), at(took, 0.99));
        }
        std::printf("\n");
    }
}

} // namespace

int main() {
    std::printf("%u threads on this machine, %u for systems\n", std::thread::hardware_concurrency(), threads_for_systems());
    one_big_query();
    beside_each_other();
    short_systems();
    worth_waking();
}
