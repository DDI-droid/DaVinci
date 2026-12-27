#include "compiler/layout.hpp"

#include <clang/AST/Decl.h>
#include <clang/AST/DeclCXX.h>
#include <clang/AST/RecordLayout.h>
#include <clang/Basic/SourceManager.h>
#include <clang/Lex/Lexer.h>

#include <algorithm>
#include <optional>

#include "compiler/text.hpp"

namespace dv::compiler {

namespace {

// Kinds by size and signedness, as the host's reflection classifies them; plain char is always I8.
std::optional<Scalar> scalar_of(const clang::ASTContext& c, clang::QualType t) {
    t = t.getCanonicalType().getUnqualifiedType();
    if (auto* e = t->getAs<clang::EnumType>()) t = e->getDecl()->getIntegerType().getCanonicalType();
    if (auto* b = t->getAs<clang::BuiltinType>()) {
        uint64_t bytes = c.getTypeSizeInChars(t).getQuantity();
        switch (b->getKind()) {
        case clang::BuiltinType::Float: return Scalar::F32;
        case clang::BuiltinType::Double: return Scalar::F64;
        case clang::BuiltinType::Bool: return Scalar::Bool;
        case clang::BuiltinType::Char_S:
        case clang::BuiltinType::Char_U: return Scalar::I8;
        default: break;
        }
        if (!b->isInteger()) return std::nullopt;
        bool sign = b->isSignedInteger();
        switch (bytes) {
        case 1: return sign ? Scalar::I8 : Scalar::U8;
        case 2: return sign ? Scalar::I16 : Scalar::U16;
        case 4: return sign ? Scalar::I32 : Scalar::U32;
        case 8: return sign ? Scalar::I64 : Scalar::U64;
        default: return std::nullopt;
        }
    }
    if (auto* r = t->getAsRecordDecl()) {
        std::string q = r->getQualifiedNameAsString();
        if (q == "dv::Id") return Scalar::Id;
        if (q == "dv::Hash128") return Scalar::Hash128;
    }
    return std::nullopt;
}

// A record's fields named as DV_FIELDS names them: nested structs flattened as "a.b", one with base classes as bytes, scalar arrays counted.
class LayoutReader {
public:
    explicit LayoutReader(const clang::ASTContext& c) : c_(c) {}

    void fields(const clang::RecordDecl* rd, const std::string& prefix, uint32_t base, std::vector<FieldDesc>& out) const {
        const clang::ASTRecordLayout& l = c_.getASTRecordLayout(rd);
        for (const clang::FieldDecl* f : rd->fields()) {
            uint32_t off = base + uint32_t(c_.toCharUnitsFromBits(int64_t(l.getFieldOffset(f->getFieldIndex()))).getQuantity());
            member(f->getType(), prefix + f->getNameAsString(), off, out);
        }
    }

private:
    uint32_t size_of(clang::QualType t) const { return uint32_t(c_.getTypeSizeInChars(t).getQuantity()); }

    void member(clang::QualType t, const std::string& name, uint32_t off, std::vector<FieldDesc>& out) const {
        if (c_.getAsConstantArrayType(t)) {
            clang::QualType e = c_.getBaseElementType(t);
            uint32_t n = uint32_t(size_of(t) / std::max<uint32_t>(1, size_of(e)));
            if (auto k = scalar_of(c_, e)) out.push_back({name, off, size_of(e), n, *k});
            else out.push_back({name, off, size_of(t), 1, Scalar::Bytes});
            return;
        }
        if (auto k = scalar_of(c_, t)) {
            out.push_back({name, off, size_of(t), 1, *k});
            return;
        }
        if (const clang::CXXRecordDecl* r = t->getAsCXXRecordDecl(); r && r->isCompleteDefinition() && !r->isUnion() && r->getNumBases() == 0) {
            fields(r, name + ".", off, out);
            return;
        }
        out.push_back({name, off, size_of(t), 1, Scalar::Bytes});
    }

    const clang::ASTContext& c_;
};

// A struct can be a component when it is plain data: complete, named, trivially copyable, standard layout.
bool component_candidate(const clang::CXXRecordDecl* rd) {
    if (!rd->isCompleteDefinition() || rd->isImplicit() || rd->isLambda() || rd->isUnion() || rd->isDependentType()) return false;
    if (rd->getName().empty() || !rd->isTriviallyCopyable() || !rd->isStandardLayout()) return false;
    for (const clang::FieldDecl* f : rd->fields())
        if (f->isBitField()) return false;
    return true;
}

TypeDesc describe_record(const clang::ASTContext& c, const clang::CXXRecordDecl* rd) {
    TypeDesc d;
    d.name = without_session(rd->getQualifiedNameAsString());
    const clang::SourceManager& sm = c.getSourceManager();
    d.source = clang::Lexer::getSourceText(sm.getExpansionRange(rd->getSourceRange()), sm, c.getLangOpts()).str();
    if (rd->isEmpty()) {
        d.size = 0;
        d.align = 1;
        d.flags |= kTypeTag;
        return d;
    }
    const clang::ASTRecordLayout& l = c.getASTRecordLayout(rd);
    d.size = uint32_t(l.getSize().getQuantity());
    d.align = uint32_t(l.getAlignment().getQuantity());
    LayoutReader(c).fields(rd, "", 0, d.fields);
    return d;
}

void collect_records(const clang::ASTContext& c, const clang::DeclContext* dc, std::vector<Record>& out) {
    for (const clang::Decl* d : dc->decls()) {
        if (auto* ns = llvm::dyn_cast<clang::NamespaceDecl>(d)) {
            collect_records(c, ns, out);
            continue;
        }
        auto* rd = llvm::dyn_cast<clang::CXXRecordDecl>(d);
        if (!rd || !rd->isCompleteDefinition()) continue;
        if (component_candidate(rd)) out.push_back({rd->getQualifiedNameAsString(), describe_record(c, rd)});
        collect_records(c, rd, out);
    }
}

} // namespace

std::vector<Record> records_in(const clang::ASTContext& context, const clang::DeclContext* scope) {
    std::vector<Record> all;
    collect_records(context, scope, all);
    return all;
}

} // namespace dv::compiler
