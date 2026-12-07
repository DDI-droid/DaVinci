// Embedded clang::Interpreter benchmark host. Modes: snippets | tick | live | crash.
#include <clang/AST/ASTContext.h>
#include <clang/AST/Decl.h>
#include <clang/AST/DeclCXX.h>
#include <clang/AST/RecordLayout.h>
#include <clang/Frontend/CompilerInstance.h>
#include <clang/Interpreter/Interpreter.h>
#include <clang/Interpreter/Value.h>
#include <llvm/ExecutionEngine/Orc/JITTargetMachineBuilder.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Module.h>
#include <llvm/Passes/PassBuilder.h>
#include <llvm/Support/Error.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/Target/TargetMachine.h>

#include <csetjmp>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>
#include <typeinfo>
#include <unistd.h>

#include "bench2.h"
#include "grid.h"
#include "harness.h"
#include "scene_api.h"

#ifndef RESOURCE_DIR
#error RESOURCE_DIR
#endif
#ifndef SRC_DIR
#error SRC_DIR
#endif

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

// Same definition the snippet uses, compiled AOT by the host compiler for the ABI cross-check.
struct Replicated {
    int32_t hp;
    float pos[3];
    double t;
    bool alive;
    std::vector<int> inv;
    dv::Transform xf;
    char tag[5];
    uint64_t owner;
};

static double rssMB() {
    long pages = 0, res = 0;
    FILE* f = fopen("/proc/self/statm", "r");
    if (fscanf(f, "%ld %ld", &pages, &res) != 2) res = 0;
    fclose(f);
    return res * (sysconf(_SC_PAGESIZE) / 1048576.0);
}

static std::unique_ptr<clang::Interpreter> makeInterp(const std::string& opt, bool noContract = false) {
    static bool inited = false;
    if (!inited) {
        llvm::InitializeNativeTarget();
        llvm::InitializeNativeTargetAsmPrinter();
        llvm::InitializeNativeTargetAsmParser();
        inited = true;
    }
    std::vector<const char*> args = {"-std=c++20", opt == "O0" ? "-O0" : "-O2", "-resource-dir", RESOURCE_DIR, "-I", SRC_DIR};
    if (noContract) args.push_back("-ffp-contract=off");
    clang::IncrementalCompilerBuilder CB;
    CB.SetCompilerArgs(args);
    auto CI = CB.CreateCpp();
    if (!CI) { fprintf(stderr, "CreateCpp: %s\n", llvm::toString(CI.takeError()).c_str()); exit(2); }
    auto I = clang::Interpreter::create(std::move(*CI));
    if (!I) { fprintf(stderr, "create: %s\n", llvm::toString(I.takeError()).c_str()); exit(2); }
    return std::move(*I);
}

static bool run(clang::Interpreter& I, const std::string& code, std::string* err = nullptr, clang::Value* V = nullptr) {
    if (auto E = I.ParseAndExecute(code, V)) {
        std::string s = llvm::toString(std::move(E));
        if (err) *err = s;
        return false;
    }
    return true;
}

static long long valueOf(clang::Interpreter& I, const std::string& expr, bool* ok = nullptr) {
    clang::Value V;
    bool good = run(I, expr, nullptr, &V) && V.isValid();
    if (ok) *ok = good;
    return good ? V.convertTo<long long>() : -1;
}

static std::string replaceAll(std::string s, const std::string& from, const std::string& to) {
    for (size_t p = 0; (p = s.find(from, p)) != std::string::npos; p += to.size()) s.replace(p, from.size(), to);
    return s;
}

// A realistic behavior: own component types, std::vector of them, std::sort with a lambda, virtual tick.
static std::string snippet(int n) {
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
static snip@N::Beh* snip@N_inst = [] { auto* b = new snip@N::Beh(); dv::world()->attach(dv::world()->create(1), b); return b; }();
)";
    std::string s = replaceAll(T, "@N", std::to_string(n));
    s = replaceAll(s, "@G", std::to_string(n % 7 + 1));
    return replaceAll(s, "@T", std::to_string(n % 5));
}

