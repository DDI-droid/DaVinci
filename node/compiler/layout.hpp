#pragma once
#include <clang/AST/ASTContext.h>
#include <clang/AST/DeclBase.h>

#include <vector>

#include "compiler/code.hpp"

namespace dv::compiler {

// The structs defined in `scope` that can be components, laid out by the compiler.
std::vector<Record> records_in(const clang::ASTContext& context, const clang::DeclContext* scope);

} // namespace dv::compiler
