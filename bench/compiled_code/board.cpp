// The proofs and the measurements. This process owns the world, as the board process does, and starts the one that compiles and the one that runs.
#include <fcntl.h>
#include <link.h>
#include <signal.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>

#include "agent/turn_commands.hpp"
#include "code.hpp"
#include "davinci/framework.hpp"
#include "loop.hpp"
#include "snippets.hpp"

namespace {

using namespace code;
using namespace dv::board_process;
using dv::Id;

int g_failed = 0;

void check(bool ok, const std::string& what, bool needed = true) {
    std::printf("  %s  %s\n", ok ? "ok    " : needed ? "FAILED" : "no    ", what.c_str());
    std::fflush(stdout);
    g_failed += !ok && needed;
}

std::string beside(const char* name) { return (std::filesystem::read_symlink("/proc/self/exe").parent_path() / name).string(); }

// Another process of this machine, spoken to over a socket; this one ends when it dies unasked.
class Child {
public:
    Child(std::string program, std::vector<std::string> args, int world) : name_(program) {
        int ends[2];
        if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, ends) != 0) fail("no socket");
        int control = fcntl(ends[1], F_DUPFD_CLOEXEC, 100);
        close(ends[1]);
        socket_ = ends[0];
        posix_spawn_file_actions_t files;
        posix_spawn_file_actions_init(&files);
        posix_spawn_file_actions_adddup2(&files, control, kControlFd);
        int handed = world < 0 ? -1 : fcntl(world, F_DUPFD_CLOEXEC, 100);
        if (handed >= 0) posix_spawn_file_actions_adddup2(&files, handed, kWorldFd);
        std::vector<char*> argv = {program.data()};
        for (std::string& a : args) argv.push_back(a.data());
        argv.push_back(nullptr);
        started_ = now_ns();
        if (posix_spawn(&pid_, program.c_str(), &files, nullptr, argv.data(), environ) != 0) fail("cannot start " + program);
        close(control);
        if (handed >= 0) close(handed);
        Frame ready = receive();
        Reader r(ready.body);
        at_start_ = r.get<Memory>();
        ready_ = r.u64();
    }
    ~Child() {
        close(socket_);
        kill(pid_, SIGKILL);
        waitpid(pid_, nullptr, 0);
    }
    Child(const Child&) = delete;
    Child& operator=(const Child&) = delete;

    Frame ask(uint32_t kind, const Writer& w = {}) {
        send_frame(socket_, kind, w.buf());
        return receive();
    }
    Memory memory() {
        Frame f = ask(kMemory);
        return Reader(f.body).get<Memory>();
    }
    pid_t pid() const { return pid_; }
    uint64_t started() const { return started_; }
    uint64_t ready() const { return ready_; }
    Memory at_start() const { return at_start_; }

private:
    Frame receive() {
        Frame f;
        if (recv_frame(socket_, f)) return f;
        int status = 0;
        waitpid(pid_, &status, 0);
        fail(name_ + " died: " + (WIFSIGNALED(status) ? strsignal(WTERMSIG(status)) : "exit " + std::to_string(WEXITSTATUS(status))));
    }

    std::string name_;
    int socket_ = -1;
    pid_t pid_ = 0;
    uint64_t started_ = 0, ready_ = 0;
    Memory at_start_;
};

// The files whose symbols agents' code may use: the program that runs it, and the system libraries, which this one uses too.
std::vector<std::string> exporting_files() {
    std::vector<std::string> files = {beside("run_code")};
    dl_iterate_phdr(
        [](dl_phdr_info* info, size_t, void* out) {
            if (info->dlpi_name && info->dlpi_name[0] == '/') static_cast<std::vector<std::string>*>(out)->push_back(info->dlpi_name);
            return 0;
        },
        &files);
    return files;
}

std::vector<std::string> compiler_args(bool object, bool library, const std::vector<std::string>& other_machine) {
    std::vector<std::string> args;
    if (object) args.push_back("--object");
    if (library) args.push_back("--library");
    // ORC's linker has no thread-local storage of its own without LLVM's runtime library; today's JIT asks for the same.
    if (!library) args.insert(args.end(), {"--clang", "-femulated-tls"});
    if (other_machine.empty())
        for (const std::string& f : exporting_files()) args.insert(args.end(), {"--exports", f});
    else args.push_back("--other-machine");
    for (const std::string& a : other_machine) args.insert(args.end(), {"--clang", a});
    return args;
}

