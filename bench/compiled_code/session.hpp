// One Clang-REPL session that turns snippets into shared libraries and never runs them, for the program that compiles.
#pragma once
#include <clang/CodeGen/BackendUtil.h>
#include <lld/Common/Driver.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/Linker/Linker.h>
#include <llvm/Object/ELFObjectFile.h>

#include <unistd.h>

#include <fstream>
#include <functional>
#include <iterator>
#include <set>
#include <unordered_set>

// Today's engine, for how it splits and nests snippets and reads the layouts of their structs.
#include "agent/engine_clang.cpp"
#include "code.hpp"

LLD_HAS_DRIVER(elf)

namespace {

using namespace code;
using namespace dv::board_process;

// What happens once a snippet has failed.
enum class After {
    // The session goes on as Clang left it.
    Nothing,
    // Clang's own Undo takes the snippet out again.
    Undo,
    // The namespaces Clang lost are put back by hand.
    Mend,
    // A fresh session is made.
    Renew,
    // Nothing: a forked child had parsed the snippet first.
    ParseFirst,
    // Nothing: a forked child compiled the snippet, and the session takes in only what has started.
    Child,
    // A second session, kept ready, takes over.
    Spare,
};

struct Options {
    EngineOptions engine;
    // More arguments for Clang, such as another machine's --target.
    std::vector<std::string> clang;
    // Programs and libraries whose symbols agents' code may use; with none, nothing is checked.
    std::vector<std::string> exports;
    bool object = false, library = false, other_machine = false;
    // Leaves out what an earlier snippet or the running program defines already, as today's JIT does.
    bool once = false;
    // Also calls the large ones there, unseen by the optimizer.
    bool lean = false;
    After after = After::Nothing;
    // Threads that behave like agents' model calls run beside the compiler.
    bool others = false;
    // A forked child keeps every file and connection open, to show why it must not.
    bool keep_files = false;
    // How long a forked child may take, in milliseconds.
    int deadline = 30000;
    std::string scratch;
};

void init_targets() {
    LLVMInitializeX86TargetInfo();
    LLVMInitializeX86Target();
    LLVMInitializeX86TargetMC();
    LLVMInitializeX86AsmPrinter();
    LLVMInitializeX86AsmParser();
    LLVMInitializeAArch64TargetInfo();
    LLVMInitializeAArch64Target();
    LLVMInitializeAArch64TargetMC();
    LLVMInitializeAArch64AsmPrinter();
    LLVMInitializeAArch64AsmParser();
}

void write_file(const std::string& path, const Bytes& b) {
    std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char*>(b.data()), std::streamsize(b.size()));
}

