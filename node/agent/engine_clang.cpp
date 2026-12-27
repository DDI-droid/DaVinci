// The Clang-REPL engine, built separately so the code process loads LLVM only after mapping the world.
#include <clang/AST/ASTContext.h>
#include <clang/AST/Decl.h>
#include <clang/AST/DeclCXX.h>
#include <clang/AST/RecordLayout.h>
#include <clang/Frontend/CompilerInstance.h>
#include <clang/Frontend/TextDiagnosticPrinter.h>
#include <clang/Interpreter/Interpreter.h>
#include <clang/Lex/Lexer.h>
#include <llvm/Demangle/Demangle.h>
#include <llvm/ExecutionEngine/Orc/LLJIT.h>
#include <llvm/IR/Module.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/Support/raw_ostream.h>

#include <algorithm>
#include <mutex>
#include <optional>
#if defined(__aarch64__)
#include <sys/auxv.h>
#endif

#include "agent/engine.hpp"

namespace dv::code_process {

namespace {

// Every snippet's declarations sit under this namespace, one nested namespace per snippet.
constexpr std::string_view kSessionNs = "__dv";
constexpr char kSnippetPrefix = 's';
constexpr std::string_view kIncludeDirective = "#include";

std::string_view trimmed(std::string_view line) {
    size_t at = line.find_first_not_of(" \t\r");
    return at == std::string_view::npos ? std::string_view{} : line.substr(at);
}

bool is_include(std::string_view line) { return trimmed(line).starts_with(kIncludeDirective); }

bool is_blank_or_comment(std::string_view line) {
    std::string_view t = trimmed(line);
    return t.empty() || t.starts_with("//");
}

// #include lines go to global scope; the rest keeps its line numbers with blank lines in their place.
struct Split {
    std::string includes, body, error;
};

// Only the #include lines that lead the snippet move, so no #if or #define around one changes what it means.
Split split_includes(std::string_view src, uint32_t number) {
    Split s;
    bool leading = true;
    for (uint32_t line_no = 1; !src.empty(); ++line_no) {
        size_t nl = src.find('\n');
        std::string_view line = src.substr(0, nl);
        src = nl == std::string_view::npos ? std::string_view{} : src.substr(nl + 1);
        leading = leading && (is_include(line) || is_blank_or_comment(line));
        if (is_include(line) && !leading) {
            s.error = "snippet-" + std::to_string(number) + ":" + std::to_string(line_no) +
                      ": #include lines go at the top of a snippet, before any code or other directive\n";
            return s;
        }
        if (is_include(line)) {
            s.includes.append(line).push_back('\n');
            s.body.push_back('\n');
        } else {
            s.body.append(line).push_back('\n');
        }
    }
    return s;
}

// The session's own namespaces, `__dv::s1::s2::`, left out of a name.
std::string without_session(std::string_view name) {
    std::string out;
    size_t i = 0;
    while (i < name.size()) {
        if (name.substr(i).starts_with(kSessionNs) && name.substr(i + kSessionNs.size()).starts_with("::")) {
            size_t j = i + kSessionNs.size() + 2;
            for (;;) {
                size_t k = j;
                if (k < name.size() && name[k] == kSnippetPrefix) {
                    ++k;
                    while (k < name.size() && std::isdigit(static_cast<unsigned char>(name[k]))) ++k;
                }
                if (k > j + 1 && name.substr(k).starts_with("::")) j = k + 2;
                else break;
            }
            i = j;
            continue;
        }
        out.push_back(name[i++]);
    }
    return out;
}

// Mangled names demangled, session namespaces left out, so messages name what the agent wrote.
std::string readable(std::string_view text) {
    std::string out;
    size_t i = 0;
    while (i < text.size()) {
        bool starts = text.substr(i).starts_with("_Z") && (i == 0 || !std::isalnum(static_cast<unsigned char>(text[i - 1])));
        if (!starts) {
            out.push_back(text[i++]);
            continue;
        }
        size_t j = i;
        while (j < text.size() && (std::isalnum(static_cast<unsigned char>(text[j])) || text[j] == '_' || text[j] == '.' || text[j] == '$')) ++j;
        out += llvm::demangle(std::string(text.substr(i, j - i)));
        i = j;
    }
    return without_session(out);
}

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

// A top-level statement's place in the snippet's body: where it starts, and where it ends, its ';' included.
struct StatementSpan {
    size_t begin, end;
};

void collect_statements(const clang::DeclContext* dc, std::vector<const clang::TopLevelStmtDecl*>& out) {
    for (const clang::Decl* d : dc->decls()) {
        if (auto* ns = llvm::dyn_cast<clang::NamespaceDecl>(d)) collect_statements(ns, out);
        else if (auto* st = llvm::dyn_cast<clang::TopLevelStmtDecl>(d)) out.push_back(st);
    }
}

// Clang 18 runs a top-level statement only at global scope; inside the snippet's namespace it would never run.
std::vector<StatementSpan> top_level_statements(const clang::CompilerInstance& ci, const clang::DeclContext* tu, size_t body_at,
                                                std::string_view body) {
    std::vector<const clang::TopLevelStmtDecl*> found;
    collect_statements(tu, found);
    const clang::SourceManager& sm = ci.getSourceManager();
    std::vector<StatementSpan> spans;
    for (const clang::TopLevelStmtDecl* st : found) {
        clang::SourceLocation b = sm.getExpansionLoc(st->getBeginLoc());
        clang::SourceLocation e = clang::Lexer::getLocForEndOfToken(sm.getExpansionLoc(st->getEndLoc()), 0, sm, ci.getLangOpts());
        size_t begin = sm.getFileOffset(b), end = sm.getFileOffset(e);
        if (begin < body_at || end < begin || end - body_at > body.size()) continue;
        begin -= body_at;
        end -= body_at;
        size_t semi = body.find_first_not_of(" \t\r\n", end);
        if (semi != std::string_view::npos && body[semi] == ';') end = semi + 1;
        spans.push_back({begin, end});
    }
    std::sort(spans.begin(), spans.end(), [](const StatementSpan& a, const StatementSpan& b) { return a.begin < b.begin; });
    return spans;
}

// The statements alone, each an initializer on its own lines, blank lines kept so diagnostics keep their line numbers.
std::string statements_as_initializers(std::string_view body, const std::vector<StatementSpan>& spans) {
    std::string out;
    size_t at = 0, n = 0;
    for (const StatementSpan& sp : spans) {
        for (char c : body.substr(at, sp.begin - at))
            if (c == '\n') out.push_back('\n');
        out += "[[maybe_unused]] static const int dv_statement_" + std::to_string(n++) + " = ([] { ";
        out.append(body.substr(sp.begin, sp.end - sp.begin));
        out += " }(), 0);";
        at = sp.end;
    }
    return out;
}

// On arm64, atomics inline (LSE where the CPU has it): outline atomics call helpers in libgcc the process does not export.
std::vector<std::string> target_args() {
#if defined(__aarch64__)
    std::vector<std::string> a = {"-mno-outline-atomics"};
    if (getauxval(AT_HWCAP) & HWCAP_ATOMICS) a.push_back("-march=armv8-a+lse");
    return a;
#else
    return {};
#endif
}

// The C++ library's, C library's and kernel's headers carried beside Clang's own replace the machine's; without them Clang finds the machine's.
std::vector<std::string> library_header_args(const std::string& resource_dir) {
    const std::string headers = resource_dir + "/../";
    if (!llvm::sys::fs::is_directory(headers + "c++")) return {};
    return {"-nostdlibinc", "-isystem", headers + "c++", "-isystem", headers + "c++/backward", "-idirafter", headers + "c"};
}

void init_llvm() {
    static std::once_flag once;
    std::call_once(once, [] {
        llvm::InitializeNativeTarget();
        llvm::InitializeNativeTargetAsmPrinter();
        llvm::InitializeNativeTargetAsmParser();
    });
}

class ClangEngine final : public Engine {
public:
    bool start(const EngineOptions& o, std::string* error) {
        init_llvm();
        std::vector<std::string> args = {"-std=c++20", o.optimize, "-resource-dir", o.resource_dir};
        for (std::string& a : target_args()) args.push_back(std::move(a));
        for (std::string& a : library_header_args(o.resource_dir)) args.push_back(std::move(a));
        for (const std::string& dir : o.include_dirs) {
            args.push_back("-I");
            args.push_back(dir);
        }
        std::vector<const char*> argv;
        for (const std::string& a : args) argv.push_back(a.c_str());
        clang::IncrementalCompilerBuilder builder;
        builder.SetCompilerArgs(argv);
        auto ci = builder.CreateCpp();
        if (!ci) return fail(ci.takeError(), error);
        (*ci)->getDiagnostics().setClient(new clang::TextDiagnosticPrinter(diag_os_, &(*ci)->getDiagnosticOpts()), true);
        auto in = clang::Interpreter::create(std::move(*ci));
        if (!in) return fail(in.takeError(), error);
        interp_ = std::move(*in);
        auto jit = interp_->getExecutionEngine();
        if (!jit) return fail(jit.takeError(), error);
        jit->getExecutionSession().setErrorReporter([this](llvm::Error e) { diag_os_ << llvm::toString(std::move(e)) << '\n'; });
        return true;
    }