static void printPct(const char* label, const std::vector<double>& v) {
    Pct p = dv_pct(v);
    printf("%-34s n=%zu p50=%.2fms p99=%.2fms mean=%.2fms\n", label, p.n, p.p50, p.p99, p.mean);
}

// Items 1 + 4: include once, then N distinct behavior snippets; timing split into parse and execute.
static int modeSnippets(const std::string& opt, int count) {
    double r0 = rssMB();
    double t0 = dv_now_ms();
    auto I = makeInterp(opt);
    double tCreate = dv_now_ms() - t0;
    double r1 = rssMB();
    t0 = dv_now_ms();
    std::string err;
    if (!run(*I, "#include \"scene_api.h\"", &err)) { printf("include failed: %s\n", err.c_str()); return 1; }
    double tInclude = dv_now_ms() - t0;
    double r2 = rssMB();
    printf("OPT %s create=%.1fms include(scene_api.h)=%.1fms rss: start=%.1fMB afterCreate=%.1fMB afterInclude=%.1fMB\n",
           opt.c_str(), tCreate, tInclude, r0, r1, r2);

    std::vector<double> total, parse, exec;
    std::vector<double> first50, last50;
    int failures = 0;
    for (int n = 1; n <= count; ++n) {
        std::string code = snippet(n);
        double a = dv_now_ms();
        auto PTU = I->Parse(code);
        if (!PTU) { ++failures; printf("snippet %d parse: %s\n", n, llvm::toString(PTU.takeError()).c_str()); continue; }
        double b = dv_now_ms();
        if (auto E = I->Execute(*PTU)) { ++failures; printf("snippet %d exec: %s\n", n, llvm::toString(std::move(E)).c_str()); continue; }
        double c = dv_now_ms();
        parse.push_back(b - a);
        exec.push_back(c - b);
        total.push_back(c - a);
        if (n == 1) printf("snippet #1: parse=%.2fms exec=%.2fms total=%.2fms\n", b - a, c - b, c - a);
        if (n > 1 && n <= 51) first50.push_back(c - a);
        if (n > count - 50) last50.push_back(c - a);
        if (n % 100 == 0) printf("after %d snippets: rss=%.1fMB\n", n, rssMB());
    }
    std::vector<double> rest(total.begin() + (total.empty() ? 0 : 1), total.end());
    printPct("snippet total (excl #1)", rest);
    printPct("snippet parse+sema+irgen", parse);
    printPct("snippet jit codegen+link+init", exec);
    printPct("drift: snippets 2..51", first50);
    printPct("drift: last 50", last50);
    if (parse.size() > 100) {
        printPct("drift parse: first 50", std::vector<double>(parse.begin() + 1, parse.begin() + 51));
        printPct("drift parse: last 50", std::vector<double>(parse.end() - 50, parse.end()));
        printPct("drift exec: first 50", std::vector<double>(exec.begin() + 1, exec.begin() + 51));
        printPct("drift exec: last 50", std::vector<double>(exec.end() - 50, exec.end()));
    }
    double r3 = rssMB();
    printf("rss growth over %d snippets: %.1fMB (%.3fMB/snippet) failures=%d\n", count, r3 - r2, (r3 - r2) / count, failures);

    auto& W = *dv::world();
    t0 = dv_now_ms();
    W.tickAll(1.0 / 60);
    double tTick = dv_now_ms() - t0;
    t0 = dv_now_ms();
    W.tickAll(1.0 / 60);
    double tTick2 = dv_now_ms() - t0;
    long sum = 0;
    for (long v : W.reports) sum += v;
    long expect = (long)count * (count + 1) / 2;
    printf("host tickAll over %zu JIT behaviors: first=%.3fms second=%.3fms reports=%zu sum=%ld expected=%ld %s\n",
           W.behaviorCount(), tTick, tTick2, W.reports.size(), sum, expect, sum == expect ? "OK" : "MISMATCH");

    W.behaviors.clear();
    int undoN = count / 2;
    t0 = dv_now_ms();
    auto E = I->Undo(undoN);
    double tUndo = dv_now_ms() - t0;
    printf("Undo(%d): %s in %.1fms; rss %.1fMB -> %.1fMB\n", undoN, E ? llvm::toString(std::move(E)).c_str() : "ok", tUndo, r3, rssMB());
    std::string redo = snippet(count);
    printf("re-define snip%d after Undo: %s\n", count, run(*I, redo, &err) ? "ok" : err.c_str());
    return 0;
}

