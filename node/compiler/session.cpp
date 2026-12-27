#include "compiler/session.hpp"

#include <clang/AST/ExternalASTSource.h>
#include <clang/AST/Mangle.h>
#include <clang/Basic/DiagnosticIDs.h>
#include <clang/Basic/SourceManager.h>
#include <clang/Frontend/CompilerInstance.h>
#include <clang/Frontend/TextDiagnosticPrinter.h>
#include <clang/Lex/Lexer.h>
#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/TargetSelect.h>

#include <algorithm>
#include <mutex>

#include "compiler/layout.hpp"
#include "compiler/library.hpp"

namespace dv::compiler {

namespace {

// What Clang says after the end of a snippet that isn't closed, again and again, and about the brace after one that closes too much.
constexpr std::string_view kPastTheEnd = "<<< inputs >>>:1:1: error:", kExtraBrace = "error: extraneous closing brace";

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

// On arm64, atomics inline (LSE where the CPU has it): outline atomics call helpers in libgcc the process does not export.
std::vector<std::string> target_args() {
#if defined(__aarch64__)
    std::vector<std::string> a = {"-mno-outline-atomics"};
    if (has_lse()) a.push_back("-march=armv8-a+lse");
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

} // namespace

// Clang's messages as text.
class Session::Messages final : public clang::TextDiagnosticPrinter {
public:
    using clang::TextDiagnosticPrinter::TextDiagnosticPrinter;
    std::function<void()> at_limit;

    void HandleDiagnostic(clang::DiagnosticsEngine::Level level, const clang::Diagnostic& message) override {
        clang::TextDiagnosticPrinter::HandleDiagnostic(level, message);
        if (message.getID() == clang::diag::fatal_too_many_errors && at_limit) at_limit();
    }
};

// Tells Clang which part makes a snippet's variable for all others: the one that declares it, or for a template's the first that uses it.
class Session::Variables final : public clang::ExternalASTSource {
public:
    // The names of all that the parts so far have made.
    llvm::StringSet<> made;

    ExtKind hasExternalDefinitions(const clang::Decl* d) override {
        const auto* v = llvm::dyn_cast<clang::VarDecl>(d);
        if (!v || !v->isFileVarDecl()) return EK_ReplyHazy;
        if (v->getTLSKind()) {
            if (is_session_code(v)) refuse_constructed(v);
            return EK_ReplyHazy;
        }
        if (clang::isTemplateInstantiation(v->getTemplateSpecializationKind())) {
            // Clang itself makes one that other files could see too only once.
            const bool made_before = !v->isExternallyVisible() && made.contains(clang::ASTNameGenerator(v->getASTContext()).getName(v));
            return made_before ? EK_Always : EK_ReplyHazy;
        }
        if (!is_session_code(v)) return EK_ReplyHazy;
        return v->getTranslationUnitDecl() == v->getASTContext().getTranslationUnitDecl() ? EK_Never : EK_Always;
    }

private:
    static bool is_session_code(const clang::VarDecl* v) { return llvm::StringRef(v->getQualifiedNameAsString()).starts_with(kSessionNs); }

    // Each thread makes such a variable as it first uses it, but only the snippet that declares it knows how.
    void refuse_constructed(const clang::VarDecl* v) {
        const clang::ASTContext& context = v->getASTContext();
        const bool plain = (!v->hasInit() || v->hasConstantInitialization()) && !v->needsDestruction(context);
        if (plain || !refused_.insert(v).second) return;
        clang::DiagnosticsEngine& messages = context.getDiagnostics();
        messages.Report(v->getLocation(), messages.getCustomDiagID(clang::DiagnosticsEngine::Error,
                                                                  "a thread_local that needs a constructor or a call to make it doesn't work here: later "
                                                                  "code would find it not made, or make it again; declare it inside a function"));
    }

