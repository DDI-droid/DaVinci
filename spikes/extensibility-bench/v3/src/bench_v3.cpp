// v3: one growing clang::Interpreter session (A), A + PCH + auto-Undo (B), per-behavior ORC JITDylibs from a PCH (C).
#include <clang/Basic/Diagnostic.h>
#include <clang/Basic/DiagnosticOptions.h>
#include <clang/CodeGen/CodeGenAction.h>
#include <clang/Frontend/CompilerInstance.h>
#include <clang/Frontend/CompilerInvocation.h>
#include <clang/Frontend/FrontendActions.h>
#include <clang/Frontend/TextDiagnosticBuffer.h>
#include <clang/Frontend/Utils.h>
#include <clang/Interpreter/Interpreter.h>
#include <llvm/ExecutionEngine/Orc/ExecutionUtils.h>
#include <llvm/ExecutionEngine/Orc/JITTargetMachineBuilder.h>
#include <llvm/ExecutionEngine/Orc/LLJIT.h>
#include <llvm/ExecutionEngine/Orc/ObjectLinkingLayer.h>
#include <llvm/IR/LegacyPassManager.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/Support/Error.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Target/TargetMachine.h>

#include <malloc.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

#include "harness.h"
#include "scene_api.h"

#ifndef RESOURCE_DIR
#error RESOURCE_DIR
#endif
#ifndef SRC_DIR
#error SRC_DIR
#endif

static const std::string SHM = "/dev/shm/dvsnip";

namespace dv {
struct HostElement : Element {
    int k;
    HostElement(uint64_t id, int k) : Element(id), k(k) {}
    int kind() const override { return 40 + k; }
};
static World g_world;
static uint64_t g_next = 1;
World* world() { return &g_world; }
Element* World::create(int kind) {
    auto* e = new HostElement(g_next++, kind);
    elements.push_back(e);
    return e;
}
Element* World::find(uint64_t id) {
    for (auto* e : elements)
        if (e->id() == id) return e;
    return nullptr;
}
void World::attach(Element* e, Behavior* b) { behaviors[e] = b; }
void World::tickAll(double dt) {
    for (auto& [e, b] : behaviors) b->tick(*e, dt);
}
void World::report(long v) { reports.push_back(v); }
size_t World::behaviorCount() const { return behaviors.size(); }
} // namespace dv

static std::unordered_map<std::string, void*> g_reg;
extern "C" __attribute__((visibility("default"))) void dv_put(const char* k, void* p) { g_reg[k] = p; }
extern "C" __attribute__((visibility("default"))) void* dv_get(const char* k) { return g_reg[k]; }

static double rssMB() {
    long pages = 0, res = 0;
    FILE* f = fopen("/proc/self/statm", "r");
    if (fscanf(f, "%ld %ld", &pages, &res) != 2) res = 0;
    fclose(f);
    return res * (sysconf(_SC_PAGESIZE) / 1048576.0);
}
static double rssTrimmedMB() {
    malloc_trim(0);
    return rssMB();
}

static std::string replaceAll(std::string s, const std::string& from, const std::string& to) {
    for (size_t p = 0; (p = s.find(from, p)) != std::string::npos; p += to.size()) s.replace(p, from.size(), to);
    return s;
}

// Same realistic behavior as v2: own component types, vectors of them, std::sort with a lambda, virtual tick.
static std::string behBody(int n) {
    static const char* T = R"(
namespace snip@N {
struct Part { float w; int id; float vel[3]; };
struct Comp { std::vector<float> samples; std::vector<Part> parts; float gain = @G.0f; int hits = 0; };
struct Beh : dv::Behavior {
  Comp c;
  bool reported = false;
  void tick(dv::Element& self, double dt) override {
    auto& t = self.transform();
    c.samples.push_back(t.x * c.gain + (float)dt);
    if (c.samples.size() > 64) c.samples.erase(c.samples.begin());
    c.parts.push_back(Part{(float)c.samples.size(), (int)c.parts.size(), {t.x, t.y, t.z}});
    std::sort(c.parts.begin(), c.parts.end(), [](const Part& a, const Part& b) { return a.w > b.w; });
    if (c.parts.size() > 16) c.parts.pop_back();
    float acc = 0;
    for (float s : c.samples) acc += s;
    t.y += acc / (float)c.samples.size() * 0.01f;
    if (self.tagCount() > @T) ++c.hits;
    for (dv::Element* ch : self.children()) ch->transform().x += (float)dt;
    if (!reported) { dv::world()->report(@N); reported = true; }
  }
};
}
)";
    std::string s = replaceAll(T, "@N", std::to_string(n));
    s = replaceAll(s, "@G", std::to_string(n % 7 + 1));
    return replaceAll(s, "@T", std::to_string(n % 5));
}
static std::string snippetA(int n) {
    return behBody(n) + replaceAll("static snip@N::Beh* snip@N_inst = [] { auto* b = new snip@N::Beh(); "
                                   "dv::world()->attach(dv::world()->create(1), b); return b; }();\n",
                                   "@N", std::to_string(n));
}
static std::string snippetC(int n) {
    return "#include \"scene_api.h\"\n" + behBody(n) +
           replaceAll("extern \"C\" dv::Behavior* dv_make_@N() { return new snip@N::Beh(); }\n", "@N", std::to_string(n));
}
static const std::string EMPTY_BEH =
    "namespace emptyb { struct Beh : dv::Behavior { void tick(dv::Element&, double) override {} }; }\n"
    "extern \"C\" dv::Behavior* dv_make_empty() { return new emptyb::Beh(); }\n";