    Compiled compile(std::string_view source) override {
        Compiled r;
        diag_.clear();
        uint32_t number = next_++;
        Split s = split_includes(source, number);
        if (!s.error.empty()) {
            r.diagnostics = s.error;
            return r;
        }
        // From here a failure leaves the session as no reload would (Clang 18 keeps headers, loses reopened namespaces).
        r.damaged = true;
        if (!s.includes.empty())
            if (llvm::Error e = run(s.includes)) return failed(std::move(e), r);
        std::string ns = path_ + "::" + kSnippetPrefix + std::to_string(number);
        std::string head = "namespace " + ns + " {\n#line 1 \"snippet-" + std::to_string(number) + "\"\n";
        auto ptu = interp_->Parse(head + s.body + "\n}\n");
        if (!ptu) return failed(ptu.takeError(), r);
        std::vector<StatementSpan> stmts = top_level_statements(*interp_->getCompilerInstance(), ptu->TUPart, head.size(), s.body);
        collect_records(interp_->getCompilerInstance()->getASTContext(), ptu->TUPart, r.records);
        std::string anchor = first_definition(ptu->TheModule.get());
        llvm::Error e = interp_->Execute(*ptu);
        if (!e && !anchor.empty()) e = linked(anchor);
        // The statements run after the snippet's declarations and initializers, in order, as a second input.
        if (!e && !stmts.empty()) e = run(head + statements_as_initializers(s.body, stmts) + "\n}\n");
        if (e) {
            r.records.clear();
            return failed(std::move(e), r);
        }
        path_ = ns;
        ++snippets_;
        r.ok = true;
        r.damaged = false;
        r.diagnostics = readable(diag_);
        return r;
    }

