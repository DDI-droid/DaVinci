#include "compiler/library.hpp"

#include <clang/CodeGen/BackendUtil.h>
#include <lld/Common/Driver.h>
#include <llvm/Demangle/Demangle.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/Linker/Linker.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/raw_ostream.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <set>

#include "compiler/target.hpp"
#include "compiler/text.hpp"

LLD_HAS_DRIVER(elf)
LLD_HAS_DRIVER(wasm)

namespace dv::compiler {

namespace {

// How Clang names a lambda outside any function, with a number after it.
constexpr llvm::StringLiteral kLambda = "$_";

// Whether a function can be a system's or an observer's code: it is the session's and takes queries, or a world, an entity and a value, or the first of these. What makes a system of code with queries goes with it.
bool can_be_code(const llvm::Function& f) {
    const llvm::StringRef name = f.getName();
    if (f.isDeclarationForLinker() || !name.starts_with("_Z")) return false;
    if (name.contains("12query_systemI")) return true;
    if (!agents_own(name)) return false;
    if (name.contains("5QueryIJ") || name.contains("8CommandsE")) return f.getReturnType()->isVoidTy();
    if (!f.getReturnType()->isVoidTy() || f.arg_empty() || f.arg_size() > 3) return false;
    const auto takes = [&](unsigned i, bool entity) { return i >= f.arg_size() || (entity ? f.getArg(i)->getType()->isIntegerTy(64) : f.getArg(i)->getType()->isPointerTy()); };
    return takes(0, false) && takes(1, true) && takes(2, false);
}

// A static function that can be code of the board's has a name for all, as variables have: whoever uses it later uses the first one.
void share_functions(llvm::Module& part) {
    for (llvm::Function& f : part) {
        if (!f.hasLocalLinkage() || !f.hasAddressTaken() || !can_be_code(f)) continue;
        f.setLinkage(llvm::GlobalValue::WeakODRLinkage);
        f.setDSOLocal(false);
    }
}

// Calls f(number) for each numbered lambda in a name and puts what it gives in its place.
template <class F> std::string with_lambdas(llvm::StringRef name, F&& f) {
    std::string out;
    for (size_t at; (at = name.find(kLambda)) != llvm::StringRef::npos;) {
        out += name.take_front(at + kLambda.size());
        name = name.drop_front(at + kLambda.size());
        uint64_t number = 0;
        name.consumeInteger(10, number);
        out += std::to_string(f(number));
    }
    return out + name.str();
}

// Clang counts lambdas through the whole session; a function's name counts them from its snippet's first.
std::vector<Function> functions_in(const llvm::Module& m) {
    std::vector<Function> all;
    uint64_t first = UINT64_MAX;
    for (const llvm::Function& f : m) {
        if (f.hasLocalLinkage() || !can_be_code(f)) continue;
        all.push_back({f.getName().str(), without_session(llvm::demangle(f.getName())), uint8_t(f.arg_size())});
        with_lambdas(all.back().name, [&](uint64_t number) { return first = std::min(first, number); });
    }
    for (Function& f : all) f.name = with_lambdas(f.name, [&](uint64_t number) { return number - first; });
    return all;
}

// A C name is the same in each compile of a snippet, so one that loaded code has already gets a mark.
void tell_c_names_apart(llvm::Module& m, const Names& names) {
    for (llvm::GlobalObject& g : m.global_objects()) {
        const std::string name = g.getName().str();
        if (name.starts_with("_Z") || name.starts_with("llvm.") || !g.hasExternalLinkage()) continue;
        if (!g.isDeclaration()) g.setName(name + names.mark());
        if (g.isDeclaration() && !names.renamed(name).empty()) g.setName(names.renamed(name));
    }
}

// Inline code that exists already is used from there; the optimizer still sees its body.
void leave_out_known(llvm::Module& m, const Names& names) {
    std::set<const llvm::GlobalObject*> aliased;
    for (const llvm::GlobalAlias& a : m.aliases()) aliased.insert(a.getAliaseeObject());
    for (llvm::GlobalObject& g : m.global_objects()) {
        // The library is one object, so nothing needs a group.
        g.setComdat(nullptr);
        auto* variable = llvm::dyn_cast<llvm::GlobalVariable>(&g);
        if (variable && variable->hasAvailableExternallyLinkage() && (names.has(variable->getName()) || names.loaded(variable->getName()))) {
            // Of a variable made earlier only the name is right: Clang writes zero for a value it can't know.
            variable->setInitializer(nullptr);
            variable->setLinkage(llvm::GlobalValue::ExternalLinkage);
        }
        if (g.isDeclaration() || !g.isWeakForLinker() || !g.hasDefaultVisibility() || g.isThreadLocal() || aliased.contains(&g)) continue;
        if (names.has(g.getName())) g.setLinkage(llvm::GlobalValue::AvailableExternallyLinkage);
    }
}

// One function that runs the snippet's initializers in order, in place of the list a loader runs by itself.
void add_start(llvm::Module& m, const std::string& name) {
    auto* type = llvm::FunctionType::get(llvm::Type::getVoidTy(m.getContext()), false);
    auto* start = llvm::Function::Create(type, llvm::GlobalValue::ExternalLinkage, name, m);
    llvm::IRBuilder<> code(llvm::BasicBlock::Create(m.getContext(), "", start));
    if (llvm::GlobalVariable* list = m.getGlobalVariable("llvm.global_ctors")) {
        for (llvm::Value* entry : llvm::cast<llvm::ConstantArray>(list->getInitializer())->operands())
            code.CreateCall(type, llvm::cast<llvm::ConstantStruct>(entry)->getOperand(1));
        list->eraseFromParent();
    }
    code.CreateRetVoid();
}

// Clang's own optimizer and code generator, for its own target.
void write_object(clang::CompilerInstance& ci, llvm::Module& m, int file) {
    clang::CodeGenOptions options = ci.getCodeGenOpts();
    options.DisableLLVMPasses = false;
    clang::EmitBackendOutput(ci.getDiagnostics(), ci.getHeaderSearchOpts(), options, ci.getTargetOpts(), ci.getLangOpts(),
                             ci.getTarget().getDataLayoutString(), &m, clang::Backend_EmitObj, &ci.getVirtualFileSystem(),
                             std::make_unique<llvm::raw_fd_ostream>(file, /*shouldClose=*/false));
}

// From one file in memory to another. The problem, or empty.
std::string link(int object, int library, const std::vector<std::string>& against, const char* emulation) {
    const std::string from = path_of(object);
    std::vector<const char*> args = {"ld.lld", "-shared", "--threads=1", "--hash-style=gnu", "--eh-frame-hdr", "--build-id=none", "--strip-all",
                                     "-Bsymbolic-non-weak-functions", "-z", "norelro", "-o", "-", from.c_str()};
    if (emulation) {
        args.push_back("-m");
        args.push_back(emulation);
    }
    // They give each name its version, as in any program; without one the system's loader takes the oldest.
    for (const std::string& file : against) args.push_back(file.c_str());
    return run_lld(args, library);
}

} // namespace

std::string path_of(int file) { return "/proc/self/fd/" + std::to_string(file); }

std::vector<std::byte> bytes_in(int file) {
    const auto bytes = llvm::cantFail(llvm::errorOrToExpected(llvm::MemoryBuffer::getFile(path_of(file))));
    const auto* data = reinterpret_cast<const std::byte*>(bytes->getBufferStart());
    return {data, data + bytes->getBufferSize()};
}

std::string run_lld(const std::vector<const char*>& args, int file) {
    // To its standard output lld writes without a temporary file, and the child that compiles uses that for nothing else.
    dup2(file, STDOUT_FILENO);
    std::string said;
    llvm::raw_string_ostream out(said);
    const lld::DriverDef drivers[] = {{lld::Gnu, &lld::elf::link}, {lld::Wasm, &lld::wasm::link}};
    return lld::lldMain(args, out, out, drivers).retCode == 0 ? std::string() : out.str();
}

void share_variables(llvm::Module& part, llvm::StringSet<>& made) {
    for (llvm::GlobalVariable& g : part.globals()) {
        if (g.isDeclarationForLinker() || !g.getName().contains(kMangledSession)) continue;
        if (!g.hasInternalLinkage() && !g.hasExternalLinkage()) continue;
        g.setLinkage(llvm::GlobalValue::WeakODRLinkage);
        g.setDSOLocal(false);
        made.insert(g.getName());
    }
}

std::string make_library(clang::CompilerInstance& ci, std::vector<std::unique_ptr<llvm::Module>> parts, const Names& names, Code& code,
                         std::vector<std::string>* needed) {
    for (const std::unique_ptr<llvm::Module>& part : parts) share_functions(*part);
    llvm::Module& m = *parts.front();
    for (size_t i = 1; i < parts.size(); ++i)
        if (llvm::Linker::linkModules(m, std::move(parts[i]))) return "error: the snippet's parts don't fit together\n";
    // Clang's list of all it made unasked; what matters of it is known by name now.
    if (llvm::GlobalVariable* made = m.getGlobalVariable("llvm.compiler.used")) made->eraseFromParent();
    code.start = "dv_start_" + std::to_string(code.number);
    tell_c_names_apart(m, names);
    leave_out_known(m, names);
    code.functions = functions_in(m);
    add_start(m, code.start);

    const int object = memfd_create("object", MFD_CLOEXEC), library = memfd_create("library", MFD_CLOEXEC);
    write_object(ci, m, object);
    // Clang has said what is wrong.
    if (ci.getDiagnostics().hasErrorOccurred()) return "";
#if defined(__aarch64__)
    const char* emulation = llvm::StringRef(m.getTargetTriple()).starts_with("x86_64") ? target_for(TargetProcessor::X64).emulation : nullptr;
#else
    const char* emulation = llvm::StringRef(m.getTargetTriple()).starts_with("aarch64") ? target_for(TargetProcessor::Arm64).emulation : nullptr;
#endif
    if (std::string problem = link(object, library, names.libraries(), emulation); !problem.empty()) return problem;
    code.library = bytes_in(library);

    const llvm::StringRef bytes(reinterpret_cast<const char*>(code.library.data()), code.library.size());
    Symbols symbols = llvm::cantFail(symbols_of(llvm::MemoryBufferRef(bytes, "library")));
    for (std::string& name : symbols.needed)
        if (!names.exported(name)) needed->push_back(std::move(name));
    code.names = std::move(symbols.defined);
    return {};
}

} // namespace dv::compiler
