#pragma once
#include <cstddef>
#include <cstdint>
#include <string>

// What wasmi/src/lib.rs offers: one WebAssembly module, run through Wasmi with a time limit.
extern "C" {

struct dv_wasm;
// The module, while it waits for one of DaVinci's calls.
struct dv_wasm_caller;

// A call that a module may make. Its types are a letter each: i and I for integers of 32 and 64 bits, f and F for floats.
struct dv_wasm_call {
    const char* name;
    const char* takes;
    const char* gives;
    // False ends the run that made the call.
    bool (*run)(void* app, dv_wasm_caller* caller, const uint64_t* taken, uint64_t* given);
};

// None when the module can't be loaded, and why then says so. What run is given as app is this one.
dv_wasm* dv_wasm_load(const std::byte* wasm, size_t size, const dv_wasm_call* calls, size_t ncalls, void* app, std::string* why);
void dv_wasm_free(dv_wasm* module);
// False when it crashed or ran for longer than this, and why says which; why is left alone when a call ended the run.
bool dv_wasm_run(dv_wasm* module, const char* function, const uint64_t* args, size_t nargs, double seconds, std::string* why);
// The module's memory, which can move whenever it grows.
std::byte* dv_wasm_memory(dv_wasm* module, size_t* size);
std::byte* dv_wasm_caller_memory(dv_wasm_caller* caller, size_t* size);
// Adds pages of 64 KB and gives the address where they start, or 0 when there is no room for them.
uint32_t dv_wasm_grow(dv_wasm_caller* caller, uint32_t pages);
// These two are for Rust, which can't write a std::string, and whose library doesn't tell how long this thread has run.
void dv_wasm_say(std::string* why, const char* text, size_t size);
double dv_wasm_thread_seconds();
}
