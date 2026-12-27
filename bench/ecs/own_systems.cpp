// What each of DaVinci's own systems takes of a step, on boards of three sizes where somebody draws, moves things and writes.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

#include "davinci/lib/board.hpp"
#include "davinci/lib/machines.hpp"
#include "davinci/payloads.hpp"

using namespace dv;

namespace {

double now_us() { return std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

double at(std::vector<double> v, double quantile) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    return v[size_t(quantile * double(v.size() - 1))];
}

std::vector<ink::Sample> line(size_t from, size_t n) {
    std::vector<ink::Sample> out(n);
    for (size_t i = 0; i < n; ++i) {
        const float x = float(from + i);
        out[i] = {x, 20 * std::sin(x / 9), 0.5f, x / 240};
    }
    return out;
}

std::string font_file() {
    std::ifstream file(DV_ASSETS_DIR "/fonts/InterVariable.ttf", std::ios::binary);
    return {std::istreambuf_iterator<char>(file), {}};
}

struct Board {
    std::unique_ptr<World> w = World::create(0);
    board::Library library{*w};
    std::vector<Id> strokes, texts, drawn;
    size_t step = 0;

    explicit Board(size_t size) {
        const Id main = w->create();
        w->set(main, MachineKey{});
        const Id root = library.open();
        for (size_t i = 0; i < size; ++i) strokes.push_back(ink::create(*w, line(i, 40), {}, {}, placed(i), root));
        const std::string inter = font_file();
        const Hash128 font = text::add_font(*w, inter.data(), inter.size());
        for (size_t i = 0; i < size / 10; ++i) texts.push_back(text::create(*w, "a line of text " + std::to_string(i), font, {}, placed(i), root));
        const std::byte film[64] = {};
        for (size_t i = 0; i < 20; ++i) video::create(*w, film, sizeof(film), placed(i), root);
        for (uint8_t i = 1; i <= 8; ++i) machines::pair(*w, MachineArrived{{i}, MachineKind::IPad});
        for (int i = 0; i < 2; ++i) drawn.push_back(ink::begin(*w, {}, {}, {}, root));
        for (int i = 0; i < 100; ++i) w->step();
    }
    static Placement placed(size_t i) {
        Placement p;
        p.pos = {double(i % 300) * 50, double(i / 300) * 50, 0};
        return p;
    }
    // Two strokes grow, 100 things move and one text is written anew.
    void act() {
        for (const Id s : drawn) ink::add(*w, s, line(step * 4, 4));
        for (size_t i = 0; i < 100; ++i) w->write<Placement>(strokes[(step * 100 + i) % strokes.size()])->pos.x += 1;
        text::set_text(*w, texts[step % texts.size()], "written again " + std::to_string(step));
        ++step;
    }
};

void measure(size_t size) {
    Board b(size);
    World& w = *b.w;
    std::vector<World::SystemInfo> own = w.systems();
    std::vector<std::vector<double>> took(own.size());
    double from = 0;
    for (size_t i = 0; i < own.size(); ++i) {
        w.system_before(own[i].name, "before " + own[i].name, [&](World&) { from = now_us(); });
        w.system_after(own[i].name, "after " + own[i].name, [&took, &from, i](World&) { took[i].push_back(now_us() - from); });
    }
    std::vector<double> steps;
    for (int i = 0; i < 1000; ++i) {
        b.act();
        const double began = now_us();
        w.step();
        steps.push_back(now_us() - began);
    }
    std::printf("%zu strokes, %zu texts: a step takes %.1f us, 99%% under %.1f\n", size, size / 10, at(steps, 0.5), at(steps, 0.99));
    for (size_t i = 0; i < own.size(); ++i) std::printf("  %-20s %8.2f us, 99%% under %8.2f\n", own[i].name.c_str(), at(took[i], 0.5), at(took[i], 0.99));
}

} // namespace

int main() {
    for (const size_t size : {size_t(1000), size_t(10'000), size_t(100'000)}) measure(size);
}
