#pragma once
#include <clang/AST/ASTContext.h>
#include <clang/AST/DeclBase.h>

#include <vector>

#include "compiler/code.hpp"

namespace dv::compiler {

// The structs defined in `scope` that can be components, laid out by the compiler, each with its place in the text Clang was given.
std::vector<Record> records_in(const clang::ASTContext& context, const clang::DeclContext* scope);

} // namespace dv::compiler
