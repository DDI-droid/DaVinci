#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "davinci/store.hpp"

namespace dv::agent {

struct EngineOptions {
    // Clang's own headers, and DaVinci's.
    std::string resource_dir;
    std::vector<std::string> include_dirs;
    // The doc: Clang-REPL at -O2.
    std::string optimize = "-O2";
};

// Where this build's Clang and DaVinci headers are.
EngineOptions default_engine_options();

// A struct a snippet defined that can be a component: its C++ name as the compiler spells it (in the session's
// namespaces), and its layout, named as the agent wrote it, with its definition as the source.
struct Record {
    std::string cxx_name;
    TypeDesc desc;
};

// What compiling one snippet did.
struct Compiled {
    bool ok = false;
    // Clang's errors and warnings, as Clang prints them.
    std::string diagnostics;
    // The failure reached Clang, so the session is no longer what a reload would make: it must be renewed.
    bool damaged = false;
    // Structs the snippet defined that can be components, laid out by the compiler.
    std::vector<Record> records;
};

// One Clang-REPL session at -O2 for the life of its process; each snippet nests in the last, so redefinitions hide.
class Engine {
public:
    virtual ~Engine() = default;
    // Compiles and links one snippet and runs its top-level code; a failure may damage the session (Compiled::damaged).
    virtual Compiled compile(std::string_view source) = 0;
    // The address of a symbol the session defined, such as an extern "C" function; null when there is none.
    virtual void* symbol(std::string_view name) = 0;
    // Snippets that compiled.
    virtual uint32_t snippets() const = 0;
};

// The entry point the engine library exports.
using MakeEngine = Engine* (*)(const EngineOptions& options, std::string* error);
constexpr const char* kMakeEngine = "dv_make_engine";

// Loads the Clang engine library at `path` and starts a session; null with the reason in `error`.
std::unique_ptr<Engine> load_engine(const std::string& path, const EngineOptions& options, std::string* error);

// The engine library next to this process's executable.
std::string engine_beside_executable();

} // namespace dv::agent
