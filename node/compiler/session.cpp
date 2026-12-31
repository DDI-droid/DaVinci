#include "compiler/session.hpp"

#include <clang/AST/ExternalASTSource.h>
#include <clang/AST/Mangle.h>
#include <clang/Basic/DiagnosticIDs.h>
#include <clang/Basic/SourceManager.h>
#include <clang/Frontend/CompilerInstance.h>
#include <clang/Frontend/TextDiagnosticPrinter.h>
#include <clang/Lex/Lexer.h>
#include <clang/Lex/MacroInfo.h>
#include <clang/Lex/PPCallbacks.h>
#include <clang/Lex/Preprocessor.h>
#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/TargetSelect.h>

#include <algorithm>
#include <mutex>
#include <sstream>

#include "compiler/layout.hpp"
#include "compiler/library.hpp"
#include "compiler/shaders.hpp"
#include "compiler/target.hpp"
#include "compiler/uses.hpp"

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

// How deep a snippet's own namespace is: __dv::s7::s7.
constexpr int kNested = 3;

clang::NamespaceDecl* first_namespace(const clang::DeclContext* in) {
    for (clang::Decl* d : in->decls())
        if (auto* space = llvm::dyn_cast<clang::NamespaceDecl>(d)) return space;
    return nullptr;
}

// The session's namespace an input opened, so many deep; null when the input opened none.
clang::NamespaceDecl* namespace_in(const clang::TranslationUnitDecl* input, int deep) {
    clang::NamespaceDecl* space = first_namespace(input);
    if (!space || space->getName() != llvm::StringRef(kSessionNs)) return nullptr;
    for (int at = 1; at < deep && space; ++at) space = first_namespace(space);
    return space;
}

// From where a definition stands in what Clang got to where it stands in the snippet.
void place(Record& r, const std::vector<Edit>& edits, size_t body_at) {
    const auto edit = std::find_if(edits.begin(), edits.end(), [&](const Edit& e) { return !e.home && e.name == r.desc.name; });
    if (edit != edits.end()) {
        r.begin = edit->begin;
        r.size = edit->size;
    } else if (r.size) {
        r.begin = place_before(edits, r.begin - uint32_t(body_at));
    }
}

// On arm64, atomics inline (LSE where the CPU has it): outline atomics call helpers in libgcc the process does not export.
std::vector<std::string> target_args(bool local) {
#if defined(__aarch64__)
    std::vector<std::string> a = {"-mno-outline-atomics"};
    if (local && has_lse()) a.push_back("-march=armv8-a+lse");
    return a;
#else
    (void)local;
    return {};
#endif
}

// The C++ library's, C library's and kernel's headers carried beside Clang's own replace the machine's; without them Clang finds the machine's.
std::vector<std::string> library_header_args(const std::string& resource_dir) {
    const std::string headers = resource_dir + "/../";
    if (!llvm::sys::fs::is_directory(headers + "c++")) return {};
    return {"-nostdlibinc", "-isystem", headers + "c++", "-isystem", headers + "c++/backward", "-idirafter", headers + "c"};
}

