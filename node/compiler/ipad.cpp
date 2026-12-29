#include "compiler/ipad.hpp"

#include <clang/AST/DeclTemplate.h>
#include <clang/AST/Mangle.h>
#include <clang/AST/RecursiveASTVisitor.h>
#include <clang/Basic/Diagnostic.h>
#include <clang/Basic/SourceManager.h>
#include <clang/CodeGen/CodeGenAction.h>
#include <clang/Driver/Compilation.h>
#include <clang/Driver/Driver.h>
#include <clang/Driver/Job.h>
#include <clang/Frontend/CompilerInstance.h>
#include <clang/Frontend/CompilerInvocation.h>
#include <clang/Frontend/TextDiagnosticPrinter.h>
#include <clang/Lex/Lexer.h>
#include <clang/Lex/PreprocessorOptions.h>
#include <llvm/ADT/StringExtras.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/TargetParser/Host.h>
#include <sys/mman.h>

#include <algorithm>
#include <memory>
#include <optional>
#include <utility>

#include "compiler/layout.hpp"
#include "compiler/library.hpp"
#include "compiler/shaders.hpp"
#include "compiler/text.hpp"

namespace dv::compiler {

namespace {

// Beside DaVinci's own headers: those that an iPad's code is compiled with, and Clang's flags.
constexpr const char* kModule = "/davinci/ipad_code/module";
constexpr const char* kFile = "/davinci/ipad.cpp";
constexpr const char* kFirst = "this code is for an iPad too, and is compiled for it with all of its snippet and those it uses. What only the main node can do belongs in another snippet, and a lambda can't use what the function around it declares:\n";

std::string parameter(const clang::FunctionDecl& f, unsigned i) {
    const clang::CXXRecordDecl* type = i < f.getNumParams() ? f.getParamDecl(i)->getType()->getAsCXXRecordDecl() : nullptr;
    return type ? type->getQualifiedNameAsString() : std::string();
}

// One of World's or of agent/api.hpp's that takes a machine, a name and the code; an asynchronous one never goes to an iPad.
bool puts_code(const clang::FunctionDecl* f) {
    if (!f || !f->getIdentifier() || f->getNumParams() < 3 || parameter(*f, 0) != "dv::Machine" || parameter(*f, 3) == "dv::Asynchronous") return false;
    const llvm::StringRef name = f->getName();
    return (name == "system" || name == "replace_system" || name == "on") && llvm::StringRef(f->getQualifiedNameAsString()).starts_with("dv::");
}

// The namespace it is in, by the name that opens it again; empty outside any.
std::string space_of(const clang::DeclContext* in) {
    for (; in; in = in->getParent())
        if (const auto* space = llvm::dyn_cast<clang::NamespaceDecl>(in); space && !space->isAnonymousNamespace()) return whole_name({space->getQualifiedNameAsString(), {}}).substr(2);
    return {};
}

// The number of the snippet that has this namespace; 0 for any other.
uint32_t snippet_of(llvm::StringRef space) {
    uint32_t number = 0;
    if (space.consume_front(std::string(kSessionNs) + "::" + kSnippetPrefix)) space.consumeInteger(10, number);
    return number;
}

class Finder : public clang::RecursiveASTVisitor<Finder> {
public:
    Finder(clang::ASTContext& context, uint32_t number) : context_(context), sources_(context.getSourceManager()), number_(number) {}

    bool shouldVisitTemplateInstantiations() const { return true; }

    bool VisitCallExpr(clang::CallExpr* call) {
        const clang::FunctionDecl* f = call->getDirectCallee();
        if (!puts_code(f)) return true;
        const clang::StringLiteral* name = literal_of(call->getArg(1));
        if (!name) {
            refuse(call->getArg(1), "a system for an iPad needs its name as a string literal, or as a variable made with one, because its code is compiled for the iPad together with this code");
            return true;
        }
        std::optional<IPadCall> made = call_for(*f, name->getString().str(), code_in(call->getArg(2)));
        if (!made) {
            refuse(call->getArg(2), "the code of a system for an iPad is a function by its name, or a lambda of this snippet, because it is compiled for the iPad together with this code");
            return true;
        }
        const auto had = std::find_if(found.begin(), found.end(), [&](const IPadCall& c) { return c.name == made->name; });
        if (had == found.end()) found.push_back(std::move(*made));
        else if (had->code != made->code) refuse(call->getArg(2), "this snippet has other code for an iPad by the same name: give each its own name");
        return true;
    }

