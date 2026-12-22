// The same programs compiled straight for this machine.
#include <map>
#include <string>
#include "engine.h"
#include "host.h"

struct Module {
    std::string name;
};

using Program = double (*)(int, float);
extern "C" {
double program_grid_setup(int, float);
double program_grid_step(int, float);
double program_grid_checksum(int, float);
double program_bulk_setup(int, float);
double program_bulk_step(int, float);
}

static double fall_step(int rows, float dt) {
    fall_in_place(dt);
    return rows;
}

static const std::map<std::string, Program> programs = {
    {"grid.setup", program_grid_setup}, {"grid.step", program_grid_step}, {"grid.checksum", program_grid_checksum},
    {"bulk.setup", program_bulk_setup}, {"bulk.step", program_bulk_step}, {"fall.step", fall_step},
};

void engine_start(bool) {}
Module* module_load(const char* name, const uint8_t*, uint32_t) {
    return programs.count(std::string(name) + ".step") ? new Module{name} : nullptr;
}
void module_unload(Module* module) { delete module; }
const Function* module_function(Module* module, const char* name) {
    auto found = programs.find(module->name + "." + name);
    return found == programs.end() ? nullptr : reinterpret_cast<const Function*>(found->second);
}
void module_limit(Module*, double) {}
void module_pause_every(Module*, double) {}
double module_spent(Module*) { return 0; }
bool module_call(Module*, const Function* function, int32_t rows, float x, double* result) {
    *result = reinterpret_cast<Program>(const_cast<Function*>(function))(rows, x);
    return true;
}
const char* module_error(Module*) { return ""; }
