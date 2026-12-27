// What agents' code costs on an iPad, beside the same code compiled into the app: a line for each case, in microseconds.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <functional>

#include "davinci/ipad_code/ipad_code.hpp"
#include "modules.hpp"
#include "worlds.hpp"

using namespace dv;

namespace {

double median_us(int rounds, const std::function<void()>& run) {
    std::vector<double> took;
    for (int i = 0; i < rounds; ++i) {
        const auto start = std::chrono::steady_clock::now();
        run();
        took.push_back(std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count());
    }
    std::ranges::nth_element(took, took.begin() + rounds / 2);
    return took[size_t(rounds / 2)];
}

std::unique_ptr<World> with(std::unique_ptr<World> w, const std::string& name) {
    if (const std::string refused = ipad_code::add(*w, name, module_bytes(name)); !refused.empty()) throw std::runtime_error(refused);
    return w;
}

std::unique_ptr<World> with(std::unique_ptr<World> w, void (*code)(World&)) {
    w->agent_system("code", code);
    return w;
}

// A whole step, which has nothing else to do.
double step_us(const std::unique_ptr<World>& w) {
    return median_us(300, [&] { w->step(); });
}

void row(const std::string& what, double native, double ipad) { std::printf("| %s | %.1f | %.1f |\n", what.c_str(), native, ipad); }

} // namespace

int main() {
    std::printf("| A step | built in, us | WebAssembly, us |\n|---|---|---|\n");
    for (const int n : {300, 1000}) row(std::to_string(n) + " fall and bounce", step_us(with(worlds::with_falling(n), fall)), step_us(with(worlds::with_falling(n), "fall")));
    for (const int n : {1000, 10000}) row(std::to_string(n) + " bodies, bulk operations", step_us(with(worlds::with_bodies(n), move_bodies)), step_us(with(worlds::with_bodies(n), "bodies")));
    std::printf("\n| Loading | bytes | us |\n|---|---|---|\n");
    for (const std::string name : {"fall", "bodies", "calls"}) {
        const std::vector<std::byte> wasm = module_bytes(name);
        const auto w = worlds::with_root();
        const double took = median_us(200, [&] {
            if (const std::string refused = ipad_code::add(*w, name, wasm); !refused.empty()) throw std::runtime_error(refused);
            w->remove_system(name);
        });
        std::printf("| %s | %zu | %.1f |\n", name.c_str(), wasm.size(), took);
    }
}
