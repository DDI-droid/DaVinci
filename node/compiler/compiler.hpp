#pragma once
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "compiler/child.hpp"
#include "compiler/code.hpp"

// The side that compiles agents' C++. It never runs any of it.
namespace dv::compiler {

struct Settings {
    // Clang's own headers, and DaVinci's.
    std::string resource_dir;
    std::vector<std::string> include_dirs;
    // The program that runs the code and the libraries it uses: agents' code may use what they export.
    std::vector<std::string> exports;
    // A compile that takes longer is given up.
    std::chrono::milliseconds deadline{30'000};
};

// What compiling one snippet did.
struct Compiled {
    bool ok = false;
    // Clang's errors and warnings, as Clang prints them.
    std::string diagnostics;
    Code code;
};

class Names;
class Session;

// One Clang-REPL session at -O2, used from one thread; each snippet nests in the last, so redefinitions hide.
class Compiler {
public:
    // Null with the reason in `error`.
    static std::unique_ptr<Compiler> open(const Settings& settings, std::string* error);
    ~Compiler();

    // Compiles one snippet in a forked child, so whatever goes wrong there leaves the session as it was.
    Compiled compile(std::string_view source);
    // Whether the code compiled last has started: only then can later code use its names. The problem, or empty.
    std::string started(bool ok);
    // Takes in code compiled before, oldest first. The problem, or empty; after one, open a new compiler.
    std::string know(std::span<const Code> earlier);

private:
    Compiler(std::unique_ptr<Names> names, std::unique_ptr<Session> session, std::chrono::milliseconds deadline);

    std::unique_ptr<Names> names_;
    std::unique_ptr<Session> session_;
    std::chrono::milliseconds deadline_;
    Child child_;
    uint32_t next_ = 1;
    // Compiled, and not yet known to have started.
    std::optional<Code> last_;
};

} // namespace dv::compiler
