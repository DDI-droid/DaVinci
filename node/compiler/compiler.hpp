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

// A component on the board, and its layout_hash there.
struct Component {
    std::string name;
    uint64_t layout = 0;
};

// Earlier code that doesn't fit what it uses any more, and what Clang says of it.
struct Unfit {
    uint32_t id = 0;
    std::string diagnostics;
};

// What compiling one snippet did.
struct Compiled {
    bool ok = false;
    // Clang's errors and warnings, as Clang prints them.
    std::string diagnostics;
    Code code;
    // Earlier snippets compiled again because it uses them, which start before it; without a library they don't start.
    std::vector<Code> first;
    // The board's components it gives other fields.
    std::vector<std::string> changed;
    std::vector<Unfit> unfit;
    // The compiler can't take in code from before, so nothing compiles any more.
    bool lost = false;
};

struct Again {
    std::vector<Code> codes;
    std::vector<Unfit> unfit;
};

class Names;
class Session;

// One Clang-REPL session at -O2, used from one thread. It knows what each snippet uses of earlier ones; later definitions hide earlier ones.
class Compiler {
public:
    // Null with the reason in `error`.
    static std::unique_ptr<Compiler> open(const Settings& settings, std::string* error);
    ~Compiler();

    // Compiles one snippet, for a board with these components. It happens in a forked child, so whatever goes wrong there leaves the session as it was.
    Compiled compile(std::string_view source, const std::vector<Component>& components = {});
    // Compiles again those of these snippets that use something changed by what was compiled last, and those without a library.
    Again again(std::span<const uint32_t> ids);
    // Whether the code compiled last has started: only then can later code use its names. The problem, or empty.
    std::string started(bool ok);
    // Takes in code compiled before, oldest first. The problem, or empty; code with one stays out.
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
