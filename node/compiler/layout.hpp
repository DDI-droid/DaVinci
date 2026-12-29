#pragma once
#include <clang/AST/ASTContext.h>
#include <clang/AST/DeclBase.h>
#include <clang/AST/DeclCXX.h>

#include <vector>

#include "compiler/code.hpp"

namespace dv::compiler {

// The structs defined in `scope` that can be components, laid out by the compiler, each with its place in the text Clang was given.
std::vector<Record> records_in(const clang::ASTContext& context, const clang::DeclContext* scope);

// One of them as a component.
TypeDesc describe(const clang::ASTContext& context, const clang::CXXRecordDecl* record);

} // namespace dv::compiler
