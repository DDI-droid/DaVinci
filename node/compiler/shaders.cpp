#include "compiler/shaders.hpp"

#include <clang/AST/RecursiveASTVisitor.h>
#include <clang/Basic/Diagnostic.h>
#include <clang/Basic/SourceManager.h>

#include <algorithm>

namespace dv::compiler {

namespace {

constexpr llvm::StringRef kShader = "shader", kWholeName = "dv::code_process::shader";

// The string literal an argument is, or that the variable it names was made with.
const clang::StringLiteral* literal_of(const clang::Expr* argument) {
    const clang::Expr* e = argument->IgnoreParenImpCasts();
    if (const auto* name = llvm::dyn_cast<clang::DeclRefExpr>(e))
        if (const auto* variable = llvm::dyn_cast<clang::VarDecl>(name->getDecl()); variable && variable->getAnyInitializer())
            e = variable->getAnyInitializer()->IgnoreParenImpCasts();
    return llvm::dyn_cast<clang::StringLiteral>(e);
}

class Finder : public clang::RecursiveASTVisitor<Finder> {
public:
    explicit Finder(clang::ASTContext& context) : context_(context) {}

    bool shouldVisitTemplateInstantiations() const { return true; }

    bool VisitCallExpr(clang::CallExpr* call) {
        const clang::FunctionDecl* f = call->getDirectCallee();
        if (!f || !f->getIdentifier() || f->getName() != kShader || f->getQualifiedNameAsString() != kWholeName) return true;
        const clang::Expr* argument = call->getArg(1);
        if (const clang::StringLiteral* slang = literal_of(argument)) add(slang);
        else refuse(argument);
        return true;
    }

    std::vector<ShaderSource> found;

private:
    void add(const clang::StringLiteral* slang) {
        const std::string text = slang->getString().str();
        if (std::any_of(found.begin(), found.end(), [&](const ShaderSource& s) { return s.text == text; })) return;
        const clang::PresumedLoc at = context_.getSourceManager().getPresumedLoc(slang->getBeginLoc());
        found.push_back({text, at.getFilename(), at.getLine()});
    }

    void refuse(const clang::Expr* argument) {
        clang::DiagnosticsEngine& messages = context_.getDiagnostics();
        messages.Report(argument->getBeginLoc(), messages.getCustomDiagID(clang::DiagnosticsEngine::Error,
                                                                          "shader() needs its Slang as a string literal, or as a variable made with one, "
                                                                          "because it is compiled together with this code"));
    }

    clang::ASTContext& context_;
};

} // namespace

std::vector<ShaderSource> shaders_in(clang::ASTContext& context, const clang::TranslationUnitDecl* part) {
    Finder finder(context);
    finder.TraverseDecl(const_cast<clang::TranslationUnitDecl*>(part));
    return std::move(finder.found);
}

} // namespace dv::compiler