class Compiler {
public:
    Compiler(bool object, bool library, const std::vector<std::string>& other_machine = {})
        : child_(beside("compile_code"), compiler_args(object, library, other_machine), -1) {}
    explicit Compiler(Way way) : Compiler(way == Way::Object, way == Way::Library) {}

    CompiledCode compile(const std::string& source) {
        Writer w;
        w.u32(++number_);
        w.str(source);
        Frame f = child_.ask(kCompile, w);
        Reader r(f.body);
        return get_code(r);
    }
    CompiledCode must_compile(const std::string& source) {
        CompiledCode c = compile(source);
        if (!c.ok) fail("a snippet does not compile:\n" + c.diagnostics + "\n" + source);
        return c;
    }
    struct Renewal {
        double made_ms = 0, ready_ms = 0;
        Memory before, both, after;
    };
    Renewal renew() {
        Frame f = child_.ask(kRenew);
        Reader r(f.body);
        Renewal n;
        n.made_ms = double(r.u64()) / 1e6;
        n.ready_ms = double(r.u64()) / 1e6;
        n.before = r.get<Memory>();
        n.both = r.get<Memory>();
        n.after = r.get<Memory>();
        return n;
    }
    // One library of every object.
    Bytes combine(const std::vector<CompiledCode>& codes, double* ms) {
        Writer w;
        w.var(codes.size());
        for (const CompiledCode& c : codes) put_bytes(w, c.object);
        Frame f = child_.ask(kCombine, w);
        Reader r(f.body);
        Bytes library = get_bytes(r);
        *ms = double(r.u64()) / 1e6;
        if (std::string error = r.str(); !error.empty()) fail(error);
        return library;
    }
    Child& child() { return child_; }

private:
    Child child_;
    uint32_t number_ = 0;
};

// A board's world in shared memory, with things placed on it.
struct Board {
    std::unique_ptr<SharedWorld> shared;
    std::unique_ptr<dv::World> world;
    std::vector<Id> things;

    explicit Board(int n) {
        std::string error;
        shared = SharedWorld::create(0, WorldPlace{WorldPlace::kDefaultAddress, kReserve}, &error);
        if (!shared) fail(error);
        world = shared->make_world();
        dv::register_framework(*world);
        Id root = world->create();
        for (int i = 0; i < n; ++i) {
            things.push_back(world->create(root));
            world->set(things.back(), dv::Placement{});
        }
        world->step();
    }

    // A field of a component agents' code defined, read through the layout the board was given.
    template <class T> T field(Id e, std::string_view type, std::string_view name) const {
        T v{};
        const dv::Store& s = world->store();
        dv::TypeId t = s.find_type(type);
        auto* value = t == dv::kNoType ? nullptr : static_cast<const std::byte*>(s.get(e, t));
        if (!value) return v;
        const dv::TypeInfo& info = s.type(t);
        for (size_t i = 0; i < info.fields.n; ++i)
            if (info.fields[i].name.view() == name && info.fields[i].size * info.fields[i].count == sizeof(T))
                std::memcpy(&v, value + info.fields[i].offset, sizeof(T));
        return v;
    }
};

// The process that runs agents' code.
class CodeProcess {
public:
    CodeProcess(Way way, Board& board)
        : board_(board), child_(beside("run_code"), {std::to_string(int(way)), way == Way::Today ? DV_CLANG_ENGINE : beside("libdv_load_object.so"), "200000000000"},
                                board.shared->fd()) {}

    struct Loaded {
        std::string error;
        uint64_t received = 0, linked = 0, started = 0;
        std::vector<SystemEntry> systems;
    };
    Loaded load(std::span<const CompiledCode> codes) {
        Writer w;
        w.var(codes.size());
        for (const CompiledCode& c : codes) put(w, c);
        Frame f = child_.ask(kLoad, w);
        Reader r(f.body);
        Loaded l;
        l.error = r.str();
        l.received = r.u64();
        l.linked = r.u64();
        l.started = r.u64();
        l.systems.resize(size_t(r.var()));
        for (SystemEntry& s : l.systems) {
            s.name = r.str();
            s.behavior = r.u64();
        }
        return l;
    }
    Loaded load(const CompiledCode& c) { return load(std::span(&c, 1)); }

