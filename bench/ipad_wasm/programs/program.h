#pragma once
// Every function of every program has one shape, (rows, x) -> number, so each engine is called the same way.
#ifdef __wasm__
#define DV_PROGRAM(program, name) extern "C" __attribute__((export_name(#name))) double program_##program##_##name
#else
#define DV_PROGRAM(program, name) extern "C" double program_##program##_##name
#endif
