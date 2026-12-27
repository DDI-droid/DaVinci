#pragma once
#include <string>
#include <string_view>
#include <vector>

#include "compiler/code.hpp"

// The side that runs agents' compiled C++. It holds no LLVM.
namespace dv::compiler {

// This program and the libraries it uses, for the compiler's Settings::exports.
std::vector<std::string> exporting_files();

// This build of this program, as its linker marked it, and what is special about the processor. Code compiled for another doesn't count.
std::string build();

// Makes compiled code part of this process, in the order it was compiled.
class Loader {
public:
    Loader();

    struct Started {
        bool ok = false;
        // Why it couldn't be loaded, or what it threw.
        std::string what;
    };
    // Loads the code and runs its top-level code; if that throws, nothing later can use the code's names.
    Started start(const Code& code);
    // The address of something started code or the program defined, such as an extern "C" function; null when there is none.
    void* symbol(std::string_view name) const;
};

} // namespace dv::compiler