    // One turn of a system: what it threw, if anything, and when it began; its commands are applied here, as the board process does.
    std::string run(uint64_t behavior, uint64_t* began = nullptr) {
        Writer w;
        w.u64(behavior);
        Frame f = child_.ask(kRun, w);
        Reader r(f.body);
        std::string error = r.str();
        uint64_t at = r.u64();
        if (began) *began = at;
        CommandsApplied applied = apply_commands(*board_.world, get_bytes(r));
        return error.empty() ? applied.error : error;
    }
    struct Called {
        int64_t value = 0;
        std::string threw;
    };
    Called call(const std::string& name) {
        Writer w;
        w.str(name);
        Frame f = child_.ask(kCall, w);
        Reader r(f.body);
        int64_t value = int64_t(r.u64());
        return {value, r.str()};
    }
    // How long each round of a loop over the world took, in microseconds; none when there is no such loop.
    std::vector<double> time(const std::string& loop, uint32_t rounds) {
        Writer w;
        w.str(loop);
        w.u32(rounds);
        Frame f = child_.ask(kTime, w);
        Reader r(f.body);
        std::vector<double> us(r.u32());
        for (double& t : us) t = double(r.u64()) / 1000;
        return us;
    }
    Child& child() { return child_; }

private:
    Board& board_;
    Child child_;
};

struct Spread {
    double middle = 0, least = 0, most = 0;
};
Spread spread(std::vector<double> v) {
    if (v.empty()) return {};
    std::sort(v.begin(), v.end());
    return {v[v.size() / 2], v.front(), v.back()};
}
std::string text(const std::vector<double>& v, int digits = 1) {
    Spread s = spread(v);
    char buf[96];
    std::snprintf(buf, sizeof(buf), "%.*f (%.*f to %.*f)", digits, s.middle, digits, s.least, digits, s.most);
    return buf;
}
double mb(uint64_t bytes) { return double(bytes) / 1048576; }

// The layout the first way gave each type, which every other way must give too.
std::map<std::string, uint64_t> g_layouts;