void init_llvm(TargetProcessor processor) {
    static std::once_flag native, other;
    std::call_once(native, [] {
        llvm::InitializeNativeTarget();
        llvm::InitializeNativeTargetAsmPrinter();
        llvm::InitializeNativeTargetAsmParser();
    });
#if defined(__aarch64__)
    if (processor == TargetProcessor::X64) std::call_once(other, [] {
        LLVMInitializeX86TargetInfo();
        LLVMInitializeX86Target();
        LLVMInitializeX86TargetMC();
        LLVMInitializeX86AsmPrinter();
        LLVMInitializeX86AsmParser();
    });
#else
    if (processor == TargetProcessor::Arm64) std::call_once(other, [] {
        LLVMInitializeAArch64TargetInfo();
        LLVMInitializeAArch64Target();
        LLVMInitializeAArch64TargetMC();
        LLVMInitializeAArch64AsmPrinter();
        LLVMInitializeAArch64AsmParser();
    });
#endif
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

// What Clang asks about a snippet's surroundings: what an earlier snippet's name means, and which part makes a variable.
class Session::Elsewhere final : public clang::ExternalASTSource {
public:
    // The names of the variables that the parts so far, or libraries, have made.
    llvm::StringSet<> made;

    // The names the snippet being parsed looked up and found here.
    std::vector<Use> found;

    explicit Elsewhere(const std::map<uint32_t, clang::NamespaceDecl*>& taken) : taken_(taken) {}

    // From now on, what a snippet doesn't declare itself means what `names` says; `around` is the namespace around its own.
    void answer(const clang::NamespaceDecl* around, const std::map<std::string, Use>& names) {
        around_ = around->getPrimaryContext();
        around_->setHasExternalVisibleStorage(true);
        names_ = names;
        found.clear();
    }

    const Use& meaning(const std::string& name) const { return names_.at(name); }

    bool FindExternalVisibleDeclsByName(const clang::DeclContext* in, clang::DeclarationName name) override {
        const auto meant = in == around_ ? names_.find(name.getAsString()) : names_.end();
        llvm::SmallVector<clang::NamedDecl*, 4> declared;
        if (meant != names_.end()) declared = declarations_of(taken_.at(meant->second.number), name);
        if (declared.empty()) {
            SetNoExternalVisibleDeclsForName(in, name);
            return false;
        }
        found.push_back(meant->second);
        SetExternalVisibleDeclsForName(in, name, declared);
        return true;
    }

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
    const std::map<uint32_t, clang::NamespaceDecl*>& taken_;
    const clang::DeclContext* around_ = nullptr;
    std::map<std::string, Use> names_;
};

// The macros a snippet defines or takes back.
class Session::Macros final : public clang::PPCallbacks {
public:
    Macros(const clang::SourceManager& sources, const clang::LangOptions& language) : sources_(sources), language_(language) {}
    // Where they go, while a snippet's own text is read.
    std::vector<Line>* own = nullptr;

    void MacroDefined(const clang::Token& name, const clang::MacroDirective* made) override {
        const clang::MacroInfo* m = made->getMacroInfo();
        const auto text = clang::CharSourceRange::getTokenRange(m->getDefinitionLoc(), m->getDefinitionEndLoc());
        add(name, "\n#define " + clang::Lexer::getSourceText(text, sources_, language_).str());
    }
    void MacroUndefined(const clang::Token& name, const clang::MacroDefinition&, const clang::MacroDirective*) override { add(name, ""); }

private:
    void add(const clang::Token& token, const std::string& definition) {
        if (!own) return;
        const std::string name = token.getIdentifierInfo()->getName().str();
        std::erase_if(*own, [&](const Line& l) { return l.name == name; });
        own->push_back({name, "#undef " + name + definition});
    }

    const clang::SourceManager& sources_;
    const clang::LangOptions& language_;
};

std::unique_ptr<Session> Session::open(const Settings& settings, std::string* error) {
    init_llvm(settings.processor);
    std::vector<std::string> args = {"-std=c++20", "-O2", "-ffp-contract=off", "-fsigned-char", "-DDV_AGENT_CODE", "-fPIC", "-resource-dir", settings.resource_dir};
#if defined(__aarch64__)
    const bool other = settings.processor == TargetProcessor::X64;
#else
    const bool other = settings.processor == TargetProcessor::Arm64;
#endif
    if (other) {
        const Target& target = target_for(settings.processor);
        const bool arm = settings.processor == TargetProcessor::Arm64;
        const std::string root = (settings.target_root.empty() ? settings.resource_dir + "/../targets" : settings.target_root) + "/" + target.directory;
        if (!llvm::sys::fs::is_directory(root + "/c++") || !llvm::sys::fs::is_directory(root + "/sysroot/usr/include")) {
            *error = "target headers missing: " + root;
            return nullptr;
        }
        args.insert(args.end(), {std::string("--target=") + target.triple, "--sysroot=" + root + "/sysroot",
                                 "-nostdlibinc", "-isystem", root + "/c++", "-isystem", root + "/c++/backward", "-idirafter", root + "/sysroot/usr/include"});
        if (arm) args.push_back("-mno-outline-atomics");
    } else {
        for (std::string& a : target_args(settings.processor == TargetProcessor::Native)) args.push_back(std::move(a));
        for (std::string& a : library_header_args(settings.resource_dir)) args.push_back(std::move(a));
    }
    for (const std::string& dir : settings.include_dirs) args.push_back("-I" + dir);
    std::vector<const char*> argv;
    for (const std::string& a : args) argv.push_back(a.c_str());

    auto session = std::make_unique<Session>();
    session->compile_shader_ = settings.shader;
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
    clang::CompilerInstance& in = *session->clang_->getCompilerInstance();
    session->elsewhere_ = new Elsewhere(session->taken_);
    in.getASTContext().setExternalSource(session->elsewhere_);
    session->macros_ = new Macros(in.getSourceManager(), in.getLangOpts());
    in.getPreprocessor().addPPCallbacks(std::unique_ptr<clang::PPCallbacks>(session->macros_));
    return session;
}

bool Session::has_headers(const Code& code) const {
    std::istringstream all(split_includes(code.source, code.number).includes);
    for (std::string line; std::getline(all, line);)
        if (!headers_.contains(line)) return false;
    return true;
}

std::string Session::read_headers(const Code& code, const std::vector<Line>& lines) {
    said_.clear();
    number_ = code.number;
    split_ = split_includes(code.source, number_);
    if (!split_.error.empty()) return split_.error;
    return read_new_headers(split_.includes, lines, nullptr) ? std::string() : messages();
}

std::string Session::take(Code code, const Outside& outside) { return parse(code, outside, nullptr) ? std::string() : messages(); }

void Session::made(const std::vector<std::string>& names) {
    for (const std::string& name : names)
        if (agents_own(name)) elsewhere_->made.insert(name);
}

std::unordered_set<std::string> Session::names_in(const std::string& text) const {
    return compiler::names_in(text, clang_->getCompilerInstance()->getLangOpts());
}

bool Session::link(Code& code, Modules parts, const Names& names, const Owner& owner) {
    clang::CompilerInstance& ci = *clang_->getCompilerInstance();
    std::vector<std::string> needed;
    std::string problem = make_library(ci, std::move(parts), names, code, &needed);
    std::set<uint32_t> owners;
    for (const std::string& name : needed) {
        if (const uint32_t id = owner(name)) owners.insert(id);
        else problem += "error: " + name + " is not defined anywhere\n";
    }
    code.needs.assign(owners.begin(), owners.end());
    code.shaders.clear();
    for (const ShaderSource& s : shaders_) problem += compile_shader_(s, code.shaders.emplace_back());
    said_ += problem;
    return problem.empty() && !ci.getDiagnostics().hasErrorOccurred();
}

void Session::at_error_limit(std::function<void(const std::string&)> answer) {
    messages_->at_limit = [this, answer = std::move(answer)] {
        const clang::ASTContext& context = clang_->getCompilerInstance()->getASTContext();
        look_over(*now_, namespace_in(context.getTranslationUnitDecl(), kNested), false);
        answer(messages(true));
    };
}

// What makes the snippets' macros those of `lines`, whatever they were.
std::string Session::lines_now(const std::vector<Line>& lines) {
    std::map<std::string, std::string> now;
    std::string text;
    for (const Line& l : lines) {
        if (!l.text.starts_with('#')) continue;
        now[l.name] = l.text;
        if (const auto had = macros_now_.find(l.name); had == macros_now_.end() || had->second != l.text) text += l.text + "\n";
    }
    for (const auto& [name, had] : macros_now_)
        if (!now.contains(name)) text += "#undef " + name + "\n";
    macros_now_ = std::move(now);
    return text;
}

bool Session::read_new_headers(const std::string& includes, const std::vector<Line>& lines, Modules* parts) {
    std::string unread;
    std::istringstream all(includes);
    for (std::string line; std::getline(all, line);)
        if (headers_.insert(line).second) unread += line + "\n";
    return unread.empty() || input(lines_now(lines) + unread, parts);
}

// The includes at global scope, then the lines that hold in it around a namespace of its own for the body, then its statements, which run after its initializers.
bool Session::parse(Code& code, const Outside& outside, Modules* parts) {
    said_.clear();
    now_ = &code;
    number_ = code.number;
    code.lines.clear();
    split_ = text_of(code);
    said_ = split_.error;
    if (!split_.error.empty() || !read_new_headers(split_.includes, outside.lines, parts)) return false;
    const std::string own = kSnippetPrefix + std::to_string(code.number), space = "namespace " + std::string(kSessionNs) + "::" + own;
    std::string around = lines_now(outside.lines) + space + " {\n";
    for (const Line& l : outside.lines)
        if (!l.text.starts_with('#')) around += l.text + "\n";
    const clang::TranslationUnitDecl* before = input(around + "}\n", parts);
    if (!before) return false;
    elsewhere_->answer(namespace_in(before, kNested - 1), outside.names);

    const std::string head = space + "::" + own + " {\n#line 1 \"" + file_name(code.number) + "\"\n";
    body_at_ = head.size();
    clang::CompilerInstance& ci = *clang_->getCompilerInstance();
    // Clang puts off a variable the body doesn't use, but it belongs with the ones around it.
    ci.getCodeGenOpts().KeepPersistentStorageVariables = true;
    macros_->own = &code.lines;
    const clang::TranslationUnitDecl* body = input(head + split_.body + "\n}\n", parts);
    macros_->own = nullptr;
    ci.getCodeGenOpts().KeepPersistentStorageVariables = false;
    clang::NamespaceDecl* snippet = namespace_in(body ? body : ci.getASTContext().getTranslationUnitDecl(), kNested);
    if (parts) look_over(code, snippet, body != nullptr);
    if (!body) return false;
    if (parts) shaders_ = shaders_in(ci.getASTContext(), body);
    if (parts) ipad_calls_ = ipad_calls_in(ci.getASTContext(), body, code.number);
    const std::vector<StatementSpan> statements = top_level_statements(ci, body, head.size(), split_.body);
    if (!statements.empty() && !input(head + statements_as_initializers(split_.body, statements) + "\n}\n", parts)) return false;
    taken_[code.number] = snippet;
    ipad_texts_[code.number] = as_ipad_text(code, outside, statements);
    for (const Line& l : code.lines)
        if (l.text.starts_with('#')) macros_now_[l.name] = l.text;
    return true;
}

// What the names of earlier snippets mean around it is written out, as another compiler doesn't look them up here.
IPadText Session::as_ipad_text(const Code& code, const Outside& outside, const std::vector<StatementSpan>& statements) {
    constexpr std::string_view kUsing = "using namespace ::";
    const std::string own = kSnippetPrefix + std::to_string(code.number), space = "namespace " + std::string(kSessionNs) + "::" + own;
    std::string before, around;
    for (const Line& l : outside.lines) {
        if (l.text.starts_with(kUsing)) around += l.text + "\n";
        // A header only another snippet includes may be where it comes from.
        before += l.text.starts_with(kUsing) ? "namespace " + l.text.substr(kUsing.size(), l.text.size() - kUsing.size() - 1) + " {}\n" : l.text + "\n";
    }
    clang::IdentifierTable& identifiers = clang_->getCompilerInstance()->getASTContext().Idents;
    for (const Use& u : code.uses) {
        const auto now = outside.names.find(u.name);
        if (now == outside.names.end()) continue;
        const std::string from = kSnippetPrefix + std::to_string(now->second.number), there = "::" + std::string(kSessionNs) + "::" + from + "::" + from + "::" + u.name;
        const auto declared = declarations_of(taken_.at(now->second.number), &identifiers.get(u.name));
        const bool space_of_its_own = !declared.empty() && llvm::isa<clang::NamespaceDecl, clang::NamespaceAliasDecl>(declared.front());
        around += (space_of_its_own ? "namespace " + u.name + " = " : std::string("using ")) + there + ";\n";
    }
    return {split_.includes, before + space + " {\n" + around + "}\n" + space + "::" + own + " {\n#line 1 \"" + file_name(code.number) + "\"\n" +
                                 without_statements(split_.body, statements) + "\n}\n"};
}

// What Clang made of a snippet, or of as much of it as it parsed.
void Session::look_over(Code& code, clang::NamespaceDecl* snippet, bool whole) {
    if (!snippet) return;
    code.records = records_in(clang_->getCompilerInstance()->getASTContext(), snippet);
    for (Record& r : code.records) place(r, code.edits, body_at_);
    code.uses = elsewhere_->found;
    if (whole) {
        leave_only_used(snippet, code.uses);
        code.declares = names_declared(snippet);
        for (Line& l : directives_in(snippet)) code.lines.push_back(std::move(l));
    }
    for (const Edit& e : code.edits)
        if (e.home) code.uses.push_back(elsewhere_->meaning(e.name));
}

// One input to Clang, and the module it made of it, if anyone wants that; null when it doesn't parse.
const clang::TranslationUnitDecl* Session::input(const std::string& code, Modules* parts) {
    auto part = clang_->Parse(code);
    if (!part) {
        const std::string why = llvm::toString(part.takeError());
        if (said_.empty()) said_ = why + "\n";
        return nullptr;
    }
    share_variables(*part->TheModule, elsewhere_->made);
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