static int countAllocas(llvm::Module* M, const char* fn) {
    auto* F = M->getFunction(fn);
    if (!F) return -1;
    int n = 0;
    for (auto& BB : *F)
        for (auto& Inst : BB)
            if (llvm::isa<llvm::AllocaInst>(Inst)) ++n;
    return n;
}

static int countInsts(llvm::Module* M, const char* fn) {
    auto* F = M->getFunction(fn);
    if (!F) return -1;
    int n = 0;
    for (auto& BB : *F) n += BB.size();
    return n;
}

// Host-run LLVM O2 middle-end pipeline on the PTU's module before it is handed to the JIT.
static void runO2Pipeline(llvm::Module& M) {
    llvm::orc::JITTargetMachineBuilder JTMB{llvm::Triple(M.getTargetTriple())};
    auto TM = JTMB.createTargetMachine();
    if (!TM) { fprintf(stderr, "TM: %s\n", llvm::toString(TM.takeError()).c_str()); exit(2); }
    llvm::LoopAnalysisManager LAM;
    llvm::FunctionAnalysisManager FAM;
    llvm::CGSCCAnalysisManager CGAM;
    llvm::ModuleAnalysisManager MAM;
    llvm::PassBuilder PB(TM->get());
    PB.registerModuleAnalyses(MAM);
    PB.registerCGSCCAnalyses(CGAM);
    PB.registerFunctionAnalyses(FAM);
    PB.registerLoopAnalyses(LAM);
    PB.crossRegisterProxies(LAM, FAM, CGAM, MAM);
    auto MPM = PB.buildPerModuleDefaultPipeline(llvm::OptimizationLevel::O2);
    MPM.run(M, MAM);
}

// Item 2 (JIT rows): same tick source compiled inside the interpreter.
static int modeTick(const std::string& opt, int ticks) {
    auto I = makeInterp(opt);
    double t0 = dv_now_ms();
    auto PTU = I->Parse("#include \"bodies.h\"\n#include \"tick_body.inc\"\n");
    if (!PTU) { printf("parse: %s\n", llvm::toString(PTU.takeError()).c_str()); return 1; }
    llvm::Module* M = PTU->TheModule.get();
    int allocas = countAllocas(M, "dv_tick"), insts = countInsts(M, "dv_tick");
    double tPass = 0;
    if (opt == "O2pm") {
        double p0 = dv_now_ms();
        runO2Pipeline(*M);
        tPass = dv_now_ms() - p0;
        printf("O2 pipeline on module: allocas %d -> %d, insts %d -> %d, %.1fms\n", allocas, countAllocas(M, "dv_tick"), insts,
               countInsts(M, "dv_tick"), tPass);
    } else {
        bool optnone = M->getFunction("dv_tick")->hasFnAttribute(llvm::Attribute::OptimizeNone);
        printf("IR as handed to JIT (%s): dv_tick allocas=%d insts=%d optnone=%d\n", opt.c_str(), allocas, insts, optnone);
    }
    if (auto E = I->Execute(*PTU)) { printf("exec: %s\n", llvm::toString(std::move(E)).c_str()); return 1; }
    auto A = I->getSymbolAddress("dv_tick");
    if (!A) { printf("lookup: %s\n", llvm::toString(A.takeError()).c_str()); return 1; }
    printf("compile (parse+%sjit+lookup)=%.1fms\n", opt == "O2pm" ? "O2 passes+" : "", dv_now_ms() - t0);
    dv_run_ticks(("jit-" + opt).c_str(), A->toPtr<TickFn>(), ticks);
    return 0;
}

