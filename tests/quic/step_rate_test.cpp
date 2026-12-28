// The board steps at one rate and an iPad at another, its display's: over real stacks, each is counted with its own.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <utility>

#include "davinci/lib/board.hpp"
#include "davinci/render/gpu_scene.hpp"
#include "davinci/render/world_data.hpp"
#include "sync_rig.hpp"

namespace quic_test {
namespace {

using dv::Placement;

// A main node whose board steps this often, and an iPad.
struct Rates {
    Machine main = main_with_types();
    dv::board::Library library{*main.world};
    const Id root = library.open();
    Machine pad = joining("rate-pad", dv::MachineKind::IPad, main);
    dv::board::Library pad_library{*pad.world};
    Forest forest{main, {&pad}};
    World& w = *main.world;
    World& pw = *pad.world;

    explicit Rates(float hz) {
        pad_library.open();
        set(hz);
    }
    void set(float hz) { w.set(root, dv::StepRate{hz}); }
};

void move(World& w, Id id, double to) {
    Placement p = *w.get<Placement>(id);
    p.pos.x = to;
    w.set(id, p);
}

double x_of(World& w, Id id) {
    const Placement* p = w.alive(id) ? w.get<Placement>(id) : nullptr;
    return p ? p->pos.x : -1;
}

// Steps each side on a timetable of its own. A step that comes late moves the rest back, so steps never follow at once and what one sent has its time to arrive.
template <class Main, class Pad> void run_both(double main_hz, double pad_hz, double seconds, Main&& main_step, Pad&& pad_step) {
    using Clock = std::chrono::steady_clock;
    Clock::time_point began = Clock::now();
    int mains = 0, pads = 0, late = 0, at_once = 0;
    double most_late = 0;
    const bool old = std::getenv("OLD_TIMETABLE");
    while (true) {
        const double main_at = mains / main_hz, pad_at = pads / pad_hz, next = std::min(main_at, pad_at);
        if (next >= seconds) {
            std::printf("PROBE %s: %d late by over 4 ms, the latest %.1f ms, %d steps at once\n", old ? "old" : "new", late, most_late, at_once);
            return;
        }
        const Clock::time_point at = began + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(next));
        at_once += Clock::now() > at + std::chrono::milliseconds(1);
        std::this_thread::sleep_until(at);
        const double by = std::chrono::duration<double, std::milli>(Clock::now() - at).count();
        late += by > 4;
        most_late = std::max(most_late, by);
        if (!old) began += std::max(Clock::now() - at, Clock::duration::zero());
        if (main_at <= pad_at) main_step(++mains);
        else pad_step(++pads);
    }
}

struct Hz {
    float board;
    int pad;
};
constexpr Hz kBothRates[] = {{60, 60}, {60, 120}, {120, 60}, {120, 120}};

} // namespace

TEST_CASE("sync: an iPad knows how often the board steps from the first step it has, and again when that changes") {
    Rates r(120);
    const auto shader_seconds = [&] {
        const dv::render::TimeData time = dv::render::time_data(r.pw);
        return double(time.seconds_hi) + double(time.seconds_lo);
    };
    REQUIRE(r.forest.until([&] { return r.pw.board_step() > 0; }));
    CHECK(dv::steps_per_second(r.pw) == 120);
    CHECK(shader_seconds() == doctest::Approx(double(r.pw.board_step()) / 120));
    join(r.forest, r.pad);
    r.set(30);
    const uint64_t changed = r.w.step_number();
    REQUIRE(r.forest.until([&] { return r.pw.board_step() >= changed; }));
    CHECK(dv::steps_per_second(r.pw) == 30);
    CHECK(shader_seconds() == doctest::Approx(double(r.pw.board_step()) / 30));
}