void prove_running(Way way, const std::vector<CompiledCode>& codes) {
    const bool needed = way != Way::Today;
    std::printf("\n%s: compiled elsewhere, run here\n", name_of(way));
    Board b(3);
    CodeProcess p(way, b);
    std::map<std::string, uint64_t> systems;
    for (const CompiledCode& c : codes) {
        CodeProcess::Loaded l = p.load(c);
        check(l.error.empty(), "snippet " + std::to_string(c.number) + " loads" + (l.error.empty() ? "" : ": " + l.error), needed);
        for (const SystemEntry& s : l.systems) systems[s.name] = s.behavior;
    }
    auto value = [&](const char* name, int64_t want, const char* what) {
        CodeProcess::Called c = p.call(name);
        std::string got = c.threw.empty() ? std::to_string(c.value) : c.threw;
        check(c.threw.empty() && c.value == want, std::string(what) + " (" + name + " = " + got + ", wanted " + std::to_string(want) + ")", needed);
    };
    const dv::World& w = *b.world;

    std::printf(" 1. it runs\n");
    for (int step = 1; step <= 3; ++step) {
        std::string error = p.run(systems["drift"]);
        check(error.empty(), "step " + std::to_string(step) + " of the system" + (error.empty() ? "" : ": " + error), needed);
    }
    bool moved = true;
    for (Id e : b.things) {
        const dv::Vec3d at = b.world->get<dv::Placement>(e)->pos;
        moved &= at.x == 2 && at.y == 4 && b.field<int32_t>(e, "Drift", "steps") == 2;
    }
    check(moved, "every entity got its own component, then moved by it twice", needed);

    std::printf(" 2. later code uses earlier code\n");
    value("dv_function", 42, "a function");
    value("dv_template", 79, "a template");
    value("dv_virtual", 640, "a class with a virtual function, and one derived from it in the later snippet");
    value("dv_dynamic_cast", 1, "a dynamic_cast to a class of either snippet");
    value("dv_touch", 1, "state changed in the snippet that defined it");
    value("dv_function_static", 2, "a function's static, one for both");
    value("dv_inline_static", 1002, "an inline function's static, one for both");
    value("dv_inline_variable", 7, "an inline variable, one for both");
    value("dv_inline_map", 3, "an inline variable with a constructor, one for both and made once");
    value("dv_file_static", 102, "a static variable, one for both");
    value("dv_file_static_object", 6, "a static variable with a constructor, one for both");
    value("dv_new_function", 63, "a redefinition is what later code gets");
    value("dv_new_size", 24, "a redefined struct too");
    value("dv_function", 42, "code compiled before keeps the old one");

    std::printf(" 3. exceptions\n");
    value("dv_catches", 7, "thrown in one snippet, caught by type in another, unwinding on the way");
    check(p.call("dv_throws").threw == "thrown in a snippet", "thrown in a snippet, caught in the program", needed);
    check(p.run(systems["throws"]) == "thrown in a system", "thrown in a system's turn, caught in the program", needed);

    std::printf(" 4. component types\n");
    p.run(systems["body"]);
    Id e = b.things.front();
    struct Three {
        float v[3];
        bool operator==(const Three&) const = default;
    };
    bool read = b.field<char>(e, "Body", "tag") == 'q' && b.field<double>(e, "Body", "mass") == 2.5 && b.field<bool>(e, "Body", "on") &&
                b.field<int16_t>(e, "Body", "small") == -3 && b.field<int64_t>(e, "Body", "big") == int64_t(1) << 40 &&
                b.field<Three>(e, "Body", "v") == Three{1, 2, 3} && b.field<int8_t>(e, "Body", "spare.turns") == 8 &&
                b.field<double>(e, "Body", "spare.size") == 9.5 && b.field<uint64_t>(e, "Body", "who") == 77 && b.field<float>(e, "Body", "at.z") == 12;
    check(read, "every field reads back through the layout that came with the code", needed);
    dv::TypeId tag = w.store().find_type("Marked");
    check(tag != dv::kNoType && (w.store().type(tag).flags & dv::kTypeTag) && w.store().has(e, tag), "an empty struct is a tag", needed);
    for (const char* name : {"Drift", "Body", "Marked"}) {
        dv::TypeId t = w.store().find_type(name);
        uint64_t layout = t == dv::kNoType ? 0 : w.store().type(t).layout_hash;
        uint64_t first = g_layouts.emplace(name, layout).first->second;
        check(layout && layout == first, std::string("the layout of ") + name + " is the same in every way", needed);
    }
}

// What a way does with parts of the language and library that lean on the loader; reported, not required.
void try_extras(Way way) {
    std::printf("\n%s: what else works\n", name_of(way));
    for (const snippets::Extra& x : snippets::extras()) {
        Board b(1);
        CodeProcess p(way, b);
        CompiledCode c;
        c.source = x.source;
        if (way != Way::Today) c = Compiler(way).compile(x.source);
        std::string error = c.diagnostics;
        if (way == Way::Today || c.ok) error = p.load(c).error;
        CodeProcess::Called called;
        if (error.empty()) called = p.call(x.symbol);
        check(error.empty() && called.threw.empty() && called.value == x.value, x.name + (error.empty() ? called.threw : ": " + error.substr(0, 300)), false);
    }
}

void prove_safety(Way way) {
    std::printf("\n%s: the compiling process runs nothing, and tells what is wrong at once\n", name_of(way));
    Compiler compiler(way);
    Board b(1);
    CodeProcess p(way, b);
    auto left = [](const char* what, pid_t pid) { return std::filesystem::exists(std::string("/tmp/dv-ran-") + what + std::to_string(pid)); };
    CodeProcess::Loaded l = p.load(compiler.must_compile(snippets::leaves_a_file()));
    check(l.error.empty() && !left("initializer-", compiler.child().pid()) && !left("statement-", compiler.child().pid()),
          "no initializer and no statement ran where it was compiled");
    check(left("initializer-", p.child().pid()) && left("statement-", p.child().pid()), "both ran where it was loaded");
    check(p.load(compiler.must_compile(snippets::throws_at_start())).error == "thrown at start", "top-level code that throws is an error, not a crash");
    CompiledCode first = compiler.must_compile(snippets::defines_again()), second = compiler.compile(snippets::defines_again());
    check(!second.ok && second.diagnostics.find("dv_again") != std::string::npos, "a function defined twice is refused while compiling");
    CompiledCode missing = Compiler(way).compile(snippets::missing());
    check(!missing.ok && missing.damaged && missing.diagnostics.find("never_defined") != std::string::npos,
          "a function defined nowhere is refused while compiling: " + missing.diagnostics.substr(0, missing.diagnostics.find('\n')));
}