static const std::string BAD_COMPILE = "namespace badc { struct X { int a } ; int f() { return undeclared_thing; } }\n";
static const std::string UNRES_BODY =
    "namespace unres { struct Beh : dv::Behavior { void tick(dv::Element& s, double) override {"
    " extern int dv_missing_symbol(int); s.transform().x += dv_missing_symbol(3); } }; }\n";
static const std::string UNRES_A =
    UNRES_BODY + "static unres::Beh* unres_inst = [] { auto* b = new unres::Beh(); "
                 "dv::world()->attach(dv::world()->create(1), b); return b; }();\n";
static const std::string UNRES_C =
    "#include \"scene_api.h\"\n" + UNRES_BODY + "extern \"C\" dv::Behavior* dv_make_unres() { return new unres::Beh(); }\n";

static void printPct(const char* label, const std::vector<double>& v) {
    Pct p = dv_pct(v);
    printf("%-40s n=%zu p50=%.2fms p99=%.2fms mean=%.2fms\n", label, p.n, p.p50, p.p99, p.mean);
}

static void initTargets() {
    static bool done = false;
    if (done) return;
    llvm::InitializeNativeTarget();
    llvm::InitializeNativeTargetAsmPrinter();
    llvm::InitializeNativeTargetAsmParser();
    done = true;
}

static void tickCost(const char* variant, size_t live) {
    if (live == 0) return;
    for (int w = 0; w < 5; ++w) dv::g_world.tickAll(1.0 / 60.0);
    const int iters = 100;
    double t0 = dv_now_ms();
    for (int i = 0; i < iters; ++i) dv::g_world.tickAll(1.0 / 60.0);
    double us = (dv_now_ms() - t0) * 1000.0 / (iters * (double)dv::g_world.behaviors.size());
    printf("TICK %s realistic tick: %.3f us per behavior per tick (%zu live)\n", variant, us, dv::g_world.behaviors.size());
}

static void emptyCallCost(const char* variant, dv::Behavior* (*make)()) {
    dv::Behavior* b = make();
    dv::Element* e = dv::g_world.create(9);
    const long N = 20000000;
    double best = 1e9;
    for (int rep = 0; rep < 3; ++rep) {
        double t0 = dv_now_ms();
        for (long i = 0; i < N; ++i) {
            b->tick(*e, 0.016);
            asm volatile("" ::: "memory");
        }
        best = std::min(best, (dv_now_ms() - t0) * 1e6 / N);
    }
    printf("TICK %s empty virtual tick from host: %.2f ns per call\n", variant, best);
}

// ---------- A and B: one clang::Interpreter session ----------

static std::unique_ptr<clang::Interpreter> makeInterp(const std::string& pch) {
    initTargets();
    std::vector<const char*> args = {"-std=c++20", "-O2", "-resource-dir", RESOURCE_DIR, "-I", SRC_DIR};
    if (!pch.empty()) {
        args.push_back("-include-pch");
        args.push_back(pch.c_str());
    }
    clang::IncrementalCompilerBuilder CB;
    CB.SetCompilerArgs(args);
    auto CI = CB.CreateCpp();
    if (!CI) { fprintf(stderr, "CreateCpp: %s\n", llvm::toString(CI.takeError()).c_str()); exit(2); }
    auto I = clang::Interpreter::create(std::move(*CI));
    if (!I) { fprintf(stderr, "Interpreter::create: %s\n", llvm::toString(I.takeError()).c_str()); exit(2); }
    return std::move(*I);
}

struct ReplRun {
    bool ok = false;
    double parse = 0, exec = 0;
    std::string err;
};

static ReplRun replAdd(clang::Interpreter& I, const std::string& code, bool autoUndo) {
    ReplRun r;
    double a = dv_now_ms();
    auto PTU = I.Parse(code);
    double b = dv_now_ms();
    r.parse = b - a;
    if (!PTU) { r.err = "parse: " + llvm::toString(PTU.takeError()); return r; }
    if (auto E = I.Execute(*PTU)) {
        r.err = "exec: " + llvm::toString(std::move(E));
        if (autoUndo) {
            if (auto U = I.Undo(1)) r.err += " | auto-Undo failed: " + llvm::toString(std::move(U));
            else r.err += " | auto-Undo(1) ok";
            // Undo leaves the failed module's initializer queued; one throwaway input absorbs it.
            static int flushN = 0;
            auto F = I.Parse("static int dv_flush_" + std::to_string(++flushN) + " = 0;");
            if (F) {
                if (auto FE = I.Execute(*F)) {
                    llvm::consumeError(std::move(FE));
                    llvm::consumeError(I.Undo(1));
                    r.err += " | flush absorbed a stale init";
                }
            } else llvm::consumeError(F.takeError());
        }
        return r;
    }
    r.exec = dv_now_ms() - b;
    r.ok = true;
    return r;
}