    void* symbol(std::string_view name) override {
        auto a = interp_->getSymbolAddress(llvm::StringRef(name.data(), name.size()));
        if (!a) {
            llvm::consumeError(a.takeError());
            return nullptr;
        }
        return a->toPtr<void*>();
    }

    uint32_t snippets() const override { return snippets_; }

private:
    // A symbol the snippet defines, which the JIT can look up; none when it defines nothing outside itself.
    static std::string first_definition(llvm::Module* m) {
        if (!m) return {};
        for (llvm::GlobalValue& g : m->global_values())
            if (!g.isDeclaration() && !g.hasLocalLinkage() && g.hasName()) return g.getName().str();
        return {};
    }

    // Links the whole module now, on this thread: a missing symbol is this snippet's error, and no call waits on codegen.
    llvm::Error linked(const std::string& anchor) {
        auto a = interp_->getSymbolAddress(anchor);
        return a ? llvm::Error::success() : a.takeError();
    }

    // Parses and runs one input.
    llvm::Error run(const std::string& code) {
        auto ptu = interp_->Parse(code);
        if (!ptu) return ptu.takeError();
        return interp_->Execute(*ptu);
    }

    bool fail(llvm::Error e, std::string* error) {
        if (error) *error = "Clang-REPL: " + llvm::toString(std::move(e)) + (diag_.empty() ? "" : "\n" + diag_);
        return false;
    }

    // Clang's own messages, and the error's when it adds something, such as a link that found no symbol.
    Compiled& failed(llvm::Error e, Compiled& r) {
        static constexpr std::string_view kParseFailed = "Parsing failed.";
        std::string why = llvm::toString(std::move(e));
        r.diagnostics = readable(why == kParseFailed && !diag_.empty() ? diag_ : diag_ + why + "\n");
        return r;
    }

    std::string diag_;
    llvm::raw_string_ostream diag_os_{diag_};
    std::unique_ptr<clang::Interpreter> interp_;
    std::string path_{kSessionNs};
    uint32_t next_ = 1, snippets_ = 0;
};

} // namespace

} // namespace dv::code_process

extern "C" __attribute__((visibility("default"))) dv::code_process::Engine* dv_make_engine(const dv::code_process::EngineOptions& options, std::string* error) {
    auto e = std::make_unique<dv::code_process::ClangEngine>();
    if (!e->start(options, error)) return nullptr;
    return e.release();
}