// Item 2 at 1k/10k/100k: brute or grid scalar tick JIT-compiled, host owns the data.
static int modeTick2(const std::string& opt, const std::string& algo, int nb, int ticks) {
    bool grid = algo == "grid";
    auto I = makeInterp(opt, grid);
    std::string err;
    double t0 = dv_now_ms();
    if (!run(*I, grid ? "#include \"grid.h\"\n#include \"grid_tick.inc\"\n" : "#include \"bodies.h\"\n#include \"tick_body.inc\"\n", &err)) {
        printf("compile failed: %s\n", err.c_str());
        return 1;
    }
    auto A = I->getSymbolAddress(grid ? "dv_grid_tick" : "dv_tick");
    if (!A) { printf("lookup: %s\n", llvm::toString(A.takeError()).c_str()); return 1; }
    double tc = dv_now_ms() - t0;
    static Body B[DV_MAXB];
    static Seg S[DV_NS];
    static SegX SX[DV_NS];
    static int ST[DV_NC + 1], IT[DV_MAXITEMS], CU[DV_NC];
    static unsigned STAMP[DV_NS], Q;
    const float DT = 1.f / 60.f;
    std::string label = "jit-" + opt + "-" + algo;
    if (grid) {
        using GridFn = void (*)(Body*, int, const SegX*, const int*, const int*, unsigned*, unsigned*, float);
        auto fn = A->toPtr<GridFn>();
        dv_bench(label, nb, ticks, [&] { dv_init(B, nb, S, DV_NS); dv_segx(SX, S, DV_NS); dv_grid_build(ST, IT, CU, SX, DV_NS); },
                 [&] { fn(B, nb, SX, ST, IT, STAMP, &Q, DT); }, [&] { return dv_checksum(B, nb); });
    } else {
        auto fn = A->toPtr<TickFn>();
        dv_bench(label, nb, ticks, [&] { dv_init(B, nb, S, DV_NS); }, [&] { fn(B, nb, S, DV_NS, DT); }, [&] { return dv_checksum(B, nb); });
    }
    printf("      jit compile of %s tick: %.1fms\n", algo.c_str(), tc);
    return 0;
}

