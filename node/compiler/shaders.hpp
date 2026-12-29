#pragma once
#include <clang/AST/ASTContext.h>
#include <clang/AST/Decl.h>
#include <clang/AST/Expr.h>

#include <vector>

#include "compiler/compiler.hpp"

namespace dv::compiler {

// The string literal an argument is, or that the variable it names was made with; null when it's neither.
const clang::StringLiteral* literal_of(const clang::Expr* argument);

// The Slang that this part of the code gives dv::code_process::shader(), each text once. One the compiler can't see is an error there.
std::vector<ShaderSource> shaders_in(clang::ASTContext& context, const clang::TranslationUnitDecl* part);

} // namespace dv::compiler
