// The smallest app that can run a module; linked with each engine to see what the engine adds.
#include <cstdio>
#include <fstream>
#include <iterator>
#include <vector>
#include "engine.h"
#include "host.h"

int main(int argc, char** argv) {
    std::ifstream file(argv[argc - 1], std::ios::binary);
    std::vector<uint8_t> bytes{std::istreambuf_iterator<char>(file), {}};
    engine_start(true);
    fall_setup(1000, 0);
    double result = 0;
    Module* module = module_load("fall", bytes.data(), uint32_t(bytes.size()));
    if (!module) return 1;
    module_limit(module, 1e9);
    if (!module_call(module, module_function(module, "step"), 1000, 1.f / 60.f, &result)) puts(module_error(module));
    printf("%f %f\n", result, fall_checksum());
}