static void reflect(clang::Interpreter& I, const std::string& code) {
    auto PTU = I.Parse(code);
    if (!PTU) { printf("reflect parse failed: %s\n", llvm::toString(PTU.takeError()).c_str()); return; }
    clang::ASTContext& Ctx = const_cast<clang::CompilerInstance*>(I.getCompilerInstance())->getASTContext();
    struct Field { std::string name, type; long off, size; };
    struct Rec { std::string name; long size, align; bool dynamic; std::vector<Field> fields; };
    std::vector<Rec> recs;
    double t0 = dv_now_ms();
    for (clang::Decl* D : PTU->TUPart->decls()) {
        auto* RD = llvm::dyn_cast<clang::CXXRecordDecl>(D);
        if (!RD || !RD->isCompleteDefinition() || RD->isImplicit()) continue;
        const clang::ASTRecordLayout& L = Ctx.getASTRecordLayout(RD);
        Rec r{RD->getNameAsString(), (long)L.getSize().getQuantity(), (long)L.getAlignment().getQuantity(), RD->isDynamicClass(), {}};
        for (clang::FieldDecl* FD : RD->fields())
            r.fields.push_back({FD->getNameAsString(), FD->getType().getAsString(), (long)(L.getFieldOffset(FD->getFieldIndex()) / 8),
                                (long)Ctx.getTypeSizeInChars(FD->getType()).getQuantity()});
        recs.push_back(r);
    }
    double tWalk = dv_now_ms() - t0;
    if (auto E = I.Execute(*PTU)) { printf("reflect exec failed: %s\n", llvm::toString(std::move(E)).c_str()); return; }
    printf("AST walk: %zu records in %.3fms\n", recs.size(), tWalk);
    for (auto& r : recs) {
        printf("  record %s size=%ld align=%ld polymorphic=%d\n", r.name.c_str(), r.size, r.align, r.dynamic);
        // Probe generated from the AST: runtime address arithmetic inside JIT code.
        std::string fn = "dv_probe_" + r.name;
        std::string probe = "extern \"C\" void " + fn + "(long* out) { auto* o = new " + r.name + "(); char* base = (char*)o; int i = 0;\n";
        for (auto& f : r.fields) probe += "out[i++] = (char*)&o->" + f.name + " - base;\n";
        probe += "out[i++] = sizeof(" + r.name + "); delete o; }";
        std::string err;
        if (!run(I, probe, &err)) { printf("  probe compile failed: %s\n", err.c_str()); continue; }
        auto A = I.getSymbolAddress(fn);
        if (!A) { printf("  probe lookup failed\n"); llvm::consumeError(A.takeError()); continue; }
        long out[64] = {0};
        A->toPtr<void (*)(long*)>()(out);
        int mism = 0;
        for (size_t i = 0; i < r.fields.size(); ++i) {
            auto& f = r.fields[i];
            bool ok = false;
            long viaOffsetof = valueOf(I, "__builtin_offsetof(" + r.name + ", " + f.name + ")", &ok);
            bool match = out[i] == f.off && viaOffsetof == f.off;
            mism += !match;
            printf("    %-6s %-22s ast_off=%-3ld size=%-3ld runtime_off=%-3ld offsetof=%-3ld %s\n", f.name.c_str(), f.type.c_str(), f.off,
                   f.size, out[i], viaOffsetof, match ? "OK" : "MISMATCH");
        }
        bool sizeOk = out[r.fields.size()] == r.size;
        printf("    sizeof: ast=%ld runtime=%ld %s; mismatches=%d\n", r.size, out[r.fields.size()], sizeOk ? "OK" : "MISMATCH", mism);
        if (r.name == "Replicated") {
            long host[] = {(long)offsetof(Replicated, hp), (long)offsetof(Replicated, pos), (long)offsetof(Replicated, t),
                           (long)offsetof(Replicated, alive), (long)offsetof(Replicated, inv), (long)offsetof(Replicated, xf),
                           (long)offsetof(Replicated, tag), (long)offsetof(Replicated, owner), (long)sizeof(Replicated)};
            int hm = 0;
            for (size_t i = 0; i <= r.fields.size(); ++i) hm += host[i] != out[i];
            printf("    host AOT-compiled identical struct vs JIT layout: %s\n", hm ? "MISMATCH" : "identical offsets+size");
        }
    }
}

