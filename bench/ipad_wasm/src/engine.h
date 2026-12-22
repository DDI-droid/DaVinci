#pragma once
#include <cstdint>

// One engine behind one C interface, so every engine runs the same benchmark. Each program is linked with one of them.
extern "C" {
struct Module;
struct Function;

void engine_start(bool limited);
// The bytes must outlive the module. Null when the engine can't load it, after printing why.
Module* module_load(const char* name, const uint8_t* bytes, uint32_t size);
void module_unload(Module*);
const Function* module_function(Module*, const char* name);
// What each call from now on may spend, in the engine's own unit. Only for a limited engine.
void module_limit(Module*, double units);
double module_spent(Module*);
// False when the code was stopped.
bool module_call(Module*, const Function*, int32_t rows, float x, double* result);
const char* module_error(Module*);
}