static std::string firstLine(const std::string& s) {
    auto p = s.find('\n');
    std::string f = p == std::string::npos ? s : s.substr(0, p);
    return f.size() > 220 ? f.substr(0, 220) + "..." : f;
}

static int modeRepl(bool variantB, const std::string& pch, int count) {
    const char* V = variantB ? "B" : "A";
    double r0 = rssMB();
    double t0 = dv_now_ms();
    auto I = makeInterp(variantB ? pch : "");
    double tCreate = dv_now_ms() - t0;
    t0 = dv_now_ms();
    if (!variantB || pch.empty()) {
        auto r = replAdd(*I, "#include \"scene_api.h\"", false);
        if (!r.ok) { printf("%s include failed: %s\n", V, r.err.c_str()); return 1; }
    } else {
        // Templates instantiated inside the PCH are not emitted by the incremental CodeGen; this forces the two seen missing.
        std::string probe = getenv("DV_B_WORKAROUND")
            ? "template const unsigned long& std::min<unsigned long>(const unsigned long&, const unsigned long&);\n"
              "template const unsigned long& std::max<unsigned long>(const unsigned long&, const unsigned long&);\n"
              "static int pch_probe = sizeof(dv::World);"
            : "static int pch_probe = sizeof(dv::World);";
        auto r = replAdd(*I, probe, false);
        if (!r.ok) { printf("%s PCH probe failed: %s\n", V, r.err.c_str()); return 1; }
    }
    double tHeader = dv_now_ms() - t0;
    printf("%s create=%.1fms header(%s)=%.1fms rss start=%.1f afterHeader=%.1fMB\n", V, tCreate,
           variantB && !pch.empty() ? "PCH" : "#include", tHeader, r0, rssMB());

    auto re = replAdd(*I, EMPTY_BEH, variantB);
    if (!re.ok) { printf("%s empty behavior failed: %s\n", V, re.err.c_str()); return 1; }
    auto mk = I->getSymbolAddress("dv_make_empty");
    if (!mk) { printf("%s dv_make_empty lookup: %s\n", V, llvm::toString(mk.takeError()).c_str()); return 1; }
    emptyCallCost(V, mk->toPtr<dv::Behavior* (*)()>());

    std::vector<double> total, parse, exec;
    std::vector<dv::Element*> snipElem(count + 1, nullptr);
    int fails = 0;
    for (int n = 1; n <= count; ++n) {
        size_t before = dv::g_world.elements.size();
        auto r = replAdd(*I, snippetA(n), variantB);
        if (!r.ok) {
            ++fails;
            auto u = r.err.rfind(" | ");
            printf("%s snippet %d failed: %s%s\n", V, n, firstLine(r.err).c_str(), u == std::string::npos ? "" : r.err.substr(u).c_str());
            continue;
        }
        if (dv::g_world.elements.size() > before) snipElem[n] = dv::g_world.elements.back();
        if (n == 1) printf("%s snippet #1: parse=%.2fms jit=%.2fms total=%.2fms\n", V, r.parse, r.exec, r.parse + r.exec);
        else { total.push_back(r.parse + r.exec); parse.push_back(r.parse); exec.push_back(r.exec); }
        if (n == 100 || n == 250 || n == 500 || n == count) printf("%s RSS after %d snippets: %.1fMB\n", V, n, rssMB());
    }
    printPct((std::string(V) + " steady total (2..N)").c_str(), total);
    printPct((std::string(V) + " steady parse+sema+irgen+opt").c_str(), parse);
    printPct((std::string(V) + " steady jit codegen+link+init").c_str(), exec);
    printf("%s failures during the run: %d\n", V, fails);
    tickCost(V, dv::g_world.behaviors.size());

    // Remove half: Undo can only drop the most recent inputs, so detach and delete the last half first.
    int half = count / 2;
    for (int n = count - half + 1; n <= count; ++n) {
        dv::Element* e = snipElem[n];
        if (!e) continue;
        auto it = dv::g_world.behaviors.find(e);
        if (it != dv::g_world.behaviors.end()) { delete it->second; dv::g_world.behaviors.erase(it); }
    }
    double rBefore = rssMB();
    t0 = dv_now_ms();
    auto U = I->Undo(half);
    double tUndo = dv_now_ms() - t0;
    double rAfter = rssMB(), rTrim = rssTrimmedMB();
    printf("%s Undo(%d): %s in %.1fms; RSS %.1f -> %.1fMB (after malloc_trim %.1fMB)\n", V, half,
           U ? firstLine(llvm::toString(std::move(U))).c_str() : "ok", tUndo, rBefore, rAfter, rTrim);
    int refails = 0;
    for (int n = count + 1; n <= count + half; ++n) {
        auto r = replAdd(*I, snippetA(n), variantB);
        if (!r.ok) ++refails;
    }
    printf("%s re-added %d new snippets (%d failed): RSS %.1fMB (peak before removal was %.1fMB)\n", V, half, refails,
           rssMB(), rBefore);

    auto rb = replAdd(*I, BAD_COMPILE, variantB);
    auto ra = replAdd(*I, snippetA(9001), variantB);
    printf("%s compile-error snippet: %s; next snippet: %s\n", V, rb.ok ? "unexpectedly ok" : "rejected",
           ra.ok ? "ok" : firstLine(ra.err).c_str());

    auto ru = replAdd(*I, UNRES_A, variantB);
    printf("%s unresolved-symbol snippet: %s\n", V, ru.ok ? "unexpectedly ok" : firstLine(ru.err).c_str());
    int after = 0;
    for (int k = 0; k < 3; ++k) {
        auto r = replAdd(*I, snippetA(9100 + k), variantB);
        if (r.ok) ++after;
        else printf("%s   follow-up %d: %s\n", V, k, firstLine(r.err).c_str());
    }
    printf("%s follow-up snippets after the unresolved one: %d of 3 ok\n", V, after);
    size_t live = dv::g_world.behaviors.size();
    printf("%s live behaviors still ticking: %zu\n", V, live);
    return 0;
}

