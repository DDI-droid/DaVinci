#pragma once
#include <clang/Frontend/CompilerInstance.h>
#include <llvm/ADT/StringSet.h>
#include <llvm/IR/Module.h>

#include <memory>
#include <string>
#include <vector>

#include "compiler/code.hpp"
#include "compiler/names.hpp"

namespace dv::compiler {

// Shares by name the snippet's variables this part made, vtables too, with all other parts, and adds the names to `made`.
void share_variables(llvm::Module& part, llvm::StringSet<>& made);

// Makes a snippet's shared library (code.library, .start, .functions and .names) from the modules Clang parsed it into; `needed` gets what neither it nor the program defines. The problem, or empty.
std::string make_library(clang::CompilerInstance& ci, std::vector<std::unique_ptr<llvm::Module>> parts, const Names& names, Code& code,
                         std::vector<std::string>* needed);

// Files in memory: by which path to open one, and what is in it.
std::string path_of(int file);
std::vector<std::byte> bytes_in(int file);
// lld, inside this process, as the program that args[0] names; it writes to `file`. The problem, or empty.
std::string run_lld(const std::vector<const char*>& args, int file);

} // namespace dv::compiler
