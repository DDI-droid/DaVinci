#pragma once
#include <memory>
#include <string>

#include "code.hpp"

namespace code {

// Makes compiled code runnable in this process.
class Loader {
public:
    using Start = void();
    virtual ~Loader() = default;
    // The function that runs the snippet's top-level code; null with the reason in `error`.
    virtual Start* load(CompiledCode& code, std::string* error) = 0;
    // The code loaded last has started, so later code may use what it defines.
    virtual void started() {}
    virtual void* symbol(const std::string& name) = 0;
};

std::unique_ptr<Loader> library_loader();
// Today's engine at `path`, compiling in this process.
std::unique_ptr<Loader> today_loader(const std::string& path);

// What the library holding the ORC loader exports, so a process that doesn't use it carries no LLVM.
using MakeLoader = Loader* (*)();
constexpr const char* kMakeLoader = "dv_make_loader";
// Set for a process that shows what LLVM's linker does by itself.
constexpr const char* kLlvmAsItIs = "DV_LLVM_AS_IT_IS";

} // namespace code