// ---------- C: one ORC JITDylib per behavior, each compiled in a fresh CompilerInstance from a PCH ----------

struct CStats {
    double front = 0, back = 0, link = 0;
};

static std::unique_ptr<llvm::TargetMachine> g_tm;

static std::vector<std::string> driverArgs(const std::string& pch, const std::string& extraInc) {
    std::vector<std::string> a = {"clang++", "-std=c++20", "-O2", "-fPIC", "-resource-dir", RESOURCE_DIR, "-I", SRC_DIR};
    if (!extraInc.empty()) { a.push_back("-I"); a.push_back(extraInc); }
    if (!pch.empty()) { a.push_back("-include-pch"); a.push_back(pch); }
    return a;
}

static std::string diagText(clang::TextDiagnosticBuffer* buf) {
    std::string m;
    for (auto it = buf->err_begin(); it != buf->err_end(); ++it) m += it->second + "; ";
    return m.empty() ? "unknown error" : m;
}

static bool generatePch(const std::string& out, const std::string& header, bool incremental) {
    std::vector<std::string> a = driverArgs("", "");
    if (incremental) {
        // Match clang::Interpreter's own invocation: the driver default (PIE), plus incremental extensions.
        a.erase(std::find(a.begin(), a.end(), "-fPIC"));
        a.push_back("-Xclang");
        a.push_back("-fincremental-extensions");
        if (getenv("DV_PCH_INSTANTIATE")) a.push_back("-fpch-instantiate-templates");
    }
    a.insert(a.end(), {"-x", "c++-header", header, "-o", out});
    std::vector<const char*> av;
    for (auto& s : a) av.push_back(s.c_str());
    auto* dbuf = new clang::TextDiagnosticBuffer;
    clang::CreateInvocationOptions o;
    o.Diags = clang::CompilerInstance::createDiagnostics(new clang::DiagnosticOptions, dbuf, true);
    std::shared_ptr<clang::CompilerInvocation> inv = clang::createInvocation(av, o);
    if (!inv) { printf("PCH createInvocation failed: %s\n", diagText(dbuf).c_str()); return false; }
    inv->getFrontendOpts().OutputFile = out;
    inv->getFrontendOpts().ProgramAction = clang::frontend::GeneratePCH;
    clang::CompilerInstance CI;
    CI.setInvocation(inv);
    auto* cbuf = new clang::TextDiagnosticBuffer;
    CI.createDiagnostics(cbuf, true);
    clang::GeneratePCHAction act;
    if (!CI.ExecuteAction(act)) { printf("PCH generation failed: %s\n", diagText(cbuf).c_str()); return false; }
    return true;
}

static llvm::Expected<std::unique_ptr<llvm::MemoryBuffer>> compileToObject(const std::string& code, const std::string& name,
                                                                         const std::string& pch, CStats* st,
                                                                         const std::string& extraInc = "") {
    std::string path = SHM + "/" + name + ".cpp";
    { std::ofstream f(path); f << code; }
    double t0 = dv_now_ms();
    std::vector<std::string> a = driverArgs(pch, extraInc);
    a.insert(a.end(), {"-c", path});
    std::vector<const char*> av;
    for (auto& s : a) av.push_back(s.c_str());
    auto* dbuf = new clang::TextDiagnosticBuffer;
    clang::CreateInvocationOptions o;
    o.Diags = clang::CompilerInstance::createDiagnostics(new clang::DiagnosticOptions, dbuf, true);
    std::shared_ptr<clang::CompilerInvocation> inv = clang::createInvocation(av, o);
    if (!inv) return llvm::createStringError(llvm::inconvertibleErrorCode(), "createInvocation: " + diagText(dbuf));
    llvm::LLVMContext ctx;
    std::unique_ptr<llvm::Module> M;
    {
        clang::CompilerInstance CI;
        CI.setInvocation(inv);
        auto* cbuf = new clang::TextDiagnosticBuffer;
        CI.createDiagnostics(cbuf, true);
        clang::EmitLLVMOnlyAction act(&ctx);
        if (!CI.ExecuteAction(act))
            return llvm::createStringError(llvm::inconvertibleErrorCode(), "compile: " + diagText(cbuf));
        M = act.takeModule();
    }
    double t1 = dv_now_ms();
    llvm::SmallVector<char, 0> buf;
    {
        llvm::raw_svector_ostream os(buf);
        llvm::legacy::PassManager PM;
        if (g_tm->addPassesToEmitFile(PM, os, nullptr, llvm::CodeGenFileType::ObjectFile))
            return llvm::createStringError(llvm::inconvertibleErrorCode(), "target cannot emit objects");
        PM.run(*M);
    }
    M.reset();
    double t2 = dv_now_ms();
    if (st) { st->front = t1 - t0; st->back = t2 - t1; }
    return llvm::MemoryBuffer::getMemBufferCopy(llvm::StringRef(buf.data(), buf.size()), name + ".o");
}

