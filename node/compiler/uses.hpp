#pragma once
#include <clang/AST/Decl.h>
#include <llvm/ADT/SmallVector.h>

#include <string>
#include <vector>

#include "compiler/code.hpp"

// What snippets mean to each other by name, read off what Clang parsed.
namespace dv::compiler {

// What a name means to code after a snippet: a declaration of the snippet's, or of a namespace it opened with a using-directive.
llvm::SmallVector<clang::NamedDecl*, 4> declarations_of(const clang::NamespaceDecl* snippet, clang::DeclarationName name);
// Every name that means something so.
std::vector<std::string> names_declared(const clang::NamespaceDecl* snippet);
// The snippet's using-directives for namespaces that aren't agents' own.
std::vector<Line> directives_in(const clang::NamespaceDecl* snippet);
// Clang also looks up a name it is about to declare: leaves only the names the snippet uses.
void leave_only_used(clang::NamespaceDecl* snippet, std::vector<Use>& found);

} // namespace dv::compiler