void prove_renewal(Way way) {
    std::printf("\n%s: 6. a broken session, on a board of 100 snippets\n", name_of(way));
    Compiler compiler(way);
    std::vector<CompiledCode> codes;
    for (const std::string& s : snippets::proofs()) codes.push_back(compiler.must_compile(s));
    for (int i = 0; codes.size() < 100; ++i) codes.push_back(compiler.must_compile(snippets::board(i)));
    Board b(3);
    CodeProcess p(way, b);
    check(p.load(codes).error.empty(), "100 snippets load");
    CompiledCode broken = compiler.compile(snippets::damaging());
    check(!broken.ok && broken.damaged, "the next one breaks the session");
    std::vector<double> made, ready, before, both, after;
    for (int i = 0; i < 9; ++i) {
        Compiler::Renewal n = compiler.renew();
        made.push_back(n.made_ms);
        ready.push_back(n.ready_ms);
        before.push_back(mb(n.before.resident));
        both.push_back(mb(n.both.resident));
        after.push_back(mb(n.after.resident));
    }
    CompiledCode next = compiler.compile(snippets::after_renewal());
    check(next.ok, "the fresh session compiles code that uses the board's earlier code" + (next.ok ? "" : ": " + next.diagnostics));
    std::string error = p.load(next).error;
    CodeProcess::Called c = p.call("dv_after_renewal");
    check(error.empty() && c.value == 1360, "that code finds the earlier code in the process that kept running (" + error + std::to_string(c.value) + ")");
    std::printf("RESULT renewal way=%s start_ms=%s ready_ms=%s\n", name_of(way), text(made).c_str(), text(ready).c_str());
    std::printf("RESULT renewal_memory way=%s before_mb=%s both_mb=%s after_mb=%s first_after=%.1f last_after=%.1f\n", name_of(way), text(before).c_str(),
                text(both).c_str(), text(after).c_str(), after.front(), after.back());
}

std::vector<CompiledCode> compile_all(Compiler& compiler, const std::vector<std::string>& sources) {
    std::vector<CompiledCode> codes;
    for (const std::string& s : sources) codes.push_back(compiler.must_compile(s));
    return codes;
}

std::vector<CompiledCode> sources_only(const std::vector<std::string>& sources) {
    std::vector<CompiledCode> codes;
    for (const std::string& s : sources) {
        codes.emplace_back().source = s;
        codes.back().number = uint32_t(codes.size());
    }
    return codes;
}

int prove() {
    for (Way way : {Way::Object, Way::Library}) {
        Compiler compiler(way);
        prove_running(way, compile_all(compiler, snippets::proofs()));
        prove_safety(way);
        prove_renewal(way);
        try_extras(way);
    }
    prove_running(Way::Today, sources_only(snippets::proofs()));
    try_extras(Way::Today);
    return g_failed;
}