static std::unique_ptr<llvm::orc::LLJIT> makeJit() {
    initTargets();
    auto J = llvm::cantFail(llvm::orc::LLJITBuilder().create());
    J->getMainJITDylib().addGenerator(llvm::cantFail(
        llvm::orc::DynamicLibrarySearchGenerator::GetForCurrentProcess(J->getDataLayout().getGlobalPrefix())));
    return J;
}

static void makeTM() {
    if (g_tm) return;
    initTargets();
    auto JTMB = llvm::cantFail(llvm::orc::JITTargetMachineBuilder::detectHost());
    JTMB.setCodeGenOptLevel(llvm::CodeGenOptLevel::Aggressive);
    JTMB.setRelocationModel(llvm::Reloc::PIC_);
    g_tm = llvm::cantFail(JTMB.createTargetMachine());
}

static int g_jdCounter = 0;

struct LiveBeh {
    llvm::orc::JITDylib* jd = nullptr;
    dv::Behavior* b = nullptr;
    dv::Element* e = nullptr;
};

// Adds an object in its own JITDylib and returns the address of `sym`.
static llvm::Expected<void*> loadObject(llvm::orc::LLJIT& J, std::unique_ptr<llvm::MemoryBuffer> obj, const std::string& sym,
                                        llvm::orc::JITDylib** outJD, std::vector<llvm::orc::JITDylib*> extraLinks = {}) {
    auto& ES = J.getExecutionSession();
    auto JDE = ES.createJITDylib("beh" + std::to_string(++g_jdCounter));
    if (!JDE) return JDE.takeError();
    llvm::orc::JITDylib& JD = *JDE;
    for (auto* x : extraLinks) JD.addToLinkOrder(*x);
    JD.addToLinkOrder(J.getMainJITDylib());
    *outJD = &JD;
    if (auto E = J.addObjectFile(JD, std::move(obj))) return std::move(E);
    auto S = J.lookup(JD, sym);
    if (!S) return S.takeError();
    return S->toPtr<void*>();
}

static bool cAdd(llvm::orc::LLJIT& J, const std::string& pch, int n, CStats& st, LiveBeh* out, std::string* err,
                 std::unique_ptr<llvm::MemoryBuffer>* keepObj = nullptr) {
    auto obj = compileToObject(snippetC(n), "snip" + std::to_string(n), pch, &st);
    if (!obj) { *err = llvm::toString(obj.takeError()); return false; }
    if (keepObj) *keepObj = llvm::MemoryBuffer::getMemBufferCopy((*obj)->getBuffer(), (*obj)->getBufferIdentifier());
    double t0 = dv_now_ms();
    llvm::orc::JITDylib* jd = nullptr;
    auto p = loadObject(J, std::move(*obj), "dv_make_" + std::to_string(n), &jd);
    st.link = dv_now_ms() - t0;
    if (!p) {
        *err = llvm::toString(p.takeError());
        if (jd) llvm::consumeError(J.getExecutionSession().removeJITDylib(*jd));
        return false;
    }
    auto make = reinterpret_cast<dv::Behavior* (*)()>(*p);
    out->jd = jd;
    out->b = make();
    out->e = dv::g_world.create(1);
    dv::g_world.attach(out->e, out->b);
    return true;
}

static void cRemove(llvm::orc::LLJIT& J, LiveBeh& lb) {
    dv::g_world.behaviors.erase(lb.e);
    delete lb.b;
    if (auto E = J.getExecutionSession().removeJITDylib(*lb.jd)) printf("C removeJITDylib error: %s\n", llvm::toString(std::move(E)).c_str());
    lb = LiveBeh{};
}

