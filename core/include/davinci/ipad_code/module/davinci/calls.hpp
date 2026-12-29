#pragma once
#include "davinci/base.hpp"

// DaVinci's calls as compiled code imports them; core/src/ipad_code/calls.cpp answers them on the iPad.
#define DV_CALL(name) __attribute__((import_module("davinci"), import_name(#name)))

namespace dv {

class World;

namespace calls {

// A component the code uses: its layout, each of its fields, then the value a new one starts with; gives the number that names it below.
DV_CALL(type) void type(const char* name, size_t length, uint32_t size, uint32_t align, uint32_t flags, uint32_t storage);
DV_CALL(field) void field(const char* name, size_t length, uint32_t offset, uint32_t size, uint32_t count, uint32_t kind, uint32_t delivery);
DV_CALL(type_done) uint32_t type_done(const void* value);

DV_CALL(system) void system(const char* name, size_t length, void (*run)(World&), bool once, double seconds);
DV_CALL(on) void on(const char* name, size_t length, uint32_t type, void (*hear)(void (*)(), uint64_t), void (*fn)(), void* event);

// Starts a loop. next() fills found with where the ids of a run of matches are, whether their values are scattered, and where each component's are.
DV_CALL(query) uint32_t query(const uint32_t* types, size_t n, uint32_t written, const uint32_t* without, size_t nwithout, bool whole_tables);
DV_CALL(next) uint32_t next(uint32_t loop, void* found, size_t words);
DV_CALL(count) uint32_t count(const uint32_t* types, size_t n, const uint32_t* without, size_t nwithout);

// Where an entity's value is in this module's memory until the turn ends, or null when it has none.
DV_CALL(value) void* value(uint64_t id, uint32_t type, bool write);
[[noreturn]] DV_CALL(missing) void missing(uint32_t type);
DV_CALL(has) bool has(uint64_t id, uint32_t type);
DV_CALL(set) bool set(uint64_t id, uint32_t type, const void* value);
DV_CALL(add) bool add(uint64_t id, uint32_t type);
DV_CALL(remove) bool remove(uint64_t id, uint32_t type);
DV_CALL(send) bool send(uint64_t id, uint32_t type, const void* event);

DV_CALL(create) uint64_t create(uint64_t parent);
DV_CALL(copy) uint64_t copy(uint64_t id, uint64_t parent);
DV_CALL(twin) uint64_t twin(uint64_t id);
DV_CALL(destroy) bool destroy(uint64_t id);
DV_CALL(alive) bool alive(uint64_t id);
DV_CALL(parent) uint64_t parent(uint64_t id);
DV_CALL(set_parent) bool set_parent(uint64_t id, uint64_t parent);
DV_CALL(kids) const Id* kids(uint64_t id, uint32_t* n);

DV_CALL(device) uint32_t device();
DV_CALL(step_number) uint64_t step_number();
DV_CALL(board_step) uint64_t board_step();
DV_CALL(event_step) uint64_t event_step();
DV_CALL(step_seconds) double step_seconds();
DV_CALL(root) uint64_t root();
DV_CALL(steps_per_second) float steps_per_second(float fallback);
DV_CALL(own_steps_per_second) float own_steps_per_second(float fallback);

DV_CALL(print) void print(const char* text, size_t length);
[[noreturn]] DV_CALL(stop) void stop(const char* why, size_t length);

} // namespace calls

[[noreturn]] inline void fatal(const char* fmt, ...) { calls::stop(fmt, __builtin_strlen(fmt)); }

} // namespace dv