// Items 3, 4b, 5, 7 in one warm session.
static int modeLive(const std::string& opt) {
    auto I = makeInterp(opt);
    std::string err;
    auto& W = *dv::world();
    if (!run(*I, "#include \"scene_api.h\"", &err)) { printf("include failed\n"); return 1; }

    printf("== live object access ==\n");
    auto* host = static_cast<dv::HostElement*>(W.create(2));
    double t0 = dv_now_ms();
    bool ok = run(*I, R"(
extern "C" long dv_live_probe(dv::Element* e) {
  e->addTag(7);
  e->addTag(9);
  e->transform().x = 3.5f;
  long k = e->kind();
  dv::Element* c = dv::world()->create(5);
  e->children().push_back(c);
  dv::world()->report(k * 1000 + (long)e->tagCount());
  return k;
}
struct Spin : dv::Behavior {
  int n = 0;
  void tick(dv::Element& self, double dt) override {
    self.transform().rotation += (float)dt;
    ++n;
    dv::world()->report(100000 + n * 10 + self.children()[0]->kind() - 40);
  }
  ~Spin() override { dv::world()->report(-1); }
};
extern "C" dv::Behavior* dv_make_spin() { return new Spin(); }
)", &err);
    printf("compile live snippet: %s (%.1fms)\n", ok ? "ok" : err.c_str(), dv_now_ms() - t0);
    auto probe = I->getSymbolAddress("dv_live_probe");
    auto mk = I->getSymbolAddress("dv_make_spin");
    if (!probe || !mk) { printf("lookup failed\n"); return 1; }
    long k = probe->toPtr<long (*)(dv::Element*)>()(host);
    printf("snippet->host: virtual kind()=%ld tags=%zu x=%.2f children=%zu child.kind=%d elements=%zu report=%ld\n", k, host->tagCount(),
           host->transform().x, host->children().size(), host->children().empty() ? -1 : host->children()[0]->kind(), W.elements.size(),
           W.reports.empty() ? 0 : W.reports.back());
    bool liveOk = k == 42 && host->tagCount() == 2 && host->transform().x == 3.5f && host->children().size() == 1 &&
                  host->children()[0]->kind() == 45 && W.reports.back() == 42002;
    dv::Behavior* spin = mk->toPtr<dv::Behavior* (*)()>()();
    W.attach(host, spin);
    for (int i = 0; i < 3; ++i) spin->tick(*host, 0.5);
#if defined(__GXX_RTTI)
    const char* tn = typeid(*spin).name();
#else
    const char* tn = "(host built -fno-rtti)";
#endif
    printf("host->snippet vtable: typeid=%s rotation=%.2f last report=%ld\n", tn, host->transform().rotation, W.reports.back());
    bool vtOk = host->transform().rotation == 1.5f && W.reports.back() == 100035;
    delete spin;
    bool dtorOk = W.reports.back() == -1;
    W.behaviors.clear();
    // Pointer handed over as a literal in snippet text, top-level statements.
    char buf[256];
    snprintf(buf, sizeof buf, "auto* he = reinterpret_cast<dv::Element*>(0x%lx);\nhe->addTag(11);\nhe->transform().z = he->kind() * 2.0f;", (unsigned long)host);
    bool lit = run(*I, buf, &err);
    bool litOk = lit && host->tagCount() == 3 && host->transform().z == 84.f;
    printf("LIVE verdict: probe=%s vtable=%s virtual-dtor=%s literal-pointer+top-level-stmts=%s\n", liveOk ? "OK" : "FAIL", vtOk ? "OK" : "FAIL",
           dtorOk ? "OK" : "FAIL", litOk ? "OK" : (lit ? "WRONG" : err.c_str()));

    printf("== redefinition / replacement ==\n");
    run(*I, "struct Dup { int a; };");
    bool redef = run(*I, "struct Dup { int a; float b; };", &err);
    printf("redefine struct Dup with new field: %s; sizeof(Dup) now=%lld\n", redef ? "ACCEPTED" : "rejected (error)", valueOf(*I, "sizeof(Dup)"));
    run(*I, "struct U { int a; };");
    long long u1 = valueOf(*I, "sizeof(U)");
    auto E = I->Undo(2);
    printf("Undo(2) [struct U + sizeof expr]: %s\n", E ? llvm::toString(std::move(E)).c_str() : "ok");
    bool reU = run(*I, "struct U { int a; double b; };", &err);
    printf("struct U sizeof before=%lld; redefine after Undo: %s; sizeof now=%lld\n", u1, reU ? "ok" : err.c_str(), valueOf(*I, "sizeof(U)"));
    auto* tgt = W.create(3);
    snprintf(buf, sizeof buf, "%lu", (unsigned long)tgt->id());
    std::string id = buf;
    std::string v1 = "namespace v1 { struct Mover : dv::Behavior { void tick(dv::Element& e, double) override { e.transform().x += 1; } }; }\n"
                     "static int v1_reg = (dv::world()->attach(dv::world()->find(" + id + "), new v1::Mover()), 0);";
    std::string v2 = "namespace v2 { struct Mover : dv::Behavior { float speed = 100; void tick(dv::Element& e, double) override { e.transform().x += speed; } }; }\n"
                     "static int v2_reg = (dv::world()->attach(dv::world()->find(" + id + "), new v2::Mover()), 0);";
    run(*I, v1, &err);
    W.tickAll(0);
    float x1 = tgt->transform().x;
    run(*I, v2, &err);
    W.tickAll(0);
    printf("versioned namespaces: after v1 tick x=%.0f, after v2 replaces x=%.0f (expect 1, 101), behaviors=%zu\n", x1, tgt->transform().x,
           W.behaviorCount());
    W.behaviors.clear();

    printf("== compile errors ==\n");
    printf("syntax error 'int x = ;': %s\n", run(*I, "int x = ;", &err) ? "accepted?!" : "rejected");
    printf("struct Half + call to undeclared fn: %s\n",
           run(*I, "struct Half { int a; }; void half_f() { undefined_fn(); }", &err) ? "accepted?!" : "rejected");
    bool half = run(*I, "struct Half { int a; float b; };", &err);
    printf("re-submit fixed Half with same name: %s; sizeof=%lld\n", half ? "ok" : "rejected (failed PTU left Half behind)", valueOf(*I, "sizeof(Half)"));
    printf("template error in std::sort: %s\n",
           run(*I, "struct NoLess { int a; }; void bad_sort() { std::vector<NoLess> v; std::sort(v.begin(), v.end()); }", &err) ? "accepted?!" : "rejected");
    bool link = run(*I, "extern \"C\" void dv_missing_symbol(); static int miss = (dv_missing_symbol(), 1);", &err);
    printf("unresolved symbol at JIT link: %s\n", link ? "accepted?!" : ("rejected: " + err.substr(0, 120)).c_str());
    size_t before = W.reports.size();
    bool after = run(*I, snippet(9001), &err);
    W.tickAll(1.0 / 60);
    bool afterOk = after && W.reports.size() == before + 1 && W.reports.back() == 9001;
    printf("SESSION after 4 failures: new snippet %s, tick %s\n", after ? "compiles" : err.c_str(), afterOk ? "runs OK" : "FAILED");
    if (!afterOk) {
        // Drop the failed-link PTU and the poisoned follow-up, then retry.
        auto UE = I->Undo(2);
        printf("Undo(2) of failed PTUs: %s\n", UE ? llvm::toString(std::move(UE)).c_str() : "ok");
        W.behaviors.clear();
        before = W.reports.size();
        bool again = run(*I, snippet(9002), &err);
        W.tickAll(1.0 / 60);
        printf("SESSION after Undo: new snippet %s, tick %s\n", again ? "compiles" : err.c_str(),
               again && W.reports.size() == before + 1 && W.reports.back() == 9002 ? "runs OK" : "FAILED");
    }
    W.behaviors.clear();

    printf("== reflection ==\n");
    reflect(*I, R"(
struct Replicated { int32_t hp; float pos[3]; double t; bool alive; std::vector<int> inv; dv::Transform xf; char tag[5]; uint64_t owner; };
struct RepBeh : dv::Behavior { float speed = 1; std::vector<float> trail; int16_t lane; void tick(dv::Element&, double) override {} };
)");
    return 0;
}