static int modeC(const std::string& pch, int count) {
    makeTM();
    double r0 = rssMB();
    double t0 = dv_now_ms();
    auto J = makeJit();
    double tCreate = dv_now_ms() - t0;
    bool jitlink = dynamic_cast<llvm::orc::ObjectLinkingLayer*>(&J->getObjLinkingLayer()) != nullptr;
    printf("C LLJIT create=%.1fms linker=%s rss start=%.1fMB\n", tCreate, jitlink ? "JITLink" : "RuntimeDyld", r0);

    {
        CStats st;
        auto obj = compileToObject("#include \"scene_api.h\"\n" + EMPTY_BEH, "empty", pch, &st);
        if (!obj) { printf("C empty behavior compile: %s\n", llvm::toString(obj.takeError()).c_str()); return 1; }
        llvm::orc::JITDylib* jd = nullptr;
        auto p = loadObject(*J, std::move(*obj), "dv_make_empty", &jd);
        if (!p) { printf("C empty behavior load: %s\n", llvm::toString(p.takeError()).c_str()); return 1; }
        emptyCallCost("C", reinterpret_cast<dv::Behavior* (*)()>(*p));
    }

    std::map<int, LiveBeh> live;
    std::vector<double> total, front, back, link;
    int fails = 0;
    for (int n = 1; n <= count; ++n) {
        CStats st;
        LiveBeh lb;
        std::string err;
        if (!cAdd(*J, pch, n, st, &lb, &err)) { ++fails; printf("C snippet %d failed: %s\n", n, firstLine(err).c_str()); continue; }
        live[n] = lb;
        double tot = st.front + st.back + st.link;
        if (n == 1) printf("C snippet #1: frontend=%.2fms codegen=%.2fms jitlink=%.2fms total=%.2fms\n", st.front, st.back, st.link, tot);
        else { total.push_back(tot); front.push_back(st.front); back.push_back(st.back); link.push_back(st.link); }
        if (n == 100 || n == 250 || n == 500 || n == count) printf("C RSS after %d snippets: %.1fMB\n", n, rssMB());
    }
    printPct("C steady total (2..N)", total);
    printPct("C steady frontend (parse..opt, PCH)", front);
    printPct("C steady codegen to object", back);
    printPct("C steady JIT add+link+lookup", link);
    printf("C failures during the run: %d\n", fails);
    tickCost("C", live.size());

    double rBefore = rssMB();
    int removed = 0;
    t0 = dv_now_ms();
    for (auto& [n, lb] : live)
        if (n % 2 == 0 && lb.jd) { cRemove(*J, lb); ++removed; }
    double tRemove = dv_now_ms() - t0;
    double rAfter = rssMB(), rTrim = rssTrimmedMB();
    printf("C removed %d behaviors (every other one) in %.1fms; RSS %.1f -> %.1fMB (after malloc_trim %.1fMB)\n", removed,
           tRemove, rBefore, rAfter, rTrim);
    int refails = 0;
    for (int n = count + 1; n <= count + removed; ++n) {
        CStats st;
        LiveBeh lb;
        std::string err;
        if (!cAdd(*J, pch, n, st, &lb, &err)) ++refails;
        else live[n] = lb;
    }
    printf("C re-added %d new behaviors (%d failed): RSS %.1fMB (peak before removal was %.1fMB)\n", removed, refails, rssMB(),
           rBefore);

    {
        CStats st;
        auto obj = compileToObject(BAD_COMPILE, "bad", pch, &st);
        printf("C compile-error snippet: %s\n", obj ? "unexpectedly ok" : firstLine(llvm::toString(obj.takeError())).c_str());
        LiveBeh lb;
        std::string err;
        bool ok = cAdd(*J, pch, 9001, st, &lb, &err);
        if (ok) live[9001] = lb;
        printf("C next behavior after it: %s\n", ok ? "ok" : firstLine(err).c_str());
    }
    {
        CStats st;
        auto obj = compileToObject(UNRES_C, "unres", pch, &st);
        if (!obj) { printf("C unresolved snippet did not compile: %s\n", llvm::toString(obj.takeError()).c_str()); return 1; }
        llvm::orc::JITDylib* jd = nullptr;
        auto p = loadObject(*J, std::move(*obj), "dv_make_unres", &jd);
        printf("C unresolved-symbol behavior: %s\n", p ? "unexpectedly ok" : firstLine(llvm::toString(p.takeError())).c_str());
        if (jd) {
            auto E = J->getExecutionSession().removeJITDylib(*jd);
            printf("C   removing its JITDylib: %s\n", E ? llvm::toString(std::move(E)).c_str() : "ok");
        }
        int ok = 0;
        for (int k = 0; k < 3; ++k) {
            LiveBeh lb;
            std::string err;
            if (cAdd(*J, pch, 9100 + k, st, &lb, &err)) { ++ok; live[9100 + k] = lb; }
            else printf("C   follow-up %d: %s\n", k, firstLine(err).c_str());
        }
        printf("C follow-up behaviors after the unresolved one: %d of 3 ok\n", ok);
    }
    double t1 = dv_now_ms();
    for (int i = 0; i < 10; ++i) dv::g_world.tickAll(1.0 / 60.0);
    printf("C live behaviors still ticking: %zu (10 ticks in %.1fms)\n", dv::g_world.behaviors.size(), dv_now_ms() - t1);
    return 0;
}

// ---------- rebuild a fresh session with N live behaviors ----------

