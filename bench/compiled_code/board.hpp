#pragma once
#include <unistd.h>

#include <algorithm>
#include <map>
#include <memory>

#include "agent/turn_commands.hpp"
#include "child.hpp"
#include "davinci/framework.hpp"

// The side of the board process: it owns the world, and starts the process that compiles and the one that runs.
namespace code {

using namespace dv::board_process;
using dv::Id;

// A way with what each piece of code carries: only what isn't defined yet, or every definition it uses.
struct Variant {
    const char* name;
    Way way;
    // The compiling process's own argument for it.
    const char* carry;
    bool today() const { return way == Way::Today; }
};

inline int g_failed = 0;

inline void check(bool ok, const std::string& what, bool needed = true) {
    std::printf("  %s  %s\n", ok ? "ok    " : needed ? "FAILED" : "no    ", what.c_str());
    std::fflush(stdout);
    g_failed += !ok && needed;
}

class Compiler {
public:
    Compiler(bool object, bool library, const std::string& carry, const std::vector<std::string>& other_machine = {})
        : child_(beside("compile_code"), compiler_args(beside("run_code"), object, library, carry, other_machine), -1) {}
    explicit Compiler(const Variant& v, const std::vector<std::string>& other_machine = {})
        : Compiler(v.way == Way::Object, v.way == Way::Library, v.carry, other_machine) {}
    // Shared libraries, with one way to get past an error.
    explicit Compiler(const std::string& after, const std::vector<std::string>& more = {}) : child_(beside("compile_code"), arguments(after, more), -1) {}

    CompiledCode compile(const std::string& source) {
        Writer w;
        w.u32(++number_);
        w.str(source);
        Frame f = child_.ask(kCompile, w);
        Reader r(f.body);
        return get_with_names(r);
    }
    // Tells whether the snippet compiled last has started; returns when the next one can be compiled.
    void started(bool ok) {
        Writer w;
        w.u32(ok);
        child_.ask(kStarted, w);
    }
    // Snippets compiled before this process began.
    void take(std::span<const CompiledCode> codes) {
        Writer w;
        w.var(codes.size());
        for (CompiledCode c : codes) {
            c.library.clear();
            put_with_names(w, c);
        }
        child_.ask(kTake, w);
        number_ = codes.empty() ? number_ : codes.back().number;
    }
    // Returns when no other thread of the compiling process works on its sessions.
    void wait_until_idle() { child_.ask(kIdle); }
    // Takes memory that has nothing to do with compiling, which a forked child gets too, or not.
    void fill(uint64_t bytes, bool forked) {
        Writer w;
        w.u64(bytes);
        w.u32(forked);
        child_.ask(kFill, w);
    }
    // Goes on as if this many snippets had been sent.
    void skip(uint32_t snippets) { number_ += snippets; }
    CompiledCode must_compile(const std::string& source) {
        CompiledCode c = compile(source);
        if (!c.ok) fail("a snippet does not compile:\n" + c.diagnostics + "\n" + source);
        started(true);
        return c;
    }
    struct Renewal {
        double made_ms = 0, ready_ms = 0;
        Memory before, both, after;
    };
    Renewal renew(bool at_once) {
        Writer w;
        w.u32(at_once);
        Frame f = child_.ask(kRenew, w);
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
    static std::vector<std::string> arguments(const std::string& after, const std::vector<std::string>& more) {
        std::vector<std::string> args = compiler_args(beside("run_code"), false, true, "--once");
        args.insert(args.end(), {"--after", after});
        args.insert(args.end(), more.begin(), more.end());
        return args;
    }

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
inline Spread spread(std::vector<double> v) {
    if (v.empty()) return {};
    std::sort(v.begin(), v.end());
    return {v[v.size() / 2], v.front(), v.back()};
}
inline std::string text(const std::vector<double>& v, int digits = 1) {
    Spread s = spread(v);
    char buf[96];
    std::snprintf(buf, sizeof(buf), "%.*f (%.*f to %.*f)", digits, s.middle, digits, s.least, digits, s.most);
    return buf;
}
inline double mb(uint64_t bytes) { return double(bytes) / 1048576; }

} // namespace code
