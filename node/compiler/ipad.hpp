#pragma once
#include <clang/AST/ASTContext.h>
#include <clang/AST/Decl.h>

#include <string>
#include <vector>

#include "compiler/compiler.hpp"

// Agents' code once more, as WebAssembly, for what it puts into the trees of iPads.
namespace dv::compiler {

// A call that puts a system or an observer into the tree of a machine: its name there, what an iPad's own code calls for it, and its code.
struct IPadCall {
    std::string name, call, code;
};
// The calls in this part of the code, each name once. A name that the compiler can't see, or that stands for two codes, is an error there.
std::vector<IPadCall> ipad_calls_in(clang::ASTContext& context, const clang::TranslationUnitDecl* part);

// A snippet's #include lines, and the rest of it without its top-level statements, which are the main node's.
struct IPadText {
    std::string includes, body;
};
struct IPadPart {
    uint32_t number = 0;
    const IPadText* text = nullptr;
    const std::vector<Record>* defines = nullptr;
};

// Compiles a snippet, the last part, with those it uses. The problem, or empty.
std::string make_ipad_code(const Settings& settings, const std::vector<IPadPart>& parts, const std::vector<IPadCall>& calls, IPadCode& made);

} // namespace dv::compiler