static int modeRebuild(const std::string& variant, const std::string& pch, int N) {
    if (variant == "A" || variant == "B") {
        bool b = variant == "B";
        double t0 = dv_now_ms();
        auto I = makeInterp(b ? pch : "");
        std::string probe = getenv("DV_B_WORKAROUND")
            ? "template const unsigned long& std::min<unsigned long>(const unsigned long&, const unsigned long&);\n"
              "template const unsigned long& std::max<unsigned long>(const unsigned long&, const unsigned long&);\n"
              "static int pch_probe = sizeof(dv::World);"
            : "static int pch_probe = sizeof(dv::World);";
        auto h = b ? replAdd(*I, probe, false) : replAdd(*I, "#include \"scene_api.h\"", false);
        if (!h.ok) { printf("REBUILD %s header failed: %s\n", variant.c_str(), h.err.c_str()); return 1; }
        int fails = 0;
        for (int n = 1; n <= N; ++n)
            if (!replAdd(*I, snippetA(n), b).ok) ++fails;
        printf("REBUILD %s N=%d: fresh session + %d behaviors from source in %.1fms (%d failed), RSS %.1fMB\n", variant.c_str(), N,
               N, dv_now_ms() - t0, fails, rssMB());
        return 0;
    }
    makeTM();
    std::vector<std::unique_ptr<llvm::MemoryBuffer>> cache(N + 1);
    {
        double t0 = dv_now_ms();
        auto J = makeJit();
        int fails = 0;
        for (int n = 1; n <= N; ++n) {
            CStats st;
            LiveBeh lb;
            std::string err;
            if (!cAdd(*J, pch, n, st, &lb, &err, &cache[n])) ++fails;
        }
        printf("REBUILD C N=%d: fresh JIT + %d behaviors compiled from source in %.1fms (%d failed)\n", N, N, dv_now_ms() - t0, fails);
        dv::g_world.behaviors.clear();
    }
    double t0 = dv_now_ms();
    auto J2 = makeJit();
    int fails = 0;
    for (int n = 1; n <= N; ++n) {
        if (!cache[n]) { ++fails; continue; }
        llvm::orc::JITDylib* jd = nullptr;
        auto p = loadObject(*J2, std::move(cache[n]), "dv_make_" + std::to_string(n), &jd);
        if (!p) { ++fails; llvm::consumeError(p.takeError()); continue; }
        dv::g_world.attach(dv::g_world.create(1), reinterpret_cast<dv::Behavior* (*)()>(*p)());
    }
    printf("REBUILD C N=%d: fresh JIT + %d behaviors from cached objects in %.1fms (%d failed)\n", N, N, dv_now_ms() - t0, fails);
    return 0;
}

// ---------- C: sharing an agent-defined component type across behaviors ----------

static const char* AGENT_TYPES_V1 = R"(#pragma once
#include <vector>
namespace agent {
struct SharedComp { float a = 1; int b = 2; std::vector<int> v; float sum() const { float s = a + b; for (int x : v) s += x; return s; } };
struct Shape { virtual ~Shape() = default; virtual float area() const = 0; };
struct Circle : Shape { float r; explicit Circle(float r) : r(r) {} float area() const override { return 3.0f * r * r; } };
float strongHelper(const SharedComp& c);
}
)";
static const char* AGENT_TYPES_V2 = R"(#pragma once
#include <vector>
namespace agent {
struct SharedComp { int extra = 7; float a = 1; int b = 2; std::vector<int> v; float sum() const { float s = a + b; for (int x : v) s += x; return s; } };
}
)";
static const char* PRODUCER = R"(#include "agent_types.h"
extern "C" void dv_put(const char*, void*);
float agent::strongHelper(const agent::SharedComp& c) { return c.sum() * 2; }
extern "C" int producer_run() {
  auto* c = new agent::SharedComp(); c->v = {1, 2, 3};
  dv_put("comp", c);
  dv_put("shape", static_cast<agent::Shape*>(new agent::Circle(2.0f)));
  return 1;
}
)";
static const char* CONSUMER1 = R"(#include "agent_types.h"
extern "C" void* dv_get(const char*);
extern "C" float consumer_sum() { return static_cast<agent::SharedComp*>(dv_get("comp"))->sum(); }
extern "C" float consumer_area() { return static_cast<agent::Shape*>(dv_get("shape"))->area(); }
extern "C" int consumer_dyncast() { return dynamic_cast<agent::Circle*>(static_cast<agent::Shape*>(dv_get("shape"))) != nullptr; }
)";
static const char* CONSUMER2 = R"(#include "agent_types.h"
extern "C" void* dv_get(const char*);
extern "C" float consumer_strong() { return agent::strongHelper(*static_cast<agent::SharedComp*>(dv_get("comp"))); }
)";
static const char* CONSUMER3 = R"(#include "agent_types.h"
extern "C" void* dv_get(const char*);
extern "C" float consumer_v2_sum() { return static_cast<agent::SharedComp*>(dv_get("comp"))->sum(); }
)";

static void writeFile(const std::string& p, const char* s) { std::ofstream f(p); f << s; }

template <class F>
static void inChild(const char* label, F f) {
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) { f(); fflush(stdout); _exit(0); }
    int st = 0;
    waitpid(pid, &st, 0);
    if (WIFSIGNALED(st)) printf("SHARE %s: child killed by signal %d (%s)\n", label, WTERMSIG(st), strsignal(WTERMSIG(st)));
    else printf("SHARE %s: child exited %d\n", label, WEXITSTATUS(st));
}

