#include "compiler/uses.hpp"

#include <clang/AST/ASTConcept.h>
#include <clang/AST/DeclCXX.h>
#include <clang/AST/DeclLookups.h>
#include <clang/AST/ExprCXX.h>
#include <clang/AST/RecursiveASTVisitor.h>
#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/ADT/StringSet.h>

#include <functional>
#include <set>

namespace dv::compiler {

namespace {

bool agents_own(const clang::NamespaceDecl* space) { return llvm::StringRef(space->getQualifiedNameAsString()).starts_with(kSessionNs); }

using Seen = llvm::SmallPtrSet<const clang::DeclContext*, 4>;

// The snippet's namespace, then agents' namespaces it opened, until `look` has found what it wants.
bool through_opened(const clang::DeclContext* in, const std::function<bool(const clang::DeclContext*)>& look, Seen& seen) {
    if (!seen.insert(in->getPrimaryContext()).second) return false;
    if (look(in)) return true;
    for (const clang::UsingDirectiveDecl* u : in->using_directives())
        if (agents_own(u->getNominatedNamespace()) && through_opened(u->getNominatedNamespace(), look, seen)) return true;
    return false;
}

// The names a snippet declares anywhere in it, and those it refers to that are declared outside it.
class NamesIn : public clang::RecursiveASTVisitor<NamesIn> {
public:
    explicit NamesIn(const clang::NamespaceDecl* snippet) : snippet_(snippet) {}
    llvm::StringSet<> own, referred;

    bool VisitNamedDecl(clang::NamedDecl* d) {
        own.insert(d->getDeclName().getAsString());
        return true;
    }
    bool VisitDeclRefExpr(clang::DeclRefExpr* e) { return refer(e->getFoundDecl()); }
    bool VisitOverloadExpr(clang::OverloadExpr* e) {
        for (const clang::NamedDecl* d : e->decls()) refer(d);
        return true;
    }
    bool VisitTypeLoc(clang::TypeLoc at) {
        const clang::Type* t = at.getTypePtr();
        if (const auto* tag = llvm::dyn_cast<clang::TagType>(t)) return refer(tag->getDecl());
        if (const auto* alias = llvm::dyn_cast<clang::TypedefType>(t)) return refer(alias->getDecl());
        if (const auto* from = llvm::dyn_cast<clang::UsingType>(t)) return refer(from->getFoundDecl());
        if (const auto* made = llvm::dyn_cast<clang::TemplateSpecializationType>(t)) return refer(made->getTemplateName().getAsTemplateDecl());
        if (const auto* deduced = llvm::dyn_cast<clang::DeducedTemplateSpecializationType>(t)) return refer(deduced->getTemplateName().getAsTemplateDecl());
        return true;
    }
    bool VisitUsingDirectiveDecl(clang::UsingDirectiveDecl* d) { return refer(d->getNominatedNamespaceAsWritten()); }
    bool VisitNamespaceAliasDecl(clang::NamespaceAliasDecl* d) { return refer(d->getAliasedNamespace()); }
    bool VisitConceptReference(clang::ConceptReference* c) { return refer(c->getNamedConcept()); }
    bool TraverseTemplateName(clang::TemplateName name) {
        refer(name.getAsTemplateDecl());
        return RecursiveASTVisitor::TraverseTemplateName(name);
    }
    bool TraverseNestedNameSpecifierLoc(clang::NestedNameSpecifierLoc at) {
        if (const clang::NestedNameSpecifier* s = at.getNestedNameSpecifier()) {
            refer(s->getAsNamespace());
            refer(s->getAsNamespaceAlias());
        }
        return RecursiveASTVisitor::TraverseNestedNameSpecifierLoc(at);
    }

private:
    // Always true, so that the visit goes on.
    bool refer(const clang::NamedDecl* d) {
        if (d && !snippet_->Encloses(d->getDeclContext())) referred.insert(d->getDeclName().getAsString());
        return true;
    }

    const clang::NamespaceDecl* snippet_;
};

} // namespace

llvm::SmallVector<clang::NamedDecl*, 4> declarations_of(const clang::NamespaceDecl* snippet, clang::DeclarationName name) {
    llvm::SmallVector<clang::NamedDecl*, 4> found;
    Seen seen;
    const auto look = [&](const clang::DeclContext* in) {
        for (clang::NamedDecl* d : in->lookup(name)) found.push_back(d);
        return !found.empty();
    };
    through_opened(snippet, look, seen);
    return found;
}

std::vector<std::string> names_declared(const clang::NamespaceDecl* snippet) {
    std::set<std::string> names;
    Seen seen;
    const auto look = [&](const clang::DeclContext* in) {
        const clang::DeclContext::lookups_range all = in->lookups();
        for (auto each = all.begin(); each != all.end(); ++each) {
            const clang::DeclarationName name = each.getLookupName();
            if (name != clang::DeclarationName::getUsingDirectiveName()) names.insert(name.getAsString());
        }
        return false;
    };
    through_opened(snippet, look, seen);
    return {names.begin(), names.end()};
}

std::vector<Line> directives_in(const clang::NamespaceDecl* snippet) {
    std::vector<Line> lines;
    Seen seen;
    const auto look = [&](const clang::DeclContext* in) {
        for (const clang::UsingDirectiveDecl* u : in->using_directives()) {
            if (agents_own(u->getNominatedNamespace())) continue;
            const std::string text = "using namespace ::" + u->getNominatedNamespace()->getQualifiedNameAsString() + ";";
            lines.push_back({text, text});
        }
        return false;
    };
    through_opened(snippet, look, seen);
    return lines;
}

void leave_only_used(clang::NamespaceDecl* snippet, std::vector<Use>& found) {
    NamesIn names(snippet);
    names.TraverseDecl(snippet);
    std::erase_if(found, [&](const Use& u) { return names.own.contains(u.name) && !names.referred.contains(u.name); });
}

} // namespace dv::compiler