static sigjmp_buf g_jmp;
static void onSegv(int) { siglongjmp(g_jmp, 1); }

// Item 6 and friends; each mode runs in its own process.
static int modeCrash(const std::string& what) {
    auto I = makeInterp("O0");
    std::string err;
    auto& W = *dv::world();
    run(*I, "#include \"scene_api.h\"\n#include <stdexcept>");
    const char* nullTop = "static int boom = (dv::world()->find(999999)->transform().x = 1, 0);";
    const char* nullTick = "struct Bad : dv::Behavior { void tick(dv::Element&, double) override { dv::world()->find(999999)->transform().x = 1; } };\n"
                           "static int bad_reg = (dv::world()->attach(dv::world()->create(1), new Bad()), 0);";
    auto followUp = [&] {
        W.behaviors.clear();
        size_t before = W.reports.size();
        alarm(20);
        bool ok = run(*I, snippet(77), &err);
        W.tickAll(1.0 / 60);
        alarm(0);
        printf("after recovery: next snippet %s, tick %s\n", ok ? "compiles" : err.c_str(),
               W.reports.size() == before + 1 && W.reports.back() == 77 ? "OK" : "FAILED");
    };
    fflush(stdout);
    if (what == "nullderef") {
        printf("running null deref at top level...\n");
        fflush(stdout);
        run(*I, nullTop, &err);
        printf("host survived?!\n");
    } else if (what == "recover_toplevel" || what == "recover_tick") {
        struct sigaction sa{};
        sa.sa_handler = onSegv;
        sa.sa_flags = SA_NODEFER;
        sigaction(SIGSEGV, &sa, nullptr);
        bool tick = what == "recover_tick";
        if (sigsetjmp(g_jmp, 1) == 0) {
            run(*I, tick ? nullTick : nullTop, &err);
            if (tick) W.tickAll(0);
            printf("no fault?!\n");
        } else {
            printf("SIGSEGV caught by host handler, longjmp'd out of %s\n", tick ? "Behavior::tick called by host" : "ParseAndExecute");
        }
        followUp();
    } else if (what == "throw_init") {
        try {
            run(*I, "static int th = (throw std::runtime_error(\"from snippet init\"), 0);", &err);
            printf("no exception reached host; err=%s\n", err.c_str());
        } catch (const std::exception& e) {
            printf("host caught exception from snippet init: %s\n", e.what());
        }
        followUp();
    } else if (what == "throw_tick") {
        run(*I, "struct Thrower : dv::Behavior { void tick(dv::Element&, double) override { throw std::runtime_error(\"from tick\"); } };\n"
                "static int thr_reg = (dv::world()->attach(dv::world()->create(1), new Thrower()), 0);", &err);
        try {
            W.tickAll(0);
            printf("no exception?!\n");
        } catch (const std::exception& e) {
            printf("host caught exception thrown by JIT tick: %s\n", e.what());
        }
        followUp();
    } else if (what == "undo_live") {
        run(*I, snippet(5), &err);
        auto E = I->Undo(1);
        printf("Undo(1) with behavior still attached: %s; ticking it now...\n", E ? llvm::toString(std::move(E)).c_str() : "ok");
        fflush(stdout);
        W.tickAll(0);
        printf("tick after Undo returned (code still mapped?) reports=%zu\n", W.reports.size());
    }
    return 0;
}

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IOLBF, 0);
    std::string mode = argc > 1 ? argv[1] : "";
    std::string arg = argc > 2 ? argv[2] : "O0";
    if (mode == "snippets") return modeSnippets(arg, argc > 3 ? atoi(argv[3]) : 500);
    if (mode == "tick") return modeTick(arg, argc > 3 ? atoi(argv[3]) : 50);
    if (mode == "tick2" && argc > 5) return modeTick2(arg, argv[3], atoi(argv[4]), atoi(argv[5]));
    if (mode == "live") return modeLive(arg);
    if (mode == "crash") return modeCrash(arg);
    fprintf(stderr, "usage: bench_interp snippets|tick|live|crash <opt|case> [n]\n");
    return 2;
}