TEST_CASE("sync: what a main node moves is drawn on the iPad a step and a half of the board late, at 60 and 120 steps a second on either side") {
    constexpr double kSpeed = 6;
    for (const Hz& rates : kBothRates) {
        const float hz = rates.board;
        const int pad_hz = rates.pad;
        CAPTURE(hz);
        CAPTURE(pad_hz);
        Rates r(hz);
        dv::render::GpuScene scene{r.pw, r.pad_library.order()};
        const Id ball = r.w.create(join(r.forest, r.pad), Placement{});
        REQUIRE(r.forest.until([&] { return x_of(r.pw, ball) == 0; }));
        double now = 100, most = 0;
        scene.show_at(now);
        int step = 0;
        for (int frame = 1; frame <= 2 * pad_hz; ++frame) {
            while (step < int(frame * hz / float(pad_hz))) {
                move(r.w, ball, kSpeed * ++step);
                r.w.step();
            }
            REQUIRE(wait_until([&] {
                r.pw.step();
                return x_of(r.pw, ball) == kSpeed * step;
            }, kJoinMs));
            scene.show_at(now += 1.0 / pad_hz);
            if (frame > pad_hz) most = std::max(most, step - scene.drawn_at(ball)->pos.x / kSpeed);
        }
        std::printf("RATE the board at %.0f, the iPad at %d: drawn at most %.2f steps late, %.1f ms\n", double(hz), pad_hz, most, most * 1000 / double(hz));
        CHECK(most <= 1.6);
    }
}

TEST_CASE("sync: what is to go so often a second, or run so often, does at 60 and 120 steps a second on either side") {
    constexpr double kSeconds = 2;
    for (const Hz& rates : kBothRates) {
        const float hz = rates.board;
        const int pad_hz = rates.pad;
        CAPTURE(hz);
        CAPTURE(pad_hz);
        Rates r(hz);
        dv::render::GpuScene scene{r.pw, r.pad_library.order()};
        const Id machine = join(r.forest, r.pad);
        const Id from_pad = r.pw.create(machine, Placement{}), plain = r.pw.create(machine, Placement{}), from_main = r.w.create(machine, Placement{});
        dv::live_sync(r.pw, from_pad, 60);
        dv::live_sync(r.w, from_main, 30);
        r.w.set(machine, dv::SyncRate{30});
        REQUIRE(r.forest.until([&] { return x_of(r.w, from_pad) == 0 && x_of(r.w, plain) == 0 && x_of(r.pw, from_main) == 0 && r.pw.get<dv::SyncRate>(machine); }));
        int main_ran = 0, pad_ran = 0;
        r.w.system("half", [&](World&) { ++main_ran; }, dv::every(0.5));
        r.pw.system("half", [&](World&) { ++pad_ran; }, dv::every(0.5));
        const auto news = [](World& w, Id id, int& count, double& was) { count += x_of(w, id) != std::exchange(was, x_of(w, id)); };
        int live = 0, others = 0, down = 0;
        double live_was = 0, others_was = 0, down_was = 0;
        const auto main_step = [&](int step) {
            move(r.w, from_main, step);
            r.w.step();
            news(r.w, from_pad, live, live_was);
            news(r.w, plain, others, others_was);
        };
        const auto pad_step = [&](int step) {
            move(r.pw, from_pad, step);
            move(r.pw, plain, step);
            r.pw.step();
            scene.show_at(100 + step / double(pad_hz));
            news(r.pw, from_main, down, down_was);
        };
        run_both(double(hz), pad_hz, kSeconds, main_step, pad_step);
        std::printf("RATE the board at %.0f, the iPad at %d, in %.0f s: %d live values of 60 a second, %d others of 30 and %d live ones of 30 from the main node; what runs every half second ran %d and %d times\n",
                    double(hz), pad_hz, kSeconds, live, others, down, main_ran, pad_ran);
        CHECK(live > 40 * kSeconds);
        CHECK(live < 80 * kSeconds);
        CHECK(others > 20 * kSeconds);
        CHECK(others < 45 * kSeconds);
        CHECK(down > 20 * kSeconds);
        CHECK(down < 45 * kSeconds);
        CHECK(std::abs(main_ran - 2 * kSeconds) <= 1);
        CHECK(std::abs(pad_ran - 2 * kSeconds) <= 1);
    }
}

} // namespace quic_test