Bytes read_file(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    std::string s{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    auto* p = reinterpret_cast<const std::byte*>(s.data());
    return Bytes(p, p + s.size());
}

// One shared library of these objects, linked by lld inside this process.
Bytes link(const std::vector<const Bytes*>& objects, const std::string& scratch, std::string* error) {
    std::vector<std::string> paths;
    for (const Bytes* o : objects) {
        paths.push_back(scratch + "/" + std::to_string(paths.size()) + ".o");
        write_file(paths.back(), *o);
    }
    const std::string out = scratch + "/code.so";
    std::vector<const char*> args = {"ld.lld", "-shared", "--threads=1", "--hash-style=gnu", "--eh-frame-hdr", "--build-id=none", "--strip-all",
                                     "-Bsymbolic-non-weak-functions", "-z", "norelro", "-o", out.c_str()};
    for (const std::string& p : paths) args.push_back(p.c_str());
    std::string said;
    llvm::raw_string_ostream os(said);
    const lld::DriverDef drivers[] = {{lld::Gnu, &lld::elf::link}};
    lld::Result r = lld::lldMain(args, os, os, drivers);
    Bytes library = r.retCode == 0 ? read_file(out) : Bytes{};
    if (r.retCode != 0 || !r.canRunAgain) *error = "lld: " + os.str();
    for (const std::string& p : paths) unlink(p.c_str());
    unlink(out.c_str());
    return library;
}

// The names agents' code can link to: what the running program and its libraries export, and what earlier snippets defined.
class Names {
public:
    explicit Names(const std::vector<std::string>& files) : checks_(!files.empty()) {
        for (const std::string& path : files) {
            auto file = llvm::object::ObjectFile::createObjectFile(path);
            if (!file) fail(path + ": " + llvm::toString(file.takeError()));
            for (const llvm::object::ELFSymbolRef s : llvm::cast<llvm::object::ELFObjectFileBase>(file->getBinary())->getDynamicSymbolIterators())
                if (!(flags_of(s) & llvm::object::SymbolRef::SF_Undefined)) known_.insert(name_of(s));
        }
    }

    // What is missing or defined twice in a snippet's object, as the linker today would say it; and what it defines.
    std::string check(CompiledCode& c) const {
        const Bytes& object = c.object;
        auto file = llvm::object::ObjectFile::createObjectFile(
            llvm::MemoryBufferRef(llvm::StringRef(reinterpret_cast<const char*>(object.data()), object.size()), "snippet"));
        if (!file) return llvm::toString(file.takeError());
        std::string wrong;
        for (const llvm::object::SymbolRef& s : (*file)->symbols()) {
            using Ref = llvm::object::SymbolRef;
            uint32_t flags = flags_of(s);
            if (!(flags & Ref::SF_Global) || (flags & Ref::SF_FormatSpecific)) continue;
            std::string name = name_of(s);
            if (flags & Ref::SF_Undefined) {
                if (!(flags & Ref::SF_Weak) && !known_.contains(name) && !kLinkers.contains(name)) wrong += "not defined anywhere: " + name + "\n";
            } else if (flags & Ref::SF_Hidden) {
                // Each piece of code keeps its own.
            } else if (flags & Ref::SF_Weak) {
                c.weak.push_back(name);
            } else {
                if (strong_.contains(name)) wrong += "already defined by an earlier snippet: " + name + "\n";
                c.strong.push_back(name);
            }
        }
        return checks_ ? wrong : std::string();
    }

    // Later snippets may use what this one defines.
    void add(const CompiledCode& c) {
        known_.insert(c.strong.begin(), c.strong.end());
        known_.insert(c.weak.begin(), c.weak.end());
        strong_.insert(c.strong.begin(), c.strong.end());
    }

    bool known(const std::string& name) const { return known_.contains(name); }

private:
    // What the linker itself provides.
    static inline const std::set<std::string> kLinkers = {"__dso_handle", "_GLOBAL_OFFSET_TABLE_"};
    static uint32_t flags_of(const llvm::object::BasicSymbolRef& s) { return llvm::cantFail(s.getFlags()); }
    static std::string name_of(const llvm::object::SymbolRef& s) { return llvm::cantFail(s.getName()).str(); }

    bool checks_;
    std::unordered_set<std::string> known_, strong_;
};

// Clang's messages as text. With a brace missing, Clang 18 asks for the rest of the snippet forever, so its limit on errors is the end.
class Messages final : public clang::TextDiagnosticPrinter {
public:
    using clang::TextDiagnosticPrinter::TextDiagnosticPrinter;
    std::function<void()> when_too_many;

    void HandleDiagnostic(clang::DiagnosticsEngine::Level level, const clang::Diagnostic& message) override {
        clang::TextDiagnosticPrinter::HandleDiagnostic(level, message);
        if (message.getID() == clang::diag::fatal_too_many_errors && when_too_many) when_too_many();
    }
};

// One Clang-REPL session that never has an execution engine.
class Session {
public:
    Session(const Options& o) : options_(o) {
        std::vector<std::string> args = {"-std=c++20", o.engine.optimize, "-resource-dir", o.engine.resource_dir, "-fPIC", "-fno-addrsig"};
        args.insert(args.end(), o.clang.begin(), o.clang.end());
        if (!o.other_machine)
            for (std::string& a : target_args()) args.push_back(std::move(a));
        for (std::string& a : library_header_args(o.engine.resource_dir)) args.push_back(std::move(a));
        for (const std::string& dir : o.engine.include_dirs) args.push_back("-I" + dir);
        std::vector<const char*> argv;
        for (const std::string& a : args) argv.push_back(a.c_str());
        clang::IncrementalCompilerBuilder builder;
        builder.SetCompilerArgs(argv);
        std::unique_ptr<clang::CompilerInstance> ci = must(builder.CreateCpp());
        messages_ = new Messages(diag_os_, &ci->getDiagnosticOpts());
        ci->getDiagnostics().setClient(messages_, true);
        // Parsing makes plain code; it is optimized once, when all of a snippet is in one module.
        ci->getCodeGenOpts().DisableLLVMPasses = 1;
        interp_ = must(clang::Interpreter::create(std::move(ci)));
    }

    // Takes a snippet that compiled before into this session, for its names; no code is made for it.
    bool declare(const Snippet& s) { return parse(s, split_includes(s.source, s.number), nullptr, nullptr); }

    // Takes in a whole board as one text, already split and nested.
    bool declare(const std::string& text, const std::string& path) {
        path_ = path;
        return input(text, nullptr) != nullptr;
    }

    // Finds out whether a snippet parses.
    CompiledCode try_out(const Snippet& s, uint64_t received) {
        CompiledCode c;
        c.number = s.number;
        c.stamps.received = received;
        c.stamps.began = now_ns();
        diag_.clear();
        c.ok = declare(s);
        c.diagnostics = readable(diag_);
        return c;
    }

    // Called with the messages so far when Clang has reported all the errors it will.
    void when_too_many_errors(std::function<void(const std::string&)> then) {
        messages_->when_too_many = [this, then = std::move(then)] { then(readable(diag_)); };
    }

    // Clang takes out every input of the snippet that failed, the one it failed on included.
    void undo() {
        if (llvm::Error e = interp_->Undo(inputs_)) fail(llvm::toString(std::move(e)));
    }

    // Clang's clean-up loses each namespace the failed input had opened again; this makes the one before it visible.
    void mend() {
        clang::TranslationUnitDecl* failed = interp_->getCompilerInstance()->getASTContext().getTranslationUnitDecl();
        for (clang::Decl* d : failed->decls())
            if (auto* ns = llvm::dyn_cast<clang::NamespaceDecl>(d); ns && ns->getPreviousDecl()) failed->makeDeclVisibleInContext(ns->getPreviousDecl());
    }

    // What Clang was given for the last snippet, and the namespace it left open to later ones.
    const std::string& text() const { return text_; }
    const std::string& path() const { return path_; }

    CompiledCode compile(const Snippet& s, const Names& names, uint64_t received) {
        CompiledCode c;
        c.number = s.number;
        c.source = s.source;
        c.stamps.received = received;
        c.stamps.began = now_ns();
        diag_.clear();
        const std::string before = path_;
        Split split = split_includes(s.source, s.number);
        if (!split.error.empty()) {
            c.diagnostics = split.error;
            return c;
        }
        c.damaged = true;
        std::vector<std::unique_ptr<llvm::Module>> parts;
        if (!parse(s, split, &parts, &c.records)) return failed(c, before);
        c.stamps.parsed = now_ns();
        llvm::Module& m = *parts.front();
        for (size_t i = 1; i < parts.size(); ++i)
            if (llvm::Linker::linkModules(m, std::move(parts[i]))) return failed(c, before);
        share_statics(m);
        if (options_.once) leave_out_known(m, names, options_.lean);
        c.start = add_start(m, s.number);
        backend(m, clang::Backend_EmitNothing, nullptr);
        c.stamps.optimized = now_ns();
        llvm::SmallVector<char, 0> object;
        backend(m, clang::Backend_EmitObj, std::make_unique<llvm::raw_svector_ostream>(object));
        if (interp_->getCompilerInstance()->getDiagnostics().hasErrorOccurred()) return failed(c, before);
        auto* bytes = reinterpret_cast<const std::byte*>(object.data());
        c.object.assign(bytes, bytes + object.size());
        c.stamps.emitted = now_ns();
        if (std::string wrong = names.check(c); !wrong.empty()) {
            diag_ += wrong;
            return failed(c, before);
        }
        c.stamps.checked = now_ns();
        std::string error;
        if (options_.library) c.library = link({&c.object}, options_.scratch, &error);
        if (!error.empty()) {
            diag_ += error;
            return failed(c, before);
        }
        if (!options_.object) c.object.clear();
        c.stamps.linked = now_ns();
        c.ok = true;
        c.damaged = false;
        c.diagnostics = readable(diag_);
        return c;
    }

private:
    using Modules = std::vector<std::unique_ptr<llvm::Module>>;

    template <class T> static T must(llvm::Expected<T> e) {
        if (!e) fail("Clang-REPL: " + llvm::toString(e.takeError()));
        return std::move(*e);
    }

    CompiledCode& failed(CompiledCode& c, const std::string& before) {
        path_ = before;
        c.records.clear();
        c.diagnostics = readable(diag_);
        return c;
    }

    // Parses a snippet as today's engine does: its includes, then its body in its own nested namespace, then its statements.
    bool parse(const Snippet& s, const Split& split, Modules* parts, std::vector<Record>* records) {
        text_ = split.includes;
        inputs_ = 0;
        if (!split.includes.empty() && !input(split.includes, parts)) return false;
        std::string ns = path_ + "::" + kSnippetPrefix + std::to_string(s.number);
        std::string head = "namespace " + ns + " {\n#line 1 \"snippet-" + std::to_string(s.number) + "\"\n";
        const std::string nested = head + split.body + "\n}\n";
        text_ += "\n" + nested;
        const clang::TranslationUnitDecl* body = input(nested, parts);
        if (!body) return false;
        const clang::CompilerInstance& ci = *interp_->getCompilerInstance();
        if (records) collect_records(ci.getASTContext(), body, *records);
        std::vector<StatementSpan> statements = top_level_statements(ci, body, head.size(), split.body);
        if (!statements.empty()) {
            const std::string initializers = head + statements_as_initializers(split.body, statements) + "\n}\n";
            text_ += initializers;
            if (!input(initializers, parts)) return false;
        }
        path_ = ns;
        return true;
    }

    const clang::TranslationUnitDecl* input(const std::string& code, Modules* parts) {
        ++inputs_;
        auto part = interp_->Parse(code);
        if (!part) {
            std::string why = llvm::toString(part.takeError());
            if (diag_.empty()) diag_ = why + "\n";
            return nullptr;
        }
        if (parts) parts->push_back(std::move(part->TheModule));
        else part->TheModule.reset();
        return part->TUPart;
    }

    // A snippet's static variable is one variable for every later snippet too, so its name leaves the object; the session's namespaces keep it unique.
    static void share_statics(llvm::Module& m) {
        for (llvm::GlobalVariable& g : m.globals()) {
            if (!g.hasInternalLinkage() || g.isDeclaration() || !g.getName().contains("4__dv")) continue;
            g.setLinkage(llvm::GlobalValue::WeakODRLinkage);
            g.setDSOLocal(false);
        }
    }

    // Inline code that exists already is used from there; the optimizer still sees its body.
    static void leave_out_known(llvm::Module& m, const Names& names, bool lean) {
        // Before it is optimized, code this long is hardly ever inlined.
        constexpr unsigned kLarge = 200;
        std::set<const llvm::GlobalObject*> aliased;
        for (const llvm::GlobalAlias& a : m.aliases()) aliased.insert(a.getAliaseeObject());
        for (llvm::GlobalObject& g : m.global_objects()) {
            // Each object is linked as a whole, so nothing needs a group.
            g.setComdat(nullptr);
            if (g.isDeclaration() || !g.isWeakForLinker() || !g.hasDefaultVisibility() || g.isThreadLocal() || aliased.contains(&g)) continue;
            if (!names.known(g.getName().str())) continue;
            auto* function = llvm::dyn_cast<llvm::Function>(&g);
            if (lean && function && function->getInstructionCount() > kLarge) function->deleteBody();
            else g.setLinkage(llvm::GlobalValue::AvailableExternallyLinkage);
        }
    }

    // One function that runs the snippet's initializers in order, in place of the list a loader runs by itself.
    static std::string add_start(llvm::Module& m, uint32_t number) {
        std::string name = "dv_start_" + std::to_string(number);
        auto* type = llvm::FunctionType::get(llvm::Type::getVoidTy(m.getContext()), false);
        auto* start = llvm::Function::Create(type, llvm::GlobalValue::ExternalLinkage, name, m);
        llvm::IRBuilder<> code(llvm::BasicBlock::Create(m.getContext(), "", start));
        if (llvm::GlobalVariable* list = m.getGlobalVariable("llvm.global_ctors")) {
            for (llvm::Value* entry : llvm::cast<llvm::ConstantArray>(list->getInitializer())->operands())
                code.CreateCall(type, llvm::cast<llvm::ConstantStruct>(entry)->getOperand(1));
            list->eraseFromParent();
        }
        code.CreateRetVoid();
        return name;
    }

    // Clang's own optimizer and code generator, for its own target: the optimizer first, then with it off, the object file.
    void backend(llvm::Module& m, clang::BackendAction action, std::unique_ptr<llvm::raw_pwrite_stream> out) {
        clang::CompilerInstance& ci = *interp_->getCompilerInstance();
        clang::CodeGenOptions options = ci.getCodeGenOpts();
        options.DisableLLVMPasses = action != clang::Backend_EmitNothing;
        clang::EmitBackendOutput(ci.getDiagnostics(), ci.getHeaderSearchOpts(), options, ci.getTargetOpts(), ci.getLangOpts(),
                                 ci.getTarget().getDataLayoutString(), &m, action, &ci.getVirtualFileSystem(), std::move(out));
    }

    Options options_;
    std::string diag_;
    llvm::raw_string_ostream diag_os_{diag_};
    // Clang owns it.
    Messages* messages_ = nullptr;
    std::unique_ptr<clang::Interpreter> interp_;
    std::string path_{kSessionNs}, text_;
    // How many inputs the last snippet was given to Clang as.
    unsigned inputs_ = 0;
};

} // namespace