    std::vector<IPadCall> found;

private:
    // Without the sign that makes a pointer of it.
    static const clang::Expr* plain(const clang::Expr* e) {
        e = e->IgnoreUnlessSpelledInSource();
        const auto* pointer = llvm::dyn_cast<clang::UnaryOperator>(e);
        return pointer ? pointer->getSubExpr()->IgnoreUnlessSpelledInSource() : e;
    }

    // For a variable, what it was made with.
    static const clang::Expr* code_in(const clang::Expr* argument) {
        const clang::Expr* e = plain(argument);
        const auto* name = llvm::dyn_cast<clang::DeclRefExpr>(e);
        const auto* variable = name ? llvm::dyn_cast<clang::VarDecl>(name->getDecl()) : nullptr;
        return variable && !llvm::isa<clang::ParmVarDecl>(variable) && variable->hasInit() ? plain(variable->getInit()) : e;
    }

    std::string whole_name_of(const clang::FunctionDecl& f) const {
        std::string name;
        llvm::raw_string_ostream out(name);
        f.getNameForDiagnostic(out, context_.getPrintingPolicy(), /*Qualified=*/true);
        return whole_name({out.str(), {}});
    }

    // None when the code is neither an agent's function nor a lambda of this snippet.
    std::optional<IPadCall> call_for(const clang::FunctionDecl& f, const std::string& name, const clang::Expr* code) const {
        const auto* lambda = llvm::dyn_cast<clang::LambdaExpr>(code);
        const auto* named = llvm::dyn_cast<clang::DeclRefExpr>(code);
        const auto* function = named ? llvm::dyn_cast<clang::FunctionDecl>(named->getDecl()) : nullptr;
        const std::string space = lambda ? space_of(lambda->getLambdaClass()) : space_of(function);
        const uint32_t snippet = snippet_of(space);
        if (!snippet || (lambda && snippet != number_)) return std::nullopt;
        const clang::PresumedLoc at = sources_.getPresumedLoc(sources_.getExpansionLoc(code->getBeginLoc()));
        std::string call = "system";
        if (f.getName() == "on")
            if (const clang::CXXRecordDecl* event = f.getTemplateSpecializationArgs()->get(0).getAsType()->getAsCXXRecordDecl())
                call = "on<" + whole_name({event->getQualifiedNameAsString(), {}}) + ">";
        call = "\n#line " + std::to_string(at.getLine()) + " \"" + at.getFilename() + "\"\ndv::code_process::" + call;
        if (function) return IPadCall{name, call, whole_name_of(*function), space, clang::ASTNameGenerator(context_).getName(function)};
        const llvm::StringRef text = clang::Lexer::getSourceText(sources_.getExpansionRange(code->getSourceRange()), sources_, context_.getLangOpts());
        return IPadCall{name, call, text.str(), space, {}};
    }

    void refuse(const clang::Expr* argument, llvm::StringRef why) {
        clang::DiagnosticsEngine& messages = context_.getDiagnostics();
        messages.Report(argument->getBeginLoc(), messages.getCustomDiagID(clang::DiagnosticsEngine::Error, "%0")) << why;
    }

    clang::ASTContext& context_;
    const clang::SourceManager& sources_;
    const uint32_t number_;
};

// Compiles, and sees which of agents' structs the code uses as components, each by its C++ name and as it's laid out there.
class Compile final : public clang::EmitObjAction {
public:
    std::vector<std::pair<std::string, TypeDesc>> used;

private:
    // module/davinci/world.hpp adds each component to the module by dv::detail::add_type.
    void EndSourceFileAction() override {
        clang::ASTContext& context = getCompilerInstance().getASTContext();
        const clang::DeclContext* in = context.getTranslationUnitDecl();
        for (const char* name : {"dv", "detail"}) {
            const auto spaces = in->lookup(&context.Idents.get(name));
            in = spaces.empty() ? in : llvm::cast<clang::DeclContext>(spaces.front());
        }
        if (!getCompilerInstance().getDiagnostics().hasErrorOccurred())
            for (const clang::NamedDecl* d : in->lookup(&context.Idents.get("add_type"))) look(context, llvm::dyn_cast<clang::FunctionTemplateDecl>(d));
        clang::EmitObjAction::EndSourceFileAction();
    }