// From source to the first run, each way with a session of its own, taking turns.
void measure_first_run(const char* what, std::string (*make)(int), int rounds) {
    constexpr int kWarm = 5;
    Board b(3);
    std::map<Way, std::unique_ptr<Compiler>> compilers;
    std::map<Way, std::unique_ptr<CodeProcess>> processes;
    std::map<Way, std::map<std::string, std::vector<double>>> times;
    for (Way way : {Way::Object, Way::Library, Way::Today}) {
        if (way != Way::Today) compilers[way] = std::make_unique<Compiler>(way);
        processes[way] = std::make_unique<CodeProcess>(way, b);
    }
    for (int i = 0; i < kWarm + rounds; ++i)
        for (Way way : {Way::Object, Way::Library, Way::Today}) {
            std::string source = make(i);
            uint64_t from = now_ns(), began = 0;
            CompiledCode c;
            c.source = source;
            if (way != Way::Today) c = compilers[way]->must_compile(source);
            CodeProcess::Loaded l = processes[way]->load(c);
            if (!l.error.empty()) fail(l.error);
            processes[way]->run(l.systems.front().behavior, &began);
            if (i < kWarm) {
                if (i == 0) std::printf("RESULT first_snippet_of_a_session %s way=%s ms=%.1f\n", what, name_of(way), double(began - from) / 1e6);
                continue;
            }
            auto add = [&](const char* stage, uint64_t a, uint64_t z) { times[way][stage].push_back(double(z - a) / 1e6); };
            add("9_all", from, began);
            if (way == Way::Today) continue;
            const Stamps& s = c.stamps;
            add("1_parse", s.received, s.parsed);
            add("2_optimize", s.parsed, s.optimized);
            add("3_machine_code", s.optimized, s.emitted);
            add("4_names", s.emitted, s.checked);
            add("5_link", s.checked, s.linked);
            times[way]["6_transfer"].push_back(double((s.received - from) + (l.received - s.linked)) / 1e6);
            add("7_load", l.received, l.linked);
            add("8_start", l.linked, l.started);
            times[way]["object_or_library_bytes"].push_back(double(c.object.size() + c.library.size()));
        }
    for (const auto& [way, stages] : times)
        for (const auto& [stage, v] : stages) std::printf("RESULT first_run %s way=%s %s=%s\n", what, name_of(way), stage.c_str(), text(v, 2).c_str());
    std::fflush(stdout);
}

// What a process that lost everything needs to run its board again, from its start to the first system's run.
void measure_restart(Way way, const char* label, Board& b, const std::vector<CompiledCode>& codes, int rounds) {
    std::vector<double> all, ready;
    std::vector<double> resident, own;
    for (int i = 0; i < rounds; ++i) {
        CodeProcess p(way, b);
        CodeProcess::Loaded l = p.load(codes);
        if (!l.error.empty()) fail(l.error);
        uint64_t began = 0;
        p.run(l.systems.empty() ? 0 : l.systems.back().behavior, &began);
        all.push_back(double(began - p.child().started()) / 1e6);
        ready.push_back(double(p.child().ready() - p.child().started()) / 1e6);
        Memory m = p.child().memory();
        resident.push_back(mb(m.resident));
        own.push_back(mb(m.own));
    }
    std::printf("RESULT restart way=%s snippets=%zu rounds=%d ms=%s of_it_process_start=%s resident_mb=%s own_mb=%s\n", label, codes.size(), rounds,
                text(all).c_str(), text(ready).c_str(), text(resident).c_str(), text(own).c_str());
    std::fflush(stdout);
}

void measure_restarts(int most) {
    Board b(3);
    std::vector<std::string> sources;
    for (int i = 0; i < most; ++i) sources.push_back(snippets::board(i));
    Compiler compiler(true, true);
    std::vector<CompiledCode> codes;
    std::vector<double> compile_ms, bytes_object, bytes_library;
    for (const std::string& s : sources) {
        codes.push_back(compiler.must_compile(s));
        const CompiledCode& c = codes.back();
        compile_ms.push_back(double(c.stamps.linked - c.stamps.received) / 1e6);
        bytes_object.push_back(double(c.object.size()));
        bytes_library.push_back(double(c.library.size()));
        if (codes.size() % 100 != 0) continue;
        std::vector<double> last(compile_ms.end() - 100, compile_ms.end());
        std::vector<double> objects(bytes_object.end() - 100, bytes_object.end()), libraries(bytes_library.end() - 100, bytes_library.end());
        std::printf("RESULT board snippets=%zu compile_ms_of_last_100=%s object_bytes=%s library_bytes=%s compiler_mb=%.0f\n", codes.size(), text(last).c_str(),
                    text(objects, 0).c_str(), text(libraries, 0).c_str(), mb(compiler.child().memory().resident));
        std::fflush(stdout);
    }
    for (int n : {0, 1, 100, most}) {
        std::vector<CompiledCode> objects(codes.begin(), codes.begin() + n), libraries = objects;
        for (CompiledCode& c : objects) c.library.clear();
        for (CompiledCode& c : libraries) c.object.clear();
        measure_restart(Way::Object, "object", b, objects, 9);
        measure_restart(Way::Library, "library", b, libraries, 9);
        if (n) {
            // Every object in one library: its first snippet carries it, and each start function is still called in order.
            double ms = 0;
            std::vector<CompiledCode> one = libraries;
            Bytes all = compiler.combine({codes.begin(), codes.begin() + n}, &ms);
            std::printf("RESULT combine snippets=%d link_ms=%.1f bytes=%zu\n", n, ms, all.size());
            for (CompiledCode& c : one) c.library.clear();
            one.front().library = std::move(all);
            measure_restart(Way::Library, "one_library", b, one, 9);
        }
        std::vector<std::string> some(sources.begin(), sources.begin() + n);
        measure_restart(Way::Today, "today", b, sources_only(some), n > 100 ? 1 : 9);
    }
}

