// Opening a board of finished strokes, from a snapshot and from the steps saved after one. Args: --strokes.
#include <stdlib.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "davinci/lib/board.hpp"
#include "davinci/save.hpp"

using namespace dv;

namespace {

constexpr size_t kPerStep = 100;
constexpr int kReps = 11;

enum class From { Snapshot, Steps };

void draw(World& w, size_t strokes) {
    std::vector<ink::Sample> pen(8);
    for (size_t i = 0; i < strokes; ++i) {
        for (size_t k = 0; k < pen.size(); ++k) pen[k] = {float(i % 1000) + float(k) * 4, float(i / 1000) + float(k * k % 7), 0.5f, float(k) * 4};
        ink::create(w, pen, {});
        if (i % kPerStep == kPerStep - 1) w.step();
    }
    w.step();
}

double ms_to_open(const std::string& dir, size_t strokes) {
    const auto from = std::chrono::steady_clock::now();
    const save::Loaded board = save::load(dir);
    const std::chrono::duration<double, std::milli> took = std::chrono::steady_clock::now() - from;
    if (!board.world || board.world->store().live_entities() != strokes) {
        std::fprintf(stderr, "the board did not open: %s%s\n", board.error.c_str(), board.warning.c_str());
        std::exit(1);
    }
    return took.count();
}

void run(From from, size_t strokes) {
    char name[] = "/tmp/dvopen-XXXXXX";
    const std::string dir = mkdtemp(name);
    {
        auto w = World::create(kNodeDevice);
        register_framework(*w);
        ink::register_types(*w);
        std::unique_ptr<save::Saver> saver;
        if (from == From::Steps) saver = std::make_unique<save::Saver>(*w, dir, 1);
        draw(*w, strokes);
        if (from == From::Snapshot) saver = std::make_unique<save::Saver>(*w, dir, 1);
    }
    std::vector<double> ms;
    for (int i = 0; i < kReps; ++i) ms.push_back(ms_to_open(dir, strokes));
    std::sort(ms.begin(), ms.end());
    std::printf("a board of %zu strokes from %s: opens in %.1f ms, fastest %.1f\n", strokes, from == From::Snapshot ? "a snapshot" : "saved steps", ms[ms.size() / 2],
                ms.front());
    std::filesystem::remove_all(dir);
}

} // namespace

int main(int argc, char** argv) {
    size_t strokes = 100'000;
    for (int i = 1; i + 1 < argc; i += 2)
        if (std::string(argv[i]) == "--strokes") strokes = std::strtoull(argv[i + 1], nullptr, 10);
    run(From::Snapshot, strokes);
    run(From::Steps, strokes);
}
