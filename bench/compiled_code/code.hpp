#pragma once
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <span>
#include <string>
#include <vector>

#include "agent/engine.hpp"
#include "agent/protocol.hpp"
#include "agent/shared_world.hpp"
#include "agent/wire.hpp"

// What travels between the process that compiles agents' C++ and the process that runs it.
namespace code {

using dv::Reader;
using dv::Writer;
using dv::board_process::Record;
using Bytes = std::vector<std::byte>;

// Object: LLVM's ORC loads an object file. Library: the system loads a shared library. Today: Clang-REPL compiles where the code runs.
enum class Way : uint8_t { Object, Library, Today };
inline const char* name_of(Way w) { return w == Way::Object ? "object" : w == Way::Library ? "library" : "today"; }

// The descriptors both kinds of process start with.
constexpr int kSocketFd = 3, kSharedFd = 4;
constexpr size_t kReserve = size_t(64) << 30;

enum : uint32_t { kReady = 1, kCompile, kStarted, kTake, kIdle, kFill, kOthers, kRenew, kCombine, kLoad, kRun, kCall, kTime, kMemory };

// One clock for every process of the machine.
inline uint64_t now_ns() {
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return uint64_t(t.tv_sec) * 1000000000u + uint64_t(t.tv_nsec);
}

// What a process holds: all its resident pages, as the board process counts them today, and those only it holds.
struct Memory {
    uint64_t resident = 0, own = 0;
};
inline Memory memory_of(const std::string& process) {
    Memory m;
    std::FILE* f = std::fopen(("/proc/" + process + "/smaps_rollup").c_str(), "re");
    if (!f) return m;
    char line[256];
    while (std::fgets(line, sizeof(line), f)) {
        unsigned long long kb = 0;
        if (std::sscanf(line, "Rss: %llu", &kb) == 1) m.resident += kb << 10;
        if (std::sscanf(line, "Private_Clean: %llu", &kb) == 1 || std::sscanf(line, "Private_Dirty: %llu", &kb) == 1) m.own += kb << 10;
    }
    std::fclose(f);
    return m;
}
inline Memory memory_now() { return memory_of("self"); }

inline void put_bytes(Writer& w, const Bytes& b) { w.bytes(b.data(), b.size()); }
inline Bytes get_bytes(Reader& r) {
    auto [p, n] = r.bytes();
    return Bytes(p, p + n);
}

inline void put_all(Writer& w, const std::vector<std::string>& all) {
    w.var(all.size());
    for (const std::string& s : all) w.str(s);
}
inline std::vector<std::string> get_all(Reader& r) {
    std::vector<std::string> all(size_t(r.var()));
    for (std::string& s : all) s = r.str();
    return all;
}

// When each stage of one compile ended, on the machine's clock.
struct Stamps {
    uint64_t received = 0, began = 0, parsed = 0, optimized = 0, emitted = 0, checked = 0, linked = 0;
};

struct Snippet {
    uint32_t number = 0;
    std::string source;
};

// One snippet compiled: its code, the function that runs its top-level code, and the layouts of its structs.
struct CompiledCode {
    uint32_t number = 0;
    bool ok = false, damaged = false;
    std::string diagnostics;
    // Names the systems it registers, as today.
    std::string source;
    std::string start;
    std::vector<Record> records;
    // What it defines for later snippets: functions and variables only it may define, and inline ones.
    std::vector<std::string> strong, weak;
    Bytes object, library;
    Stamps stamps;
    // Threads the compiling process had when it began.
    uint32_t threads = 0;
};

inline void put(Writer& w, const CompiledCode& c) {
    w.u32(c.number);
    w.u8(c.ok);
    w.u8(c.damaged);
    w.str(c.diagnostics);
    w.str(c.source);
    w.str(c.start);
    w.var(c.records.size());
    for (const Record& r : c.records) {
        w.str(r.cxx_name);
        dv::board_process::put_desc(w, r.desc);
    }
    put_bytes(w, c.object);
    put_bytes(w, c.library);
    w.put(c.stamps);
    w.u32(c.threads);
}

inline CompiledCode get_code(Reader& r) {
    CompiledCode c;
    c.number = r.u32();
    c.ok = r.u8() != 0;
    c.damaged = r.u8() != 0;
    c.diagnostics = r.str();
    c.source = r.str();
    c.start = r.str();
    c.records.resize(size_t(r.var()));
    for (Record& rec : c.records) {
        rec.cxx_name = r.str();
        rec.desc = dv::board_process::get_desc(r);
    }
    c.object = get_bytes(r);
    c.library = get_bytes(r);
    c.stamps = r.get<Stamps>();
    c.threads = r.u32();
    return c;
}

// With what it defines, which only the compiling process needs.
inline void put_with_names(Writer& w, const CompiledCode& c) {
    put(w, c);
    put_all(w, c.strong);
    put_all(w, c.weak);
}
inline CompiledCode get_with_names(Reader& r) {
    CompiledCode c = get_code(r);
    c.strong = get_all(r);
    c.weak = get_all(r);
    return c;
}

[[noreturn]] inline void fail(const std::string& why) {
    std::fprintf(stderr, "%s\n", why.c_str());
    std::_Exit(1);
}

} // namespace code