    llvm::SmallPtrSet<const clang::VarDecl*, 4> refused_;
};

std::unique_ptr<Session> Session::open(const Settings& settings, std::string* error) {
    init_llvm();
    std::vector<std::string> args = {"-std=c++20", "-O2", "-DDV_AGENT_CODE", "-fPIC", "-resource-dir", settings.resource_dir};
    for (std::string& a : target_args()) args.push_back(std::move(a));
    for (std::string& a : library_header_args(settings.resource_dir)) args.push_back(std::move(a));
    for (const std::string& dir : settings.include_dirs) args.push_back("-I" + dir);
    std::vector<const char*> argv;
    for (const std::string& a : args) argv.push_back(a.c_str());

    auto session = std::make_unique<Session>();
    const auto failed = [&](llvm::Error why) {
        *error = "Clang-REPL: " + llvm::toString(std::move(why)) + "\n" + session->said_;
        return nullptr;
    };
    clang::IncrementalCompilerBuilder builder;
    builder.SetCompilerArgs(argv);
    auto ci = builder.CreateCpp();
    if (!ci) return failed(ci.takeError());
    session->messages_ = new Messages(session->said_stream_, &(*ci)->getDiagnosticOpts());
    (*ci)->getDiagnostics().setClient(session->messages_, /*ShouldOwnClient=*/true);
    // Parsing makes plain code; it is optimized once, when all of a snippet is in one module.
    (*ci)->getCodeGenOpts().DisableLLVMPasses = true;
    auto interpreter = clang::Interpreter::create(std::move(*ci));
    if (!interpreter) return failed(interpreter.takeError());
    session->clang_ = std::move(*interpreter);
    session->variables_ = new Variables;
    session->clang_->getCompilerInstance()->getASTContext().setExternalSource(session->variables_);
    return session;
}

std::string Session::take(uint32_t number, std::string_view source) {
    return parse(number, source, nullptr, nullptr) ? std::string() : messages(false);
}

Compiled Session::compile(uint32_t number, std::string_view source, const Names& names) {
    Compiled c;
    c.code.number = number;
    c.code.source = source;
    Modules parts;
    if (parse(number, source, &parts, &c.code.records)) {
        clang::CompilerInstance& ci = *clang_->getCompilerInstance();
        const std::string problem = make_library(ci, std::move(parts), names, c.code);
        said_ += problem;
        c.ok = problem.empty() && !ci.getDiagnostics().hasErrorOccurred();
    }
    c.diagnostics = messages(false);
    if (!c.ok) c.code = {};
    return c;
}

void Session::at_error_limit(std::function<void(const std::string&)> answer) {
    messages_->at_limit = [this, answer = std::move(answer)] { answer(messages(true)); };
}

// The includes at global scope, then the body in a namespace of its own, then its statements, which run after its initializers.
bool Session::parse(uint32_t number, std::string_view source, Modules* parts, std::vector<Record>* records) {
    said_.clear();
    number_ = number;
    split_ = split_includes(source, number);
    said_ = split_.error;
    if (!split_.error.empty()) return false;
    if (!split_.includes.empty() && !input(split_.includes, parts)) return false;
    const std::string path = path_ + "::" + kSnippetPrefix + std::to_string(number);
    const std::string head = "namespace " + path + " {\n#line 1 \"" + file_name(number) + "\"\n";
    clang::CompilerInstance& ci = *clang_->getCompilerInstance();
    // Clang puts off a variable the body doesn't use, but it belongs with the ones around it.
    ci.getCodeGenOpts().KeepPersistentStorageVariables = true;
    const clang::TranslationUnitDecl* body = input(head + split_.body + "\n}\n", parts);
    ci.getCodeGenOpts().KeepPersistentStorageVariables = false;
    if (!body) return false;
    if (records) *records = records_in(ci.getASTContext(), body);
    const std::vector<StatementSpan> statements = top_level_statements(ci, body, head.size(), split_.body);
    if (!statements.empty() && !input(head + statements_as_initializers(split_.body, statements) + "\n}\n", parts)) return false;
    path_ = path;
    return true;
}

// One input to Clang, and the module it made of it, if anyone wants that; null when it doesn't parse.
const clang::TranslationUnitDecl* Session::input(const std::string& code, Modules* parts) {
    auto part = clang_->Parse(code);
    if (!part) {
        const std::string why = llvm::toString(part.takeError());
        if (said_.empty()) said_ = why + "\n";
        return nullptr;
    }
    share_variables(*part->TheModule, variables_->made);
    if (parts) parts->push_back(std::move(part->TheModule));
    else part->TheModule.reset();
    return part->TUPart;
}

// What Clang said about the last snippet; where its brackets don't pair up, which ones they are says more.
std::string Session::messages(bool at_limit) const {
    const size_t at = std::min(said_.find(kPastTheEnd), said_.find(kExtraBrace));
    if (at == std::string::npos && !at_limit) return readable(said_);
    const std::string before = said_.substr(0, said_.rfind('\n', at) + 1);
    const std::string said = before + unpaired_brackets(split_.body, number_, clang_->getCompilerInstance()->getLangOpts());
    return readable(said.find("error:") == std::string::npos ? said_ : said);
}

} // namespace dv::compiler
