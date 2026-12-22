// Runs every program on the engine this binary is linked with, and prints one line per result.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>
#include "engine.h"
#include "executable_memory.h"
#include "host.h"

static std::string g_folder, g_label;
static bool g_limited, g_by_clock;

static constexpr float kStep = 1.f / 60.f;
static constexpr double kPlenty = 1e15, kSlice = 1e6, kTenthOfASecond = 100;

struct Program {
    const char* label;
    const char* module;
    int rows, samples, steps_per_sample;
    void (*prepare)(int rows, int);
    double (*checksum)();  // null when the module keeps the state itself
};

static void prepare_bulk(int rows, int) { bulk_setup(rows, 1000); }

static const Program kPrograms[] = {
    {"fall, 300 elements", "fall", 300, 100, 20, fall_setup, fall_checksum},
    {"fall, 1,000 elements", "fall", 1000, 100, 10, fall_setup, fall_checksum},
    {"fall from the snippet, 1,000 elements", "snippet", 1000, 100, 10, fall_setup, fall_checksum},
    {"collide by loop, 1,000 bodies", "grid", 1000, 60, 5, nullptr, nullptr},
    {"collide by loop, 10,000 bodies", "grid", 10000, 40, 1, nullptr, nullptr},
    {"collide by bulk, 1,000 bodies", "bulk", 1000, 60, 5, prepare_bulk, bulk_checksum},
    {"collide by bulk, 10,000 bodies", "bulk", 10000, 60, 1, prepare_bulk, bulk_checksum},
};

static void report(const std::string& what, double value, const char* unit) {
    printf("RESULT|%s|%s|%.5g|%s\n", g_label.c_str(), what.c_str(), value, unit);
}

static void check(const std::string& what, double value) { printf("CHECK|%s|%s|%.6f\n", g_label.c_str(), what.c_str(), value); }

[[noreturn]] static void fail(const std::string& why) {
    fprintf(stderr, "%s: %s\n", g_label.c_str(), why.c_str());
    exit(1);
}

static double median(std::vector<double> values) {
    std::sort(values.begin(), values.end());
    return values[values.size() / 2];
}

static std::vector<uint8_t> read_module(const std::string& name) {
    std::ifstream file(g_folder + "/" + name + ".wasm", std::ios::binary);
    return {std::istreambuf_iterator<char>(file), {}};
}

static void set_limit(Module* module) {
    if (g_by_clock) module_pause_every(module, kSlice);
    else if (g_limited) module_limit(module, kPlenty);
}

class Loaded {
public:
    explicit Loaded(const std::string& name) : name_(name), bytes_(read_module(name)) {
        module_ = module_load(name.c_str(), bytes_.data(), uint32_t(bytes_.size()));
        if (module_) set_limit(module_);
    }
    ~Loaded() {
        if (module_) module_unload(module_);
    }
    Loaded(const Loaded&) = delete;

    explicit operator bool() const { return module_; }
    void limit(double units) { module_limit(module_, units); }
    double spent() const { return module_spent(module_); }
    const char* error() const { return module_error(module_); }
    const Function* function(const char* name) { return module_function(module_, name); }

    bool runs(const Function* function, int rows, float x = 0) { return module_call(module_, function, rows, x, &result_); }
    double call(const Function* function, int rows, float x = 0) {
        if (!function) fail(name_ + " lacks a function");
        if (!runs(function, rows, x)) fail(name_ + " stopped: " + error());
        return result_;
    }

private:
    std::string name_;
    std::vector<uint8_t> bytes_;
    Module* module_;
    double result_ = 0;
};

static void prepare(const Program& program, Loaded& module) {
    if (program.prepare) program.prepare(program.rows, 0);
    if (const Function* setup = module.function("setup")) module.call(setup, program.rows);
}

static double checksum(const Program& program, Loaded& module) {
    return program.checksum ? program.checksum() : module.call(module.function("checksum"), program.rows);
}

static void measure_speed(const Program& program) {
    Loaded module(program.module);
    if (!module) return;
    prepare(program, module);
    const Function* step = module.function("step");
    std::vector<double> times;
    for (int sample = 0; sample < program.samples; ++sample) {
        double start = now_us();
        for (int i = 0; i < program.steps_per_sample; ++i) module.call(step, program.rows, kStep);
        times.push_back((now_us() - start) / program.steps_per_sample);
    }
    report(program.label, median(times), "us");
    if (g_limited && !g_by_clock) report(std::string("fuel for one step: ") + program.label, module.spent(), "fuel");
    check(program.label, checksum(program, module));
}

