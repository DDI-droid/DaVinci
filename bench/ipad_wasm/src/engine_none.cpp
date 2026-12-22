// No engine at all: what the size of the others is compared with.
#include "engine.h"

void engine_start(bool) {}
Module* module_load(const char*, const uint8_t*, uint32_t) { return nullptr; }
void module_unload(Module*) {}
const Function* module_function(Module*, const char*) { return nullptr; }
void module_limit(Module*, double) {}
void module_pause_every(Module*, double) {}
double module_spent(Module*) { return 0; }
bool module_call(Module*, const Function*, int32_t, float, double*) { return false; }
const char* module_error(Module*) { return "no engine"; }