void measure_loops() {
    constexpr int kThings = 100000, kRounds = 300;
    Board b(kThings);
    for (Id e : b.things) b.world->set(e, bench::Glide{1, 2, 3, 0});
    b.world->step();
    std::vector<std::pair<std::string, std::vector<double>>> rows;
    for (Way way : {Way::Object, Way::Library, Way::Today}) {
        CodeProcess p(way, b);
        CompiledCode c;
        c.source = snippets::loops();
        if (way != Way::Today) c = Compiler(way).must_compile(c.source);
        if (std::string error = p.load(c).error; !error.empty()) fail(error);
        for (const char* loop : {"glide", "touch"}) {
            rows.emplace_back(std::string(loop) + " way=" + name_of(way), p.time(std::string("dv_snippet_") + loop, kRounds));
            for (const char* compiler : {"program", "clang"})
                rows.emplace_back(std::string(loop) + " in_the_program_by=" + compiler + " beside=" + name_of(way),
                                  p.time(std::string("dv_") + loop + "_" + compiler, kRounds));
        }
    }
    for (const auto& [name, us] : rows)
        if (!us.empty()) std::printf("RESULT loop %s us=%s\n", name.c_str(), text(us).c_str());
}

int measure(int most) {
    measure_loops();
    measure_first_run("small", snippets::small, 21);
    measure_first_run("large", snippets::large, 21);
    measure_restarts(most);
    return 0;
}

// Compiles the proofs for another processor and keeps them in a file.
int compile_for(const std::string& path, const std::vector<std::string>& clang) {
    Writer w;
    for (Way way : {Way::Object, Way::Library}) {
        Compiler compiler(way == Way::Object, way == Way::Library, clang);
        std::vector<CompiledCode> codes = compile_all(compiler, snippets::proofs());
        w.var(codes.size());
        for (const CompiledCode& c : codes) put(w, c);
    }
    std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char*>(w.buf().data()), std::streamsize(w.size()));
    std::printf("compiled for another machine: %zu bytes\n", w.size());
    return 0;
}

int run_from(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    std::string s{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    Reader r(reinterpret_cast<const std::byte*>(s.data()), s.size());
    for (Way way : {Way::Object, Way::Library}) {
        std::vector<CompiledCode> codes(size_t(r.var()));
        for (CompiledCode& c : codes) c = get_code(r);
        if (codes.empty()) fail("no code in " + path);
        prove_running(way, codes);
    }
    return g_failed;
}

} // namespace

int main(int argc, char** argv) {
    std::vector<std::string> args(argv + 1, argv + argc);
    int result = 1;
    if (args.size() == 1 && args[0] == "prove") result = prove();
    else if (args.size() == 2 && args[0] == "measure") result = measure(std::stoi(args[1]));
    else if (args.size() >= 3 && args[0] == "compile-for") result = compile_for(args[1], {args.begin() + 2, args.end()});
    else if (args.size() == 2 && args[0] == "run-from") result = run_from(args[1]);
    else fail("usage: board prove | measure SNIPPETS | compile-for FILE CLANG_ARGUMENT... | run-from FILE");
    std::printf(result ? "\n%d checks failed\n" : "\ndone\n", result);
    return result != 0;
}