static int modeShare(const std::string& pch) {
    makeTM();
    std::string d1 = SHM + "/types_v1", d2 = SHM + "/types_v2";
    mkdir(d1.c_str(), 0755);
    mkdir(d2.c_str(), 0755);
    writeFile(d1 + "/agent_types.h", AGENT_TYPES_V1);
    writeFile(d2 + "/agent_types.h", AGENT_TYPES_V2);
    auto J = makeJit();
    auto obj = [&](const char* src, const char* name, const std::string& inc) {
        CStats st;
        auto o = compileToObject(src, name, pch, &st, inc);
        if (!o) { printf("SHARE compile %s: %s\n", name, llvm::toString(o.takeError()).c_str()); exit(1); }
        return std::move(*o);
    };
    llvm::orc::JITDylib *P = nullptr, *Q1 = nullptr, *Q2 = nullptr, *Q2b = nullptr, *Q3 = nullptr;
    auto pRun = loadObject(*J, obj(PRODUCER, "producer", d1), "producer_run", &P);
    if (!pRun) { printf("SHARE producer load: %s\n", llvm::toString(pRun.takeError()).c_str()); return 1; }
    reinterpret_cast<int (*)()>(*pRun)();
    printf("SHARE producer ran in its own JITDylib\n");

    auto q1sum = loadObject(*J, obj(CONSUMER1, "consumer1", d1), "consumer_sum", &Q1);
    if (!q1sum) { printf("SHARE consumer1 load: %s\n", llvm::toString(q1sum.takeError()).c_str()); return 1; }
    auto q1area = llvm::cantFail(J->lookup(*Q1, "consumer_area")).toPtr<float (*)()>();
    auto q1dyn = llvm::cantFail(J->lookup(*Q1, "consumer_dyncast")).toPtr<int (*)()>();
    printf("SHARE header-only type + inline method across JITDylibs: sum=%.1f (expect 9.0)\n", reinterpret_cast<float (*)()>(*q1sum)());
    printf("SHARE virtual call on an object made in another JITDylib: area=%.1f (expect 12.0)\n", q1area());
    printf("SHARE dynamic_cast across JITDylibs: %s\n", q1dyn() ? "succeeded" : "FAILED (returned null)");

    auto q2 = loadObject(*J, obj(CONSUMER2, "consumer2", d1), "consumer_strong", &Q2);
    printf("SHARE non-inline function defined in another behavior, default link order: %s\n",
           q2 ? "unexpectedly linked" : firstLine(llvm::toString(q2.takeError())).c_str());
    if (Q2) llvm::consumeError(J->getExecutionSession().removeJITDylib(*Q2));
    auto q2b = loadObject(*J, obj(CONSUMER2, "consumer2b", d1), "consumer_strong", &Q2b, {P});
    if (!q2b) { printf("SHARE consumer2 with producer in link order: %s\n", llvm::toString(q2b.takeError()).c_str()); return 1; }
    auto strongFn = reinterpret_cast<float (*)()>(*q2b);
    printf("SHARE same function with the producer's JITDylib in its link order: %.1f (expect 18.0)\n", strongFn());

    auto q3 = loadObject(*J, obj(CONSUMER3, "consumer3", d2), "consumer_v2_sum", &Q3);
    if (q3) printf("SHARE header changed (field added), new behavior reads an old object: sum=%.1f (expect 9.0; silent mismatch if not)\n",
                   reinterpret_cast<float (*)()>(*q3)());

    inChild("remove producer JITDylib, then virtual call on its object", [&] {
        auto E = J->getExecutionSession().removeJITDylib(*P);
        printf("SHARE   removeJITDylib(producer) with live dependents: %s\n", E ? llvm::toString(std::move(E)).c_str() : "returned ok");
        printf("SHARE   area=%.1f\n", q1area());
    });
    inChild("remove producer JITDylib, then call the function linked from it", [&] {
        llvm::consumeError(J->getExecutionSession().removeJITDylib(*P));
        printf("SHARE   strong=%.1f\n", strongFn());
    });
    return 0;
}

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IOLBF, 0);
    mkdir(SHM.c_str(), 0755);
    std::string mode = argc > 1 ? argv[1] : "";
    std::string pchC = SHM + "/scene_api_c.pch", pchB = SHM + "/scene_api_b.pch";
    if (mode == "pch") {
        double t0 = dv_now_ms();
        bool c = generatePch(pchC, std::string(SRC_DIR) + "/scene_api.h", false);
        double t1 = dv_now_ms();
        bool b = generatePch(pchB, std::string(SRC_DIR) + "/scene_api.h", true);
        printf("PCH C-style %s in %.1fms, B-style %s in %.1fms\n", c ? "ok" : "FAILED", t1 - t0, b ? "ok" : "FAILED", dv_now_ms() - t1);
        return c && b ? 0 : 1;
    }
    int count = argc > 2 ? atoi(argv[2]) : 500;
    if (mode == "A") return modeRepl(false, "", count);
    if (mode == "B") return modeRepl(true, argc > 3 ? (std::string(argv[3]) == "nopch" ? "" : argv[3]) : pchB, count);
    if (mode == "C") return modeC(pchC, count);
    if (mode == "rebuild") return modeRebuild(argv[2], argv[2][0] == 'B' ? pchB : pchC, atoi(argv[3]));
    if (mode == "share") return modeShare(pchC);
    fprintf(stderr, "usage: bench_v3 pch | A N | B N [pch] | C N | rebuild A|B|C N | share\n");
    return 2;
}
