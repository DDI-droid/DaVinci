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

// Makes a snippet's shared library from the modules Clang parsed it into: code.library, code.start, code.functions and code.names. The problem, or empty.
std::string make_library(clang::CompilerInstance& ci, std::vector<std::unique_ptr<llvm::Module>> parts, const Names& names, Code& code);

} // namespace dv::compiler