    void look(const clang::ASTContext& context, const clang::FunctionTemplateDecl* add_type) {
        if (!add_type) return;
        for (const clang::FunctionDecl* f : add_type->specializations()) {
            const clang::CXXRecordDecl* type = f->getTemplateSpecializationArgs()->get(0).getAsType()->getAsCXXRecordDecl();
            if (!type || !llvm::StringRef(type->getQualifiedNameAsString()).starts_with(kSessionNs)) continue;
            used.emplace_back(type->getQualifiedNameAsString(), describe(context, type));
        }
    }
};

// What DV_FIELDS says of a component, which agents' code leaves out.
std::string fields_of(const Record& r) {
    std::string text = "template <> struct dv::Reflect<" + whole_name(r) + "> {\nstatic constexpr const char* name = \"" + r.desc.name + "\";\nstatic constexpr bool tag = " +
                       (r.desc.flags & kTypeTag ? "true" : "false") + ";\nstatic void fields(dv::FieldSink& to, const std::string& prefix, uint32_t base) {\n";
    for (const FieldDesc& f : r.desc.fields)
        text += "to.field(prefix + \"" + f.name + "\", base + " + std::to_string(f.offset) + ", " + std::to_string(f.size) + ", dv::Scalar(" + std::to_string(int(f.kind)) + "), " +
                std::to_string(f.count) + ");\n";
    return text + "}\n};\n";
}

std::string text_of(const std::vector<IPadPart>& parts, const std::vector<IPadCall>& calls) {
    std::string text = "#include \"agent/api.hpp\"\n";
    for (const IPadPart& p : parts) text += p.text->includes;
    for (const IPadPart& p : parts) {
        text += p.text->body;
        for (const Record& r : *p.defines) text += fields_of(r);
    }
    for (size_t i = 0; i < calls.size(); ++i)
        text += "namespace " + calls[i].space + " {\nstatic const int dv_call_" + std::to_string(i) + " = ([] {" + calls[i].call + "(R\"dv(" + calls[i].name + ")dv\", " + calls[i].code +
                ");\n}(), 0);\n}\n";
    return text;
}

// How clang++ is called for an iPad. The libraries for WebAssembly are carried beside Clang's headers, or are the machine's.
std::vector<std::string> arguments(const Settings& settings) {
    std::vector<std::string> all = {"--driver-mode=g++", "--no-default-config", "-Qunused-arguments", "-w", "-resource-dir", settings.resource_dir};
    const std::string carried = settings.resource_dir + "/../wasm";
    if (llvm::sys::fs::is_directory(carried)) all.push_back("--sysroot=" + carried);
    for (const std::string& dir : settings.include_dirs) {
        const auto flags = llvm::MemoryBuffer::getFile(dir + kModule + "/flags.txt");
        if (!flags) continue;
        llvm::SmallVector<llvm::StringRef> words;
        llvm::SplitString((*flags)->getBuffer(), words);
        for (llvm::StringRef word : words) all.push_back(word.str());
        all.push_back("-I" + dir + kModule);
    }
    for (const std::string& dir : settings.include_dirs) all.push_back("-I" + dir);
    return all;
}

std::vector<const char*> pointers(const std::vector<std::string>& strings) {
    std::vector<const char*> all;
    for (const std::string& s : strings) all.push_back(s.c_str());
    return all;
}

// What clang++ would first start for these: Clang itself, or the linker.
std::vector<std::string> first_command(std::vector<std::string> given, std::initializer_list<std::string> more, clang::DiagnosticsEngine& messages) {
    given.insert(given.begin(), "clang++");
    given.insert(given.end(), more);
    clang::driver::Driver driver(given.front(), llvm::sys::getDefaultTargetTriple(), messages);
    driver.setCheckInputsExist(false);
    const std::unique_ptr<clang::driver::Compilation> all(driver.BuildCompilation(pointers(given)));
    std::vector<std::string> first;
    if (!all || all->getJobs().empty()) return first;
    for (const char* argument : all->getJobs().begin()->getArguments()) first.push_back(argument);
    return first;
}

void init_target() {
    LLVMInitializeWebAssemblyTargetInfo();
    LLVMInitializeWebAssemblyTarget();
    LLVMInitializeWebAssemblyTargetMC();
    LLVMInitializeWebAssemblyAsmPrinter();
    LLVMInitializeWebAssemblyAsmParser();
}

// The components it uses, as the board has them. The problem, or empty.
std::string components_of(const Compile& compiled, const std::vector<IPadPart>& parts, std::vector<TypeDesc>& components) {
    std::string problem;
    for (const auto& [name, there] : compiled.used)
        for (const IPadPart& p : parts)
            for (const Record& r : *p.defines) {
                if (r.cxx_name != name) continue;
                if (layout_hash(r.desc) == layout_hash(there)) components.push_back(r.desc);
                else problem += "error: component " + r.desc.name + " is laid out differently on an iPad, where long and size_t have another size: use int32_t, int64_t, uint32_t or uint64_t\n";
            }
    return problem;
}

} // namespace

std::vector<IPadCall> ipad_calls_in(clang::ASTContext& context, const clang::TranslationUnitDecl* part, uint32_t number) {
    Finder finder(context, number);
    finder.TraverseDecl(const_cast<clang::TranslationUnitDecl*>(part));
    return std::move(finder.found);
}

std::string make_ipad_code(const Settings& settings, const std::vector<IPadPart>& parts, const std::vector<IPadCall>& calls, IPadCode& made) {
    init_target();
    std::string said;
    llvm::raw_string_ostream stream(said);
    const auto problem = [&] { return kFirst + (stream.str().empty() ? "error: Clang can't be started for WebAssembly\n" : readable(stream.str())); };
    llvm::IntrusiveRefCntPtr<clang::DiagnosticOptions> options = new clang::DiagnosticOptions;
    clang::DiagnosticsEngine messages(new clang::DiagnosticIDs, options, new clang::TextDiagnosticPrinter(stream, options.get()));

    const std::vector<std::string> given = arguments(settings), compile = first_command(given, {"-c", "-x", "c++", kFile}, messages);
    const auto invocation = std::make_shared<clang::CompilerInvocation>();
    if (compile.empty() || !clang::CompilerInvocation::CreateFromArgs(*invocation, pointers(compile), messages)) return problem();
    // Its syntax tree is still read once the code is made.
    invocation->getCodeGenOpts().ClearASTBeforeBackend = false;
    invocation->getPreprocessorOpts().addRemappedFile(kFile, llvm::MemoryBuffer::getMemBufferCopy(text_of(parts, calls)).release());
    const int object = memfd_create("object", MFD_CLOEXEC), module = memfd_create("module", MFD_CLOEXEC);
    clang::CompilerInstance ci;
    ci.setInvocation(invocation);
    ci.createDiagnostics(new clang::TextDiagnosticPrinter(stream, &ci.getDiagnosticOpts()));
    ci.setVerboseOutputStream(llvm::nulls());
    ci.setOutputStream(std::make_unique<llvm::raw_fd_ostream>(object, /*shouldClose=*/false));
    Compile action;
    if (!ci.ExecuteAction(action)) return problem();
    if (const std::string why = components_of(action, parts, made.components); !why.empty()) return kFirst + why;

    std::vector<std::string> link = first_command(given, {"-Wl,--threads=1", path_of(object), "-o", "-"}, messages);
    link.insert(link.begin(), "wasm-ld");
    if (const std::string why = run_lld(pointers(link), module); !why.empty()) return kFirst + readable(why);
    made.module = bytes_in(module);
    for (const IPadCall& c : calls) made.systems.push_back({c.name, c.symbol});
    return {};
}

} // namespace dv::compiler