static void measure_loading(const char* label, const char* name) {
    std::vector<uint8_t> bytes = read_module(name);
    std::vector<double> times;
    for (int i = 0; i < 200; ++i) {
        double result, start = now_us();
        Module* module = module_load(name, bytes.data(), uint32_t(bytes.size()));
        if (!module) fail(std::string(name) + " doesn't load");
        set_limit(module);
        if (!module_call(module, module_function(module, "step"), 1, kStep, &result)) fail(module_error(module));
        times.push_back(now_us() - start);
        module_unload(module);
    }
    report(std::string("load ") + label + " and run its first step", median(times), "us");
}

static void measure_calls() {
    constexpr int kCalls = 1000000;
    Loaded module("bulk");
    const Function* calls = module.function("calls");
    std::vector<double> times;
    for (int i = 0; i < 5; ++i) {
        double start = now_us();
        module.call(calls, kCalls);
        times.push_back((now_us() - start) * 1000 / kCalls);
    }
    report("one call into the app", median(times), "ns");
}

static double ms_until_stopped(Loaded& module, const char* loop) {
    const Function* function = module.function(loop);
    double start = now_us();
    if (module.runs(function, 0, kStep)) fail("an endless loop ended by itself");
    return (now_us() - start) / 1000;
}

static double ms_until_stopped(Loaded& module, const char* loop, double units) {
    module.limit(units);
    return ms_until_stopped(module, loop);
}

static void report_stop(Loaded& module, const char* loop, double ms) {
    report(std::string("endless loop stops after, ") + loop, ms, "ms");
    printf("NOTE|%s|stopped the %s loop: %s\n", g_label.c_str(), loop, module.error());
}

static void measure_fuel_limit() {
    Loaded loops("loops");
    bulk_setup(10000, 1000);
    double units = 1e6;
    units *= 20 / ms_until_stopped(loops, "work", units);
    double tenth = units * kTenthOfASecond / ms_until_stopped(loops, "work", units);
    report("fuel in 0.1 s of ordinary work", tenth, "fuel");
    for (const char* loop : {"work", "empty", "calls"})
        report_stop(loops, loop, ms_until_stopped(loops, loop, tenth));

    // A loop of bulk operations spends little fuel and much time, so here it gets a thousandth of the fuel.
    report_stop(loops, "bulk", 1000 * ms_until_stopped(loops, "bulk", tenth / 1000));
}

static void measure_clock_limit() {
    Loaded loops("loops");
    bulk_setup(10000, 1000);
    for (const char* loop : {"work", "empty", "calls", "bulk"}) {
        dv_stop_after(kTenthOfASecond * 1000);
        report_stop(loops, loop, ms_until_stopped(loops, loop));
    }
    dv_stop_after(0);
}

static void check_another_module() {
    Loaded after("fall");
    fall_setup(1000, 0);
    const Function* step = after.function("step");
    for (int i = 0; i < 1000; ++i) after.call(step, 1000, kStep);
    check("fall, 1,000 elements", fall_checksum());
}

static void run_one_step() {
    Loaded module("fall");
    fall_setup(1000, 0);
    if (!module) fail("fall doesn't load");
    bool ran = module.runs(module.function("step"), 1000, kStep);
    printf("NOTE|%s|one step %s\n", g_label.c_str(), ran ? "ran" : module.error());
}

static void measure_everything() {
    if (g_by_clock) dv_stop_after(3600e6);
    for (const Program& program : kPrograms) measure_speed(program);
    if (!Loaded("small")) return;
    measure_loading("1.5 KB", "small");
    measure_loading("20 KB", "large");
    measure_calls();
    if (!g_limited) return;
    dv_stop_after(0);
    if (g_by_clock) measure_clock_limit();
    else measure_fuel_limit();
    check_another_module();
}

int main(int argc, char** argv) {
    if (argc < 4) {
        fprintf(stderr, "usage: bench <folder of modules> <label> free|limited|clock [one-step]\n");
        return 2;
    }
    g_folder = argv[1];
    g_label = argv[2];
    g_by_clock = !strcmp(argv[3], "clock");
    g_limited = g_by_clock || !strcmp(argv[3], "limited");
    uint64_t before = executable_bytes();
    engine_start(g_limited);
    if (argc > 4) run_one_step();
    else measure_everything();
    check("new executable memory", double(executable_bytes() - before));
}
